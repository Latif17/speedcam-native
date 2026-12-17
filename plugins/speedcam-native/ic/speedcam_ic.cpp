#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "embedded_ic_assets.h"
#include "ic_state.h"
#include "ic_syms.h"
#include "speedcam_engine.h"

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

namespace {

static const char *const kDefaultHealthyPath = "/tmp/tesla-custom-ic/state/healthy";
static const char *const kDefaultAssetDir = "/tmp/tesla-custom-ic/assets";
static const uint64_t kHealthyDelayMs = 15000ULL;
static const uint64_t kSignDiscoveryRetryMs = 5000ULL;
static const int kTimerPeriodMs = 500;
static const int kEaseOut = 2;
static const int kEaseIn = 3;
static const int kResizeScaled = 1; /* ImageView::setupImage mMode=1 -> DisplayImage::drawScaled */
static const int kAlignCenter = 0x0084; /* Qt::AlignCenter (AlignHCenter 0x04 | AlignVCenter 0x80) */
static const size_t kMarkerImageCount = 15u; /* sc_ic_embedded_assets[13..27] */
static const int kMarkerAssetBase = 13;
static const float kPinCullMinXY = -60.0f;
static const float kPinCullMaxX = 1980.0f;
static const float kPinCullMaxY = 780.0f;

static __thread const void *t_active_tile_renderer = NULL;
static __thread const void *t_active_map_xform = NULL;

struct IcRuntime {
    bool initialized;
    bool failed_closed;
    bool disabled;
    bool dry_run;
    bool healthy_written;
    bool is_rhd;
    bool allow_approach_alert;
    bool apply_scale;
    bool nested_in_sign_view;
    bool widgets_created;
    float layout_scale;
    uint64_t init_ms;
    int udp_fd;

    const char *healthy_path;
    const char *asset_dir;

    IcSyms syms;
    IcRxState rx;
    IcPinsRxState pins_rx;
    IcAnimState anim;
    IcRenderShadow shadow;
    ScRect current_rect;
    int32_t current_collapsed_h;

    /* Qt bridge + event loop objects (opaque ABI buffers, zero guessed _Znwj) */
    IcQObjectBuf bridge;
    void *bridge_vtable[14];
    IcQMetaObject bridge_meta;
    IcQTimerBuf tick_timer;
    IcQTimerBuf collapse_timer;
    IcQSocketNotifierBuf udp_notifier;
    bool timer_active;
    bool collapse_timer_active;
    bool notifier_active;
    uint64_t collapse_deadline_ms;

    /* UI views created via ViewFactory (NULL in DRYRUN mode) */
    void *parent_layer;
    void *speed_sign;
    void *capsule_container;
    void *bg_image;
    void *icon_image;
    void *avg_title_label;
    void *avg_label;
    void *limit_label;
    void *dist_label;
    void *title_label;

    /* Lazily cached 40x40 marker QImages (assets 13..27) for zero per-frame heap churn */
    IcQImageBuf marker_images[kMarkerImageCount];
    bool marker_loaded[kMarkerImageCount];
    bool marker_failed[kMarkerImageCount];
};

static IcRuntime g_rt;

static const char kBridgeStringData[] =
    "SpeedcamIcBridge\0"   /* 0 */
    "\0"                   /* 17 */
    "onInit()\0"           /* 18 */
    "onTick()\0"           /* 27 */
    "onUdpReadable(int)\0" /* 36 */
    "fd\0"                 /* 55 */
    "onCollapseDone()\0";  /* 58 */

static const uint32_t kBridgeMetaData[] = {
    6u, 0u, 0u, 0u, 4u, 14u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    18u, 17u, 17u, 17u, 0x0au,
    27u, 17u, 17u, 17u, 0x0au,
    36u, 55u, 17u, 17u, 0x0au,
    58u, 17u, 17u, 17u, 0x0au,
    0u
};

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0ULL;
    }
    return static_cast<uint64_t>(ts.tv_sec) * 1000ULL +
           static_cast<uint64_t>(ts.tv_nsec / 1000000LL);
}

static const char *qobject_class_name(const void *qobj) {
    if (qobj == NULL) {
        return NULL;
    }
    const IcQObjectLayout *obj = static_cast<const IcQObjectLayout *>(qobj);
    if (obj->vptr == NULL || obj->vptr[0] == NULL) {
        return NULL;
    }
    typedef const IcQMetaObject *(*MetaObjFn)(const void *);
    MetaObjFn fn = reinterpret_cast<MetaObjFn>(obj->vptr[0]);
    const IcQMetaObject *mo = fn(qobj);
    if (mo == NULL || mo->stringdata == NULL) {
        return NULL;
    }
    return mo->stringdata;
}

static bool display_view_name_equals(void *view, const char *target) {
    if (view == NULL || target == NULL ||
        g_rt.syms.DisplayView_viewName == NULL ||
        g_rt.syms.QString_toUtf8 == NULL ||
        g_rt.syms.QByteArray_data == NULL ||
        g_rt.syms.QByteArray_dtor == NULL ||
        g_rt.syms.QString_dtor == NULL) {
        return false;
    }
    IcQStringBuf qname;
    IcQByteArrayBuf utf8;
    memset(&qname, 0, sizeof(qname));
    memset(&utf8, 0, sizeof(utf8));

    g_rt.syms.DisplayView_viewName(&qname, view);
    g_rt.syms.QString_toUtf8(&utf8, &qname);
    const char *cstr = g_rt.syms.QByteArray_data(&utf8);
    bool match = (cstr != NULL && strcmp(cstr, target) == 0);
    g_rt.syms.QByteArray_dtor(&utf8);
    g_rt.syms.QString_dtor(&qname);
    return match;
}

static bool is_excluded_container_class(const char *cls) {
    if (cls == NULL) {
        return false;
    }
    return strcmp(cls, "ClusterDialDriverAssistReadouts") == 0 ||
           strcmp(cls, "ClusterStatusBar") == 0 ||
           strcmp(cls, "DisplayDeviceHiddenViews") == 0;
}

/* ClusterSignView lives inside ClusterDialDriverAssistReadouts; only prune status bar chrome. */
static bool is_excluded_sign_search_class(const char *cls) {
    if (cls == NULL) {
        return false;
    }
    return strcmp(cls, "ClusterStatusBar") == 0;
}

static void *find_cluster_child_by_class(void *qobj, int depth, const char *target_cls) {
    if (qobj == NULL || depth > 12 || target_cls == NULL) {
        return NULL;
    }
    const char *cls = qobject_class_name(qobj);
    if (cls != NULL && strcmp(cls, target_cls) == 0) {
        return qobj;
    }
    const IcQObjectLayout *layout = static_cast<const IcQObjectLayout *>(qobj);
    if (layout->d_ptr == NULL) {
        return NULL;
    }
    const void *children_list = &layout->d_ptr->children_d;
    int count = g_rt.syms.QListData_size(children_list);
    for (int i = 0; i < count && i < 256; ++i) {
        void **slot = g_rt.syms.QListData_at(children_list, i);
        if (slot == NULL || *slot == NULL) {
            continue;
        }
        void *found = find_cluster_child_by_class(*slot, depth + 1, target_cls);
        if (found != NULL) {
            return found;
        }
    }
    return NULL;
}

static void *find_cluster_sign_view_recursive(
    void *qobj,
    int depth,
    bool allow_hidden,
    void **out_speed_sign) {
    if (qobj == NULL || depth > 12) {
        return NULL;
    }
    const char *cls = qobject_class_name(qobj);
    if (is_excluded_sign_search_class(cls)) {
        return NULL;
    }
    if (!allow_hidden && cls != NULL && strcmp(cls, "DisplayDeviceHiddenViews") == 0) {
        return NULL;
    }
    if (cls != NULL && strcmp(cls, "ClusterSignView") == 0) {
        void *speed_sign = find_cluster_child_by_class(qobj, 0, "ClusterSpeedSign");
        if (speed_sign != NULL) {
            *out_speed_sign = speed_sign;
            return qobj;
        }
        return NULL;
    }
    const IcQObjectLayout *layout = static_cast<const IcQObjectLayout *>(qobj);
    if (layout->d_ptr == NULL) {
        return NULL;
    }
    const void *children_list = &layout->d_ptr->children_d;
    int count = g_rt.syms.QListData_size(children_list);
    for (int i = 0; i < count && i < 256; ++i) {
        void **slot = g_rt.syms.QListData_at(children_list, i);
        if (slot == NULL || *slot == NULL) {
            continue;
        }
        void *found = find_cluster_sign_view_recursive(*slot, depth + 1, allow_hidden, out_speed_sign);
        if (found != NULL) {
            return found;
        }
    }
    return NULL;
}

static bool discover_cluster_sign_view(void **out_sign_view, void **out_speed_sign) {
    *out_sign_view = NULL;
    *out_speed_sign = NULL;
    if (g_rt.syms.DisplayDevice_mDisplays == NULL) {
        return false;
    }
    struct LinkedListNode {
        LinkedListNode *next;
        LinkedListNode *prev;
        void *value;
    };
    LinkedListNode *sentinel = *static_cast<LinkedListNode **>(g_rt.syms.DisplayDevice_mDisplays);
    if (sentinel == NULL) {
        return false;
    }
    for (int pass = 0; pass < 2; ++pass) {
        bool allow_hidden = (pass == 1);
        int guard = 0;
        for (LinkedListNode *it = sentinel->next; it != NULL && it != sentinel && guard < 16; it = it->next, ++guard) {
            void *dev = it->value;
            if (dev == NULL) {
                continue;
            }
            const char *dev_cls = qobject_class_name(dev);
            if (dev_cls != NULL &&
                (strstr(dev_cls, "DriverDisplay") != NULL || strstr(dev_cls, "DisplayDevice") != NULL)) {
                void *speed_sign = NULL;
                void *sign_view = find_cluster_sign_view_recursive(dev, 0, allow_hidden, &speed_sign);
                if (sign_view != NULL && speed_sign != NULL) {
                    *out_sign_view = sign_view;
                    *out_speed_sign = speed_sign;
                    return true;
                }
            }
        }
    }
    return false;
}

static void *find_cluster_overlay_recursive(void *qobj, int depth, void **fallback_container) {
    if (qobj == NULL || depth > 8) {
        return NULL;
    }
    const char *cls = qobject_class_name(qobj);
    if (is_excluded_container_class(cls)) {
        return NULL;
    }

    if (cls != NULL && strcmp(cls, "DisplayLayerViewContainer") == 0) {
        if (display_view_name_equals(qobj, "overlayLayer")) {
            return qobj;
        }
        if (*fallback_container == NULL && display_view_name_equals(qobj, "dialLayer")) {
            *fallback_container = qobj;
        }
    } else if (cls != NULL && strcmp(cls, "DisplayViewContainer") == 0) {
        if (*fallback_container == NULL) {
            *fallback_container = qobj;
        }
    }

    const IcQObjectLayout *layout = static_cast<const IcQObjectLayout *>(qobj);
    if (layout->d_ptr == NULL) {
        return NULL;
    }
    const void *children_list = &layout->d_ptr->children_d;
    int count = g_rt.syms.QListData_size(children_list);
    for (int i = 0; i < count && i < 256; ++i) {
        void **slot = g_rt.syms.QListData_at(children_list, i);
        if (slot == NULL || *slot == NULL) {
            continue;
        }
        void *found = find_cluster_overlay_recursive(*slot, depth + 1, fallback_container);
        if (found != NULL) {
            return found;
        }
    }
    return NULL;
}

static void *discover_cluster_top_container(void) {
    if (g_rt.syms.DisplayDevice_mDisplays == NULL) {
        return NULL;
    }
    struct LinkedListNode {
        LinkedListNode *next;
        LinkedListNode *prev;
        void *value;
    };
    LinkedListNode *sentinel = *static_cast<LinkedListNode **>(g_rt.syms.DisplayDevice_mDisplays);
    if (sentinel == NULL) {
        return NULL;
    }

    void *fallback = NULL;
    int guard = 0;
    for (LinkedListNode *it = sentinel->next; it != NULL && it != sentinel && guard < 16; it = it->next, ++guard) {
        void *dev = it->value;
        if (dev == NULL) {
            continue;
        }
        const char *dev_cls = qobject_class_name(dev);
        if (dev_cls != NULL &&
            (strstr(dev_cls, "DriverDisplay") != NULL || strstr(dev_cls, "DisplayDevice") != NULL)) {
            void *overlay = find_cluster_overlay_recursive(dev, 0, &fallback);
            if (overlay != NULL) {
                return overlay;
            }
            if (fallback != NULL) {
                return fallback;
            }
            return dev;
        }
    }
    return NULL;
}

static void make_skin_color_rgba(uint32_t argb, IcSkinColorBuf *out_sc) {
    IcQColorBuf qc;
    memset(&qc, 0, sizeof(qc));
    g_rt.syms.QColor_ctor_rgba(&qc, argb);
    g_rt.syms.QColor_setRgba(&qc, argb);
    g_rt.syms.SkinColor_ctor_qcolor(out_sc, &qc);
}

static int theme_capsule_asset_idx(IcThemeMode theme) {
    switch (theme) {
        case IC_THEME_NIGHT:
            return 1; /* night/maps/speed_capsule.png */
        case IC_THEME_DARK_DAY:
            return 2; /* darkDay/maps/speed_capsule.png */
        case IC_THEME_DAY:
        default:
            return 0; /* day/maps/speed_capsule.png */
    }
}

static int icon_asset_idx(IcIconKind icon, IcThemeMode theme) {
    bool night = (theme == IC_THEME_NIGHT || theme == IC_THEME_DARK_DAY);
    switch (icon) {
        case IC_ICON_SPEED_CAMERA:
            return night ? 4 : 3;
        case IC_ICON_RED_LIGHT_CAMERA:
            return night ? 6 : 5;
        case IC_ICON_DANGER_ZONE:
            return night ? 8 : 7;
        case IC_ICON_AVERAGE_SPEED_CAMERA:
            return night ? 10 : 9;
        case IC_ICON_MOBILE_SPEED_CAMERA:
            return night ? 12 : 11;
        case IC_ICON_NONE:
        default:
            return -1;
    }
}

static void set_label_utf8(void *label, const char *text) {
    if (label == NULL || text == NULL) {
        return;
    }
    IcQStringBuf qstr;
    memset(&qstr, 0, sizeof(qstr));
    g_rt.syms.QString_fromUtf8(&qstr, text, -1);
    g_rt.syms.LabelView_setText(label, &qstr);
    g_rt.syms.QString_dtor(&qstr);
}

static void apply_label_style(void *label, const char *spec) {
    if (label == NULL || spec == NULL) {
        return;
    }
    IcQStringBuf qspec;
    IcStyleBuf style;
    memset(&qspec, 0, sizeof(qspec));
    memset(&style, 0, sizeof(style));
    g_rt.syms.QString_fromUtf8(&qspec, spec, -1);
    g_rt.syms.Style_ctor_qstr(&style, &qspec);
    g_rt.syms.LabelView_setStyle(label, &style, 1u);
    g_rt.syms.Style_dtor(&style);
    g_rt.syms.QString_dtor(&qspec);
}

static bool build_asset_path(size_t idx, char *out, size_t out_sz) {
    if (idx >= SC_IC_ASSET_COUNT || g_rt.asset_dir == NULL || out == NULL || out_sz == 0u) {
        return false;
    }
    int n = snprintf(out, out_sz, "%s/%s", g_rt.asset_dir, sc_ic_embedded_assets[idx].rel_path);
    return (n > 0 && static_cast<size_t>(n) < out_sz);
}

static void theme_text_colors(IcThemeMode theme, uint32_t *primary_out, uint32_t *secondary_out) {
    switch (theme) {
        case IC_THEME_NIGHT:
            *primary_out = IC_COLOR_NIGHT_PRIMARY;
            *secondary_out = IC_COLOR_NIGHT_SECONDARY;
            break;
        case IC_THEME_DARK_DAY:
            *primary_out = IC_COLOR_DARKDAY_PRIMARY;
            *secondary_out = IC_COLOR_DARKDAY_SECONDARY;
            break;
        case IC_THEME_DAY:
        default:
            *primary_out = IC_COLOR_DAY_PRIMARY;
            *secondary_out = IC_COLOR_DAY_SECONDARY;
            break;
    }
}

static void qt_op_set_visible(void *ctx, bool visible) {
    IcRuntime *rt = static_cast<IcRuntime *>(ctx);
    if (rt->capsule_container == NULL) {
        return;
    }
    if (!rt->nested_in_sign_view) {
        rt->syms.DisplayView_show(rt->capsule_container, visible ? 1u : 0u);
        if (visible) {
            rt->syms.DisplayView_raise(rt->capsule_container, NULL);
        }
        return;
    }

    IcAnimPhase prev_phase = rt->anim.phase;
    IcAnimAction act = ic_anim_set_want_visible(&rt->anim, visible);
    if (act == IC_ANIM_ACT_EXPAND) {
        if (rt->collapse_timer_active) {
            rt->syms.QTimer_stop(&rt->collapse_timer);
        }
        rt->collapse_deadline_ms = 0ULL;

        int32_t target_h = (rt->current_rect.h > 0) ? rt->current_rect.h : SC_IC_CAPSULE_H;
        int32_t target_w = (rt->current_rect.w > 0) ? rt->current_rect.w : SC_IC_CAPSULE_W;
        int32_t ch = (rt->current_collapsed_h > 0) ? rt->current_collapsed_h : SC_IC_CAPSULE_COLLAPSED_H;

        if (prev_phase == IC_ANIM_HIDDEN) {
            rt->syms.DisplayView_resizeTo(rt->capsule_container, target_w, ch, 0.0f, kEaseOut, 0.0f);
            if (rt->bg_image != NULL) {
                rt->syms.DisplayView_resizeTo(rt->bg_image, target_w, ch, 0.0f, kEaseOut, 0.0f);
            }
        }
        rt->syms.DisplayView_show(rt->capsule_container, 1u);
        rt->syms.DisplayView_setHeight(rt->capsule_container, target_h, 0.35f, kEaseOut, 0.0f);
        if (rt->bg_image != NULL) {
            rt->syms.DisplayView_setHeight(rt->bg_image, target_h, 0.35f, kEaseOut, 0.0f);
        }
        if (rt->icon_image != NULL) {
            rt->syms.DisplayView_fadeIn(rt->icon_image, 0.20f, kEaseOut, 0.15f);
        }
        if (rt->avg_title_label != NULL) {
            rt->syms.DisplayView_fadeIn(rt->avg_title_label, 0.20f, kEaseOut, 0.15f);
        }
        if (rt->avg_label != NULL) {
            rt->syms.DisplayView_fadeIn(rt->avg_label, 0.20f, kEaseOut, 0.15f);
        }
        if (rt->title_label != NULL) {
            rt->syms.DisplayView_fadeIn(rt->title_label, 0.20f, kEaseOut, 0.15f);
        }
        if (rt->dist_label != NULL) {
            rt->syms.DisplayView_fadeIn(rt->dist_label, 0.20f, kEaseOut, 0.15f);
        }
    } else if (act == IC_ANIM_ACT_COLLAPSE) {
        int32_t ch = (rt->current_collapsed_h > 0) ? rt->current_collapsed_h : SC_IC_CAPSULE_COLLAPSED_H;
        rt->syms.DisplayView_setHeight(rt->capsule_container, ch, 0.35f, kEaseIn, 0.0f);
        if (rt->bg_image != NULL) {
            rt->syms.DisplayView_setHeight(rt->bg_image, ch, 0.35f, kEaseIn, 0.0f);
        }
        rt->collapse_deadline_ms = monotonic_ms() + SC_IC_ANIM_DURATION_MS;
        if (rt->collapse_timer_active) {
            rt->syms.QTimer_stop(&rt->collapse_timer);
            rt->syms.QTimer_start(&rt->collapse_timer, static_cast<int>(SC_IC_ANIM_DURATION_MS));
        }
    }
}

static void qt_op_set_geometry(void *ctx, ScRect rect) {
    IcRuntime *rt = static_cast<IcRuntime *>(ctx);
    float raw_scale = (isfinite(rt->layout_scale) && rt->layout_scale >= 1.0f) ? rt->layout_scale : 1.0f;
    float s = rt->apply_scale ? raw_scale : 1.0f;

    if (rt->nested_in_sign_view) {
        int32_t ch = (rt->current_collapsed_h > 0) ? rt->current_collapsed_h : SC_IC_CAPSULE_COLLAPSED_H;
        int32_t init_h = (rt->anim.phase == IC_ANIM_EXPANDED) ? rect.h : ch;
        if (rt->capsule_container != NULL) {
            rt->syms.DisplayView_moveTo(rt->capsule_container, rect.x, rect.y, 0.0f, kEaseOut, 0.0f);
            rt->syms.DisplayView_resizeTo(rt->capsule_container, rect.w, init_h, 0.0f, kEaseOut, 0.0f);
        }
        if (rt->bg_image != NULL) {
            rt->syms.DisplayView_moveTo(rt->bg_image, 0, 0, 0.0f, kEaseOut, 0.0f);
            rt->syms.DisplayView_resizeTo(rt->bg_image, rect.w, init_h, 0.0f, kEaseOut, 0.0f);
        }
        if (rt->avg_label != NULL) {
            int y = static_cast<int>(lroundf(74.0f * s));
            int h = static_cast<int>(lroundf(28.0f * s));
            rt->syms.DisplayView_moveTo(rt->avg_label, 2, y, 0.0f, kEaseOut, 0.0f);
            rt->syms.DisplayView_resizeTo(rt->avg_label, rect.w - 4, h, 0.0f, kEaseOut, 0.0f);
            if (rt->apply_scale) {
                rt->syms.LabelView_setFontSize(rt->avg_label, static_cast<int>(lroundf(24.0f * s)), 1u);
            }
        }
        if (rt->icon_image != NULL) {
            int icon_sz = static_cast<int>(lroundf(24.0f * s));
            int icon_x = (rect.w - icon_sz) / 2;
            int icon_y = static_cast<int>(lroundf(76.0f * s));
            rt->syms.DisplayView_moveTo(rt->icon_image, icon_x, icon_y, 0.0f, kEaseOut, 0.0f);
            rt->syms.DisplayView_resizeTo(rt->icon_image, icon_sz, icon_sz, 0.0f, kEaseOut, 0.0f);
        }
        if (rt->avg_title_label != NULL) {
            int y = static_cast<int>(lroundf(102.0f * s));
            int h = static_cast<int>(lroundf(18.0f * s));
            rt->syms.DisplayView_moveTo(rt->avg_title_label, 2, y, 0.0f, kEaseOut, 0.0f);
            rt->syms.DisplayView_resizeTo(rt->avg_title_label, rect.w - 4, h, 0.0f, kEaseOut, 0.0f);
            if (rt->apply_scale) {
                rt->syms.LabelView_setFontSize(rt->avg_title_label, static_cast<int>(lroundf(13.0f * s)), 1u);
            }
        }
        if (rt->dist_label != NULL) {
            int y = static_cast<int>(lroundf(128.0f * s));
            int h = static_cast<int>(lroundf(28.0f * s));
            rt->syms.DisplayView_moveTo(rt->dist_label, 2, y, 0.0f, kEaseOut, 0.0f);
            rt->syms.DisplayView_resizeTo(rt->dist_label, rect.w - 4, h, 0.0f, kEaseOut, 0.0f);
            if (rt->apply_scale) {
                rt->syms.LabelView_setFontSize(rt->dist_label, static_cast<int>(lroundf(24.0f * s)), 1u);
            }
        }
        if (rt->title_label != NULL) {
            int y = static_cast<int>(lroundf(156.0f * s));
            int h = static_cast<int>(lroundf(34.0f * s));
            rt->syms.DisplayView_moveTo(rt->title_label, 2, y, 0.0f, kEaseOut, 0.0f);
            rt->syms.DisplayView_resizeTo(rt->title_label, rect.w - 4, h, 0.0f, kEaseOut, 0.0f);
            if (rt->apply_scale) {
                rt->syms.LabelView_setFontSize(rt->title_label, static_cast<int>(lroundf(13.0f * s)), 1u);
            }
        }
        return;
    }

    if (rt->capsule_container != NULL) {
        rt->syms.DisplayView_moveTo(rt->capsule_container, rect.x, rect.y, 0.0f, kEaseOut, 0.0f);
        rt->syms.DisplayView_resizeTo(rt->capsule_container, rect.w, rect.h, 0.0f, kEaseOut, 0.0f);
    }
    if (rt->bg_image != NULL) {
        rt->syms.DisplayView_moveTo(rt->bg_image, 0, 0, 0.0f, kEaseOut, 0.0f);
        rt->syms.DisplayView_resizeTo(rt->bg_image, rect.w, rect.h, 0.0f, kEaseOut, 0.0f);
    }
    if (rt->icon_image != NULL) {
        int icon_sz = static_cast<int>(lroundf(24.0f * s));
        int icon_x = (rect.w - icon_sz) / 2;
        int icon_y = static_cast<int>(lroundf(8.0f * s));
        rt->syms.DisplayView_moveTo(rt->icon_image, icon_x, icon_y, 0.0f, kEaseOut, 0.0f);
        rt->syms.DisplayView_resizeTo(rt->icon_image, icon_sz, icon_sz, 0.0f, kEaseOut, 0.0f);
    }
    if (rt->avg_label != NULL) {
        int y = static_cast<int>(lroundf(36.0f * s));
        int h = static_cast<int>(lroundf(26.0f * s));
        rt->syms.DisplayView_moveTo(rt->avg_label, 2, y, 0.0f, kEaseOut, 0.0f);
        rt->syms.DisplayView_resizeTo(rt->avg_label, rect.w - 4, h, 0.0f, kEaseOut, 0.0f);
        if (rt->apply_scale) {
            rt->syms.LabelView_setFontSize(rt->avg_label, static_cast<int>(lroundf(22.0f * s)), 1u);
        }
    }
    if (rt->avg_title_label != NULL) {
        int y = static_cast<int>(lroundf(62.0f * s));
        int h = static_cast<int>(lroundf(16.0f * s));
        rt->syms.DisplayView_moveTo(rt->avg_title_label, 2, y, 0.0f, kEaseOut, 0.0f);
        rt->syms.DisplayView_resizeTo(rt->avg_title_label, rect.w - 4, h, 0.0f, kEaseOut, 0.0f);
        if (rt->apply_scale) {
            rt->syms.LabelView_setFontSize(rt->avg_title_label, static_cast<int>(lroundf(12.0f * s)), 1u);
        }
    }
    if (rt->dist_label != NULL) {
        int y = static_cast<int>(lroundf(84.0f * s));
        int h = static_cast<int>(lroundf(24.0f * s));
        rt->syms.DisplayView_moveTo(rt->dist_label, 2, y, 0.0f, kEaseOut, 0.0f);
        rt->syms.DisplayView_resizeTo(rt->dist_label, rect.w - 4, h, 0.0f, kEaseOut, 0.0f);
        if (rt->apply_scale) {
            rt->syms.LabelView_setFontSize(rt->dist_label, static_cast<int>(lroundf(20.0f * s)), 1u);
        }
    }
    if (rt->title_label != NULL) {
        int y = static_cast<int>(lroundf(108.0f * s));
        int h = static_cast<int>(lroundf(30.0f * s));
        rt->syms.DisplayView_moveTo(rt->title_label, 2, y, 0.0f, kEaseOut, 0.0f);
        rt->syms.DisplayView_resizeTo(rt->title_label, rect.w - 4, h, 0.0f, kEaseOut, 0.0f);
        if (rt->apply_scale) {
            rt->syms.LabelView_setFontSize(rt->title_label, static_cast<int>(lroundf(12.0f * s)), 1u);
        }
    }
}

static void qt_op_set_theme(void *ctx, IcThemeMode theme) {
    IcRuntime *rt = static_cast<IcRuntime *>(ctx);
    if (rt->bg_image != NULL) {
        int idx = theme_capsule_asset_idx(theme);
        char path[512];
        if (build_asset_path(static_cast<size_t>(idx), path, sizeof(path))) {
            IcQStringBuf qpath;
            memset(&qpath, 0, sizeof(qpath));
            rt->syms.QString_fromUtf8(&qpath, path, -1);
            rt->syms.ImageView_setImageNineSlice(rt->bg_image, &qpath, 10, 36, 36);
            rt->syms.QString_dtor(&qpath);
        }
    }
    uint32_t primary_argb = IC_COLOR_DAY_PRIMARY;
    uint32_t secondary_argb = IC_COLOR_DAY_SECONDARY;
    theme_text_colors(theme, &primary_argb, &secondary_argb);

    IcSkinColorBuf primary_sc;
    IcSkinColorBuf secondary_sc;
    make_skin_color_rgba(primary_argb, &primary_sc);
    make_skin_color_rgba(secondary_argb, &secondary_sc);

    if (rt->avg_title_label != NULL) {
        rt->syms.LabelView_setColor(rt->avg_title_label, &secondary_sc, 0u);
    }
    if (rt->title_label != NULL) {
        rt->syms.LabelView_setColor(rt->title_label, &secondary_sc, 0u);
    }
    if (rt->dist_label != NULL) {
        rt->syms.LabelView_setColor(rt->dist_label, &primary_sc, 0u);
    }
    if (rt->limit_label != NULL) {
        rt->syms.LabelView_setColor(rt->limit_label, &primary_sc, 0u);
    }
    rt->syms.SkinColor_dtor(&secondary_sc);
    rt->syms.SkinColor_dtor(&primary_sc);
}

static void qt_op_set_icon(void *ctx, IcIconKind icon, IcThemeMode theme) {
    IcRuntime *rt = static_cast<IcRuntime *>(ctx);
    if (rt->icon_image == NULL) {
        return;
    }
    int idx = icon_asset_idx(icon, theme);
    if (idx < 0) {
        rt->syms.DisplayView_show(rt->icon_image, 0u);
        return;
    }
    char path[512];
    if (!build_asset_path(static_cast<size_t>(idx), path, sizeof(path))) {
        rt->syms.DisplayView_show(rt->icon_image, 0u);
        return;
    }
    IcQStringBuf qpath;
    memset(&qpath, 0, sizeof(qpath));
    rt->syms.QString_fromUtf8(&qpath, path, -1);
    rt->syms.ImageView_setImageQString(rt->icon_image, &qpath, kResizeScaled);
    rt->syms.QString_dtor(&qpath);
    rt->syms.DisplayView_show(rt->icon_image, 1u);
}

static void qt_op_set_avg_title(void *ctx, const char *title) {
    IcRuntime *rt = static_cast<IcRuntime *>(ctx);
    set_label_utf8(rt->avg_title_label, title);
}

static void qt_op_set_avg_text(void *ctx, const char *text) {
    IcRuntime *rt = static_cast<IcRuntime *>(ctx);
    set_label_utf8(rt->avg_label, text);
}

static void qt_op_set_avg_color(void *ctx, uint32_t argb) {
    IcRuntime *rt = static_cast<IcRuntime *>(ctx);
    if (rt->avg_label == NULL) {
        return;
    }
    IcSkinColorBuf sc;
    make_skin_color_rgba(argb, &sc);
    rt->syms.LabelView_setColor(rt->avg_label, &sc, 0u);
    rt->syms.SkinColor_dtor(&sc);
}

static void qt_op_set_limit_text(void *ctx, const char *text) {
    IcRuntime *rt = static_cast<IcRuntime *>(ctx);
    set_label_utf8(rt->limit_label, text);
}

static void qt_op_set_dist_text(void *ctx, const char *text) {
    IcRuntime *rt = static_cast<IcRuntime *>(ctx);
    set_label_utf8(rt->dist_label, text);
}

static void qt_op_set_dist_title(void *ctx, const char *title) {
    IcRuntime *rt = static_cast<IcRuntime *>(ctx);
    set_label_utf8(rt->title_label, title);
}

static const IcRenderOps kQtRenderOps = {
    qt_op_set_visible,
    qt_op_set_geometry,
    qt_op_set_theme,
    qt_op_set_icon,
    qt_op_set_avg_title,
    qt_op_set_avg_text,
    qt_op_set_avg_color,
    qt_op_set_limit_text,
    qt_op_set_dist_text,
    qt_op_set_dist_title
};

static bool create_capsule_widgets(bool allow_fallback) {
    if (g_rt.widgets_created) {
        return true;
    }

    void *sign_view = NULL;
    void *speed_sign = NULL;
    if (discover_cluster_sign_view(&sign_view, &speed_sign)) {
        g_rt.nested_in_sign_view = true;
        g_rt.parent_layer = sign_view;
        g_rt.speed_sign = speed_sign;
    } else if (!allow_fallback) {
        return true;
    } else {
        fprintf(stderr, "[speedcam_ic] warning: ClusterSignView/ClusterSpeedSign not found, falling back to overlayLayer\n");
        g_rt.nested_in_sign_view = false;
        g_rt.parent_layer = discover_cluster_top_container();
        if (g_rt.parent_layer == NULL) {
            fprintf(stderr, "[speedcam_ic] fail-closed: ClusterUI top container not found\n");
            return false;
        }
    }

    IcStyleBuf empty_style;
    IcQStringBuf empty_qstr;
    memset(&empty_style, 0, sizeof(empty_style));
    memset(&empty_qstr, 0, sizeof(empty_qstr));
    g_rt.syms.Style_ctor(&empty_style);
    g_rt.syms.QString_ctor(&empty_qstr);

    g_rt.capsule_container = g_rt.syms.ViewFactory_createContainer(g_rt.parent_layer, &empty_style);
    if (g_rt.capsule_container != NULL) {
        g_rt.syms.DisplayView_setUseLayer(g_rt.capsule_container, 1u, 0u);
        g_rt.syms.DisplayView_show(g_rt.capsule_container, 0u);
        if (g_rt.nested_in_sign_view && g_rt.speed_sign != NULL) {
            g_rt.syms.DisplayView_lower(g_rt.capsule_container, g_rt.speed_sign);
        }

        g_rt.bg_image = g_rt.syms.ViewFactory_createImage(g_rt.capsule_container, NULL, &empty_style);
        g_rt.avg_title_label = g_rt.syms.ViewFactory_createLabel(g_rt.capsule_container, &empty_qstr, &empty_style);
        g_rt.avg_label = g_rt.syms.ViewFactory_createLabel(g_rt.capsule_container, &empty_qstr, &empty_style);
        g_rt.dist_label = g_rt.syms.ViewFactory_createLabel(g_rt.capsule_container, &empty_qstr, &empty_style);
        g_rt.title_label = g_rt.syms.ViewFactory_createLabel(g_rt.capsule_container, &empty_qstr, &empty_style);

        if (g_rt.nested_in_sign_view) {
            if (g_rt.avg_label != NULL) {
                apply_label_style(g_rt.avg_label, "Font:mediumNumerical; FontSize:24");
                g_rt.syms.LabelView_setAlignmentFlags(g_rt.avg_label, kAlignCenter);
            }
            if (g_rt.avg_title_label != NULL) {
                apply_label_style(g_rt.avg_title_label, "Font:medium; FontSize:13; Alignment:center");
                set_label_utf8(g_rt.avg_title_label, "Average");
            }
            if (g_rt.dist_label != NULL) {
                apply_label_style(g_rt.dist_label, "Font:mediumNumerical; FontSize:24");
                g_rt.syms.LabelView_setAlignmentFlags(g_rt.dist_label, kAlignCenter);
            }
            if (g_rt.title_label != NULL) {
                apply_label_style(g_rt.title_label, "Font:medium; FontSize:13; Alignment:center|wordwrap");
            }
            if (g_rt.allow_approach_alert) {
                g_rt.icon_image = g_rt.syms.ViewFactory_createImage(g_rt.capsule_container, NULL, &empty_style);
                if (g_rt.icon_image != NULL) {
                    g_rt.syms.DisplayView_show(g_rt.icon_image, 0u);
                }
            }
        } else {
            g_rt.icon_image = g_rt.syms.ViewFactory_createImage(g_rt.capsule_container, NULL, &empty_style);
            if (g_rt.icon_image != NULL) {
                g_rt.syms.DisplayView_show(g_rt.icon_image, 0u);
            }
            if (g_rt.avg_label != NULL) {
                apply_label_style(g_rt.avg_label, "Font:mediumNumerical; FontSize:22");
                g_rt.syms.LabelView_setAlignmentFlags(g_rt.avg_label, kAlignCenter);
            }
            if (g_rt.avg_title_label != NULL) {
                apply_label_style(g_rt.avg_title_label, "Font:medium; FontSize:12; Alignment:center");
                set_label_utf8(g_rt.avg_title_label, "Average");
            }
            if (g_rt.dist_label != NULL) {
                apply_label_style(g_rt.dist_label, "Font:mediumNumerical; FontSize:20");
                g_rt.syms.LabelView_setAlignmentFlags(g_rt.dist_label, kAlignCenter);
            }
            if (g_rt.title_label != NULL) {
                apply_label_style(g_rt.title_label, "Font:medium; FontSize:12; Alignment:center|wordwrap");
            }
        }
    }

    g_rt.syms.QString_dtor(&empty_qstr);
    g_rt.syms.Style_dtor(&empty_style);

    bool ok = (g_rt.capsule_container != NULL && g_rt.bg_image != NULL &&
               g_rt.avg_title_label != NULL && g_rt.avg_label != NULL &&
               g_rt.dist_label != NULL && g_rt.title_label != NULL);
    if (!g_rt.nested_in_sign_view || g_rt.allow_approach_alert) {
        ok = ok && (g_rt.icon_image != NULL);
    }
    if (!ok) {
        fprintf(stderr, "[speedcam_ic] fail-closed: ViewFactory widget creation returned NULL\n");
        if (g_rt.capsule_container != NULL) {
            g_rt.syms.DisplayView_show(g_rt.capsule_container, 0u);
        }
        return false;
    }
    g_rt.widgets_created = true;
    return true;
}

static int open_tsic_udp_socket(void) {
    uint16_t port = TSIC_UDP_PORT;
    const char *env_port = getenv("SPEEDCAM_IC_PORT");
    if (env_port != NULL && env_port[0] != '\0') {
        char *end = NULL;
        unsigned long parsed = strtoul(env_port, &end, 10);
        if (end != env_port && *end == '\0' && parsed >= 1024UL && parsed <= 65535UL) {
            port = static_cast<uint16_t>(parsed);
        }
    }

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        fprintf(stderr, "[speedcam_ic] socket() failed: %s\n", strerror(errno));
        return -1;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    int fdflags = fcntl(fd, F_GETFD, 0);
    if (fdflags >= 0) {
        (void)fcntl(fd, F_SETFD, fdflags | FD_CLOEXEC);
    }

    int reuse = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);

    if (bind(fd, reinterpret_cast<const struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        fprintf(stderr, "[speedcam_ic] bind(:%u) failed: %s\n",
                static_cast<unsigned>(port), strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static void maybe_write_healthy(uint64_t now_ms) {
    if (g_rt.healthy_written || g_rt.init_ms == 0ULL || now_ms < g_rt.init_ms) {
        return;
    }
    if ((now_ms - g_rt.init_ms) < kHealthyDelayMs) {
        return;
    }
    char msg[192];
    snprintf(msg, sizeof(msg), "ok mode=%s elapsed_ms=%llu nested=%d scale=%.2f apply_scale=%d",
             g_rt.dry_run ? "dryrun" : "visual",
             static_cast<unsigned long long>(now_ms - g_rt.init_ms),
             g_rt.nested_in_sign_view ? 1 : 0,
             static_cast<double>(g_rt.layout_scale),
             g_rt.apply_scale ? 1 : 0);
    if (ic_write_healthy_atomic(g_rt.healthy_path, msg) == 0) {
        g_rt.healthy_written = true;
        fprintf(stderr, "[speedcam_ic] %s healthy after %llu ms (%s)\n",
                g_rt.dry_run ? "dry-run" : "normal",
                static_cast<unsigned long long>(now_ms - g_rt.init_ms),
                g_rt.healthy_path);
    }
}

static void sync_ui_now(void) {
    if (g_rt.dry_run || g_rt.failed_closed || !g_rt.widgets_created) {
        return;
    }
    IcUiTarget target;
    ic_build_ui_target_ex(
        &g_rt.rx,
        g_rt.layout_scale,
        g_rt.is_rhd,
        g_rt.nested_in_sign_view,
        g_rt.allow_approach_alert,
        g_rt.apply_scale,
        &target);
    g_rt.current_rect = target.rect;
    g_rt.current_collapsed_h = target.collapsed_h;
    (void)ic_render_apply_delta(&g_rt.shadow, &target, &kQtRenderOps, &g_rt);
}

static void on_collapse_done(void) {
    if (g_rt.collapse_timer_active) {
        g_rt.syms.QTimer_stop(&g_rt.collapse_timer);
    }
    if (g_rt.failed_closed || g_rt.dry_run || g_rt.anim.phase != IC_ANIM_COLLAPSING) {
        return;
    }
    uint64_t now_ms = monotonic_ms();
    if (g_rt.collapse_deadline_ms != 0ULL && (now_ms + 50ULL) < g_rt.collapse_deadline_ms) {
        uint64_t rem = g_rt.collapse_deadline_ms - now_ms;
        if (g_rt.collapse_timer_active) {
            g_rt.syms.QTimer_start(&g_rt.collapse_timer, static_cast<int>(rem));
        }
        return;
    }
    if (ic_anim_on_collapse_timer(&g_rt.anim) == IC_ANIM_ACT_HIDE_NOW) {
        g_rt.collapse_deadline_ms = 0ULL;
        if (g_rt.capsule_container != NULL) {
            g_rt.syms.DisplayView_show(g_rt.capsule_container, 0u);
        }
    }
}

static void on_init(void) {
    if (g_rt.initialized || g_rt.failed_closed) {
        return;
    }
    g_rt.initialized = true;
    g_rt.init_ms = monotonic_ms();

    const char *hp = getenv("SPEEDCAM_IC_HEALTHY_PATH");
    g_rt.healthy_path = (hp != NULL && hp[0] != '\0') ? hp : kDefaultHealthyPath;
    if (!ic_validate_healthy_path(g_rt.healthy_path)) {
        fprintf(stderr, "[speedcam_ic] fail-closed: invalid healthy path %s\n", g_rt.healthy_path);
        g_rt.failed_closed = true;
        return;
    }

    if (!g_rt.dry_run) {
        if (!ic_validate_healthy_path(g_rt.asset_dir)) {
            fprintf(stderr, "[speedcam_ic] fail-closed: invalid asset dir %s\n",
                    g_rt.asset_dir != NULL ? g_rt.asset_dir : "(null)");
            g_rt.failed_closed = true;
            return;
        }
        char err_buf[256];
        if (ic_materialize_assets(g_rt.asset_dir, err_buf, sizeof(err_buf)) != 0) {
            fprintf(stderr, "[speedcam_ic] fail-closed: ic_materialize_assets failed: %s\n", err_buf);
            g_rt.failed_closed = true;
            return;
        }

        g_rt.layout_scale = g_rt.syms.ClusterUtils_layoutScale();
        g_rt.is_rhd = (g_rt.syms.VehicleUtils_rightHandDrive() != 0u);
        if (!create_capsule_widgets(false)) {
            g_rt.failed_closed = true;
            return;
        }
        g_rt.udp_fd = open_tsic_udp_socket();
        if (g_rt.udp_fd < 0) {
            g_rt.failed_closed = true;
            return;
        }
        g_rt.syms.QTimer_ctor(&g_rt.collapse_timer, NULL);
        g_rt.syms.QObject_connect(&g_rt.collapse_timer, "2timeout()",
                                  &g_rt.bridge, "1onCollapseDone()", 0);
        g_rt.collapse_timer_active = true;

        g_rt.syms.QSocketNotifier_ctor(&g_rt.udp_notifier, g_rt.udp_fd, 0 /* Read */, NULL);
        g_rt.syms.QObject_connect(&g_rt.udp_notifier, "2activated(int)",
                                  &g_rt.bridge, "1onUdpReadable(int)", 0);
        g_rt.syms.QSocketNotifier_setEnabled(&g_rt.udp_notifier, 1u);
        g_rt.notifier_active = true;
    } else {
        fprintf(stderr, "[speedcam_ic] dry-run mode initialized (0 UI widgets)\n");
    }

    g_rt.syms.QTimer_ctor(&g_rt.tick_timer, NULL);
    g_rt.syms.QObject_connect(&g_rt.tick_timer, "2timeout()",
                              &g_rt.bridge, "1onTick()", 0);
    g_rt.syms.QTimer_start(&g_rt.tick_timer, kTimerPeriodMs);
    g_rt.timer_active = true;
}

static void on_tick(void) {
    if (g_rt.failed_closed) {
        return;
    }
    uint64_t now_ms = monotonic_ms();
    if (!g_rt.dry_run) {
        if (!g_rt.widgets_created) {
            bool allow_fallback = (g_rt.init_ms != 0ULL && now_ms >= g_rt.init_ms &&
                                   (now_ms - g_rt.init_ms) >= kSignDiscoveryRetryMs);
            if (!create_capsule_widgets(allow_fallback)) {
                g_rt.failed_closed = true;
                return;
            }
            if (g_rt.widgets_created && g_rt.rx.has_packet && !g_rt.rx.expired) {
                sync_ui_now();
            }
        }
        if (ic_rx_check_expiry(&g_rt.rx, now_ms)) {
            sync_ui_now();
        }
        (void)ic_pins_rx_check_expiry(&g_rt.pins_rx, now_ms);
    }
    maybe_write_healthy(now_ms);
}

static void on_udp_readable(int fd) {
    if (g_rt.failed_closed || g_rt.dry_run || fd < 0) {
        return;
    }
    uint8_t buf[512];
    bool changed = false;
    uint64_t now_ms = monotonic_ms();

    for (int iter = 0; iter < 32; ++iter) {
        ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, NULL, NULL);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            break;
        }
        if (static_cast<size_t>(n) == TSIC_PACKET_SIZE) {
            if (ic_rx_ingest(&g_rt.rx, buf, static_cast<size_t>(n), now_ms)) {
                changed = true;
            }
        } else if (static_cast<size_t>(n) == TSIP_PACKET_SIZE) {
            (void)ic_pins_rx_ingest(&g_rt.pins_rx, buf, static_cast<size_t>(n), now_ms);
        }
    }

    if (changed) {
        if (!g_rt.widgets_created) {
            if (!create_capsule_widgets(true)) {
                g_rt.failed_closed = true;
                return;
            }
        }
        sync_ui_now();
    }
}

static const IcQMetaObject *bridge_meta_object(const void *self) {
    (void)self;
    return &g_rt.bridge_meta;
}

static int bridge_qt_metacall(void *self, int call, int id, void **argv) {
    int r = g_rt.syms.QObject_qt_metacall(self, call, id, argv);
    if (r < 0) {
        return r;
    }
    if (call == 0 /* QMetaObject::InvokeMetaMethod */) {
        if (r == 0) {
            on_init();
        } else if (r == 1) {
            on_tick();
        } else if (r == 2) {
            int fd = (argv != NULL && argv[1] != NULL) ? *static_cast<int *>(argv[1]) : g_rt.udp_fd;
            on_udp_readable(fd);
        } else if (r == 3) {
            on_collapse_done();
        }
        r -= 4;
    }
    return r;
}

static void setup_qt_bridge(void) {
    g_rt.bridge_meta.superdata = g_rt.syms.QObject_staticMetaObject;
    g_rt.bridge_meta.stringdata = kBridgeStringData;
    g_rt.bridge_meta.data = kBridgeMetaData;
    g_rt.bridge_meta.extradata = NULL;

    g_rt.syms.QObject_ctor(&g_rt.bridge, NULL);

    /* Copy _ZTV7QObject (2 header words + 12 virtual slots) and override metaObject + qt_metacall */
    memcpy(g_rt.bridge_vtable, g_rt.syms.QObject_vtable, sizeof(g_rt.bridge_vtable));
    g_rt.bridge_vtable[2] = reinterpret_cast<void *>(&bridge_meta_object);
    g_rt.bridge_vtable[4] = reinterpret_cast<void *>(&bridge_qt_metacall);

    IcQObjectLayout *layout = reinterpret_cast<IcQObjectLayout *>(&g_rt.bridge);
    layout->vptr = &g_rt.bridge_vtable[2];
}

static const IcQImageBuf *get_cached_marker_image(uint8_t cam_type, IcThemeMode theme) {
    int asset_idx = ic_marker_asset_index(cam_type, theme);
    if (asset_idx < kMarkerAssetBase || asset_idx >= static_cast<int>(SC_IC_ASSET_COUNT)) {
        return NULL;
    }
    size_t slot = static_cast<size_t>(asset_idx - kMarkerAssetBase);
    if (g_rt.marker_loaded[slot]) {
        return &g_rt.marker_images[slot];
    }
    if (g_rt.marker_failed[slot]) {
        return NULL;
    }
    char path[512];
    if (!build_asset_path(static_cast<size_t>(asset_idx), path, sizeof(path))) {
        g_rt.marker_failed[slot] = true;
        return NULL;
    }
    memset(&g_rt.marker_images[slot], 0, sizeof(g_rt.marker_images[slot]));
    g_rt.syms.QImage_ctor_cstr(&g_rt.marker_images[slot], path, "PNG");
    if (g_rt.syms.QImage_isNull(&g_rt.marker_images[slot]) != 0u) {
        g_rt.syms.QImage_dtor(&g_rt.marker_images[slot]);
        g_rt.marker_failed[slot] = true;
        return NULL;
    }
    g_rt.marker_loaded[slot] = true;
    return &g_rt.marker_images[slot];
}

static void render_ic_map_pins(const void *map_xform, void *painter) {
    uint64_t now_ms = monotonic_ms();
    (void)ic_pins_rx_check_expiry(&g_rt.pins_rx, now_ms);
    if (!g_rt.pins_rx.has_packet || g_rt.pins_rx.expired) {
        return;
    }

    uint8_t count = g_rt.pins_rx.pkt.pin_count;
    if (count == 0u) {
        return;
    }
    if (count > TSIP_MAX_PINS) {
        count = TSIP_MAX_PINS;
    }

    IcThemeMode theme = ic_pin_theme_from_flags(g_rt.pins_rx.pkt.flags);

    ScScreenPinIn sp_in[TSIP_MAX_PINS];
    uint8_t orig_idx[TSIP_MAX_PINS];
    size_t sp_n = 0u;

    for (uint8_t i = 0u; i < count; ++i) {
        const TsipPin &pin = g_rt.pins_rx.pkt.pins[i];
        IcLocationCoordinateBuf coord;
        memset(&coord, 0, sizeof(coord));
        g_rt.syms.LocationCoordinate_ctor_dd(
            &coord,
            static_cast<double>(pin.lat_e6) / 1000000.0,
            static_cast<double>(pin.lon_e6) / 1000000.0);
        IcQPointF32 pt = g_rt.syms.MapTransform_projectedViewPixelsFromLatLng(map_xform, &coord);
        g_rt.syms.LocationCoordinate_dtor(&coord);

        if (!isfinite(pt.xp) || !isfinite(pt.yp)) {
            continue;
        }
        if (pt.xp < kPinCullMinXY || pt.xp > kPinCullMaxX ||
            pt.yp < kPinCullMinXY || pt.yp > kPinCullMaxY) {
            continue;
        }
        sp_in[sp_n].x = pt.xp;
        sp_in[sp_n].y = pt.yp;
        sp_in[sp_n].priority = 0u;
        orig_idx[sp_n] = i;
        ++sp_n;
    }

    if (sp_n == 0u) {
        return;
    }

    bool sp_keep[TSIP_MAX_PINS];
    memset(sp_keep, 0, sizeof(sp_keep));
    (void)sc_deoverlap_screen_pins(sp_in, sp_n, SC_IC_PIN_MIN_DIST_PX, sp_keep);

    size_t drawn = 0u;
    for (size_t k = 0u; k < sp_n && drawn < SC_IC_PIN_RENDER_CAP; ++k) {
        if (!sp_keep[k]) {
            continue;
        }
        const TsipPin &pin = g_rt.pins_rx.pkt.pins[orig_idx[k]];
        const IcQImageBuf *img = get_cached_marker_image(pin.cam_type, theme);
        if (img == NULL) {
            continue;
        }
        int w = g_rt.syms.QImage_width(img);
        int h = g_rt.syms.QImage_height(img);
        if (w <= 0) w = 40;
        if (h <= 0) h = 40;
        IcQPointF32 draw_pt;
        draw_pt.xp = sp_in[k].x - static_cast<float>(w) * 0.5f;
        draw_pt.yp = sp_in[k].y - static_cast<float>(h) * 0.5f;
        g_rt.syms.QPainter_drawImage_pointf(painter, &draw_pt, img);
        ++drawn;
    }
}

static void cleanup_runtime(void) {
    if (g_rt.collapse_timer_active) {
        g_rt.syms.QTimer_stop(&g_rt.collapse_timer);
        g_rt.syms.QObject_disconnect(&g_rt.collapse_timer, "2timeout()",
                                     &g_rt.bridge, "1onCollapseDone()");
        g_rt.syms.QTimer_dtor(&g_rt.collapse_timer);
        g_rt.collapse_timer_active = false;
    }
    if (g_rt.timer_active) {
        g_rt.syms.QTimer_stop(&g_rt.tick_timer);
        g_rt.syms.QObject_disconnect(&g_rt.tick_timer, "2timeout()", &g_rt.bridge, "1onTick()");
        g_rt.syms.QTimer_dtor(&g_rt.tick_timer);
        g_rt.timer_active = false;
    }
    if (g_rt.notifier_active) {
        g_rt.syms.QSocketNotifier_setEnabled(&g_rt.udp_notifier, 0u);
        g_rt.syms.QObject_disconnect(&g_rt.udp_notifier, "2activated(int)",
                                     &g_rt.bridge, "1onUdpReadable(int)");
        g_rt.syms.QSocketNotifier_dtor(&g_rt.udp_notifier);
        g_rt.notifier_active = false;
    }
    if (g_rt.udp_fd >= 0) {
        close(g_rt.udp_fd);
        g_rt.udp_fd = -1;
    }
    for (size_t i = 0u; i < kMarkerImageCount; ++i) {
        if (g_rt.marker_loaded[i]) {
            g_rt.syms.QImage_dtor(&g_rt.marker_images[i]);
            g_rt.marker_loaded[i] = false;
        }
    }
}

/* Passive .ctor: zero Qt calls, zero heap allocations, zero I/O */
__attribute__((constructor))
static void sc_ic_ctor(void) {
    memset(&g_rt, 0, sizeof(g_rt));
    g_rt.udp_fd = -1;
    g_rt.layout_scale = 1.0f;
    g_rt.asset_dir = kDefaultAssetDir;

    const char *dis = getenv("SPEEDCAM_IC_DISABLE");
    if (dis != NULL && strcmp(dis, "1") == 0) {
        g_rt.disabled = true;
    }
    const char *dry = getenv("SPEEDCAM_IC_DRYRUN");
    if (dry != NULL && strcmp(dry, "1") == 0) {
        g_rt.dry_run = true;
    }
    const char *app = getenv("SPEEDCAM_IC_APPROACH_ALERT");
    if (app != NULL && strcmp(app, "1") == 0) {
        g_rt.allow_approach_alert = true;
    }
    const char *scl = getenv("SPEEDCAM_IC_APPLY_SCALE");
    if (scl != NULL && strcmp(scl, "1") == 0) {
        g_rt.apply_scale = true;
    }
    const char *adir = getenv("SPEEDCAM_IC_ASSET_DIR");
    if (adir != NULL && adir[0] != '\0') {
        g_rt.asset_dir = adir;
    }
}

} /* namespace */

extern "C" void _ZN10NativeMaps12TileRenderer5setupEPNS_12TileProviderERK5QRectRKNS_12MapTransformENS_17CompositeTileTypeE(
    void *self,
    void *tile_provider,
    const void *rect,
    const void *xform,
    int composite_type) {
    typedef void (*SetupFn)(void *, void *, const void *, const void *, int);
    SetupFn next_fn = g_rt.syms.TileRenderer_setup;
    if (next_fn == NULL) {
        next_fn = reinterpret_cast<SetupFn>(
            dlsym(RTLD_NEXT, "_ZN10NativeMaps12TileRenderer5setupEPNS_12TileProviderERK5QRectRKNS_12MapTransformENS_17CompositeTileTypeE"));
    }
    if (next_fn != NULL) {
        next_fn(self, tile_provider, rect, xform, composite_type);
    }
    if (!g_rt.disabled && !g_rt.dry_run && !g_rt.failed_closed && g_rt.initialized) {
        t_active_tile_renderer = self;
        t_active_map_xform = xform;
    }
}

extern "C" void _ZN10NativeMaps12TileRenderer10drawLabelsER8QPainterRK7QRegion(
    void *self,
    void *painter,
    const void *region) {
    const void *active_renderer = t_active_tile_renderer;
    const void *active_xform = t_active_map_xform;
    t_active_tile_renderer = NULL;
    t_active_map_xform = NULL;

    typedef void (*DrawLabelsFn)(void *, void *, const void *);
    DrawLabelsFn next_fn = g_rt.syms.TileRenderer_drawLabels;
    if (next_fn == NULL) {
        next_fn = reinterpret_cast<DrawLabelsFn>(
            dlsym(RTLD_NEXT, "_ZN10NativeMaps12TileRenderer10drawLabelsER8QPainterRK7QRegion"));
    }
    if (next_fn != NULL) {
        next_fn(self, painter, region);
    }

    if (active_renderer == NULL || active_renderer != self || active_xform == NULL ||
        painter == NULL || g_rt.disabled || g_rt.dry_run || g_rt.failed_closed ||
        !g_rt.initialized) {
        return;
    }
    render_ic_map_pins(active_xform, painter);
}

extern "C" int _ZN12QApplication4execEv(void) {
    if (g_rt.disabled) {
        typedef int (*ExecFn)(void);
        ExecFn next_exec = reinterpret_cast<ExecFn>(dlsym(RTLD_NEXT, "_ZN12QApplication4execEv"));
        return (next_exec != NULL) ? next_exec() : 1;
    }

    const char *missing = NULL;
    if (ic_syms_resolve(&g_rt.syms, &missing) != 0) {
        g_rt.failed_closed = true;
        typedef int (*ExecFn)(void);
        ExecFn next_exec = reinterpret_cast<ExecFn>(dlsym(RTLD_NEXT, "_ZN12QApplication4execEv"));
        return (next_exec != NULL) ? next_exec() : 1;
    }

    ic_rx_init(&g_rt.rx);
    ic_pins_rx_init(&g_rt.pins_rx);
    ic_shadow_init(&g_rt.shadow);
    setup_qt_bridge();
    g_rt.syms.QTimer_singleShot(0, &g_rt.bridge, "1onInit()");

    int rc = g_rt.syms.QApplication_exec();
    cleanup_runtime();
    return rc;
}
