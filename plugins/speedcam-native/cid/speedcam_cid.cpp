#include "cid_udp.h"
#include "embedded_assets.h"
#include "nav_audio_chime.h"
#include "qtcar_abi.h"
#include "qtcar_syms.h"
#include "render_shadow.h"

#include "../core/layout.h"
#include "../core/route_corridor.h"
#include "../core/speedcam_engine.h"
#include "../core/tcdb_reader.h"
#include "../core/tsic.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Default DB and asset paths live strictly on exec/read-only tmpfs (never /var). */
static const char k_default_db_path[] = "/run/tesla-custom/plugins/speedcam-native/uk.tcdb";
static const char k_default_asset_dir[] = "/run/tesla-custom/plugins/speedcam-native/assets";
static const char k_speed_assist_s16[] = "/usr/tesla/UI/assets/sounds/44100/speed_assist_warning.s16";
static const char k_nav_chime_wav[] = "/usr/tesla/UI/assets/sounds/nav/chime.wav";

static const int32_t k_banner_icon_x = 30;
static const int32_t k_banner_icon_y = 18;
static const int32_t k_banner_icon_sz = 24;
static const int32_t k_banner_label_x = 64;
static const int32_t k_banner_label_y = 0;
static const int32_t k_banner_label_w = 336;
static const int32_t k_banner_label_h = 60;

static const uint32_t k_banner_bg_night_argb   = 0xFF1F1F20u;
static const uint32_t k_banner_bg_day_argb     = 0xFFE0E0E3u;
static const uint32_t k_banner_text_night_argb = 0xE6FFFFFFu;
static const uint32_t k_banner_text_day_argb   = 0xB3000000u;
static const uint32_t k_banner_text_dark_argb  = 0xFFFFFFFFu;

static const int32_t k_cap_limit_y = 4;
static const int32_t k_cap_limit_h = 62;
static const int32_t k_cap_avg_title_y = 70;
static const int32_t k_cap_avg_title_h = 20;
static const int32_t k_cap_avg_val_y = 90;
static const int32_t k_cap_avg_val_h = 34;
static const int32_t k_cap_rem_title_y = 132;
static const int32_t k_cap_rem_title_h = 40;
static const int32_t k_cap_rem_val_y = 174;
static const int32_t k_cap_rem_val_h = 34;

/* ---------- Zero-MOC Qt4 QObject slot trampoline ---------- */

typedef struct {
    void **vptr;
    void *d_ptr;
    void (*callback)(void *ud);
    void *ud;
} ScQSlotObject;

static const char k_slot_meta_stringdata[] = "ScQSlotObject\0\0onTriggered()\0";
static const uint32_t k_slot_meta_data[] = {
    6u,   /* revision */
    0u,   /* classname */
    0u, 0u,
    1u, 14u, /* 1 method at offset 14 */
    0u, 0u,
    0u, 0u,
    0u, 0u,
    0u,
    0u,
    /* method 0: onTriggered() */
    15u, 14u, 14u, 14u, 0x0au /* AccessPublic | MethodSlot */
};

static ScQt4MetaObject g_slot_metaobject = {
    nullptr,
    k_slot_meta_stringdata,
    k_slot_meta_data,
    nullptr
};

static void *g_slot_vtable[14];
static void **g_orig_qobject_vptr = nullptr;
static bool g_slot_vtable_ready = false;

static const void *sc_slot_metaObject(void *self)
{
    (void)self;
    return &g_slot_metaobject;
}

static void *sc_slot_metacast(void *self, const char *cname)
{
    typedef void *(*MetacastFn)(void *, const char *);
    if (cname != nullptr && strcmp(cname, "ScQSlotObject") == 0) {
        return self;
    }
    if (g_orig_qobject_vptr != nullptr) {
        MetacastFn orig = (MetacastFn)g_orig_qobject_vptr[1];
        return orig(self, cname);
    }
    return nullptr;
}

static int sc_slot_metacall(void *self_raw, int call, int id, void **args)
{
    typedef int (*MetacallFn)(void *, int, int, void **);
    ScQSlotObject *self = (ScQSlotObject *)self_raw;
    int base_id = id;
    if (g_orig_qobject_vptr != nullptr) {
        MetacallFn orig = (MetacallFn)g_orig_qobject_vptr[2];
        base_id = orig(self_raw, call, id, args);
        if (base_id < 0) {
            return base_id;
        }
    }
    if (call == 0 /* InvokeMetaMethod */ && base_id == 0) {
        if (self->callback != nullptr) {
            self->callback(self->ud);
        }
        return -1;
    }
    return base_id - 1;
}

static bool sc_init_slot_object(
    ScQSlotObject *obj,
    void (*qobject_ctor)(void *, void *),
    void (*cb)(void *),
    void *ud)
{
    if (obj == nullptr || qobject_ctor == nullptr || cb == nullptr) {
        return false;
    }
    memset(obj, 0, sizeof(*obj));
    obj->callback = cb;
    obj->ud = ud;
    qobject_ctor(obj, nullptr);

    if (!g_slot_vtable_ready) {
        void **orig = obj->vptr;
        size_t i;
        if (orig == nullptr) {
            return false;
        }
        if (g_slot_metaobject.superdata == nullptr) {
            g_slot_metaobject.superdata =
                (const ScQt4MetaObject *)dlsym(RTLD_DEFAULT, "_ZN7QObject16staticMetaObjectE");
        }
        g_orig_qobject_vptr = orig;
        /* Copy [offset-to-top, RTTI, 12 virtual function pointers] */
        for (i = 0; i < 14u; ++i) {
            g_slot_vtable[i] = orig[(int)i - 2];
        }
        g_slot_vtable[2 + 0] = (void *)&sc_slot_metaObject;
        g_slot_vtable[2 + 1] = (void *)&sc_slot_metacast;
        g_slot_vtable[2 + 2] = (void *)&sc_slot_metacall;
        g_slot_vtable_ready = true;
    }
    obj->vptr = &g_slot_vtable[2];
    return true;
}

/* ---------- Runtime Plugin State ---------- */

#define SC_CID_MAX_ROUTE_SEGS 8u

typedef struct {
    uint32_t cam_idx;
    double lat;
    double lon;
    uint8_t cam_type;
} ScPinDrawEntry;

typedef struct {
    ScPinDrawEntry pins[SC_MAX_VISIBLE_PINS];
    size_t count;
    size_t render_cap;
    ScAssetTheme theme;
    bool route_active;
} ScPinDrawSnapshot;

typedef struct {
    alignas(8) uint8_t opaque[16]; /* >= verified sizeof(QColor) == 16 */
} ScQtColorBuf;

static const size_t kDvCacheCap = 32u;

typedef struct {
    char name[64];
    void *dv;
} ScDvCacheEntry;

typedef struct {
    alignas(8) uint8_t storage[64];
    bool loaded;
    bool valid;
    int width;
    int height;
} ScCachedMarkerQImage;

typedef struct {
    bool disabled;
    bool in_qtcar;
    bool init_scheduled;
    bool init_done;
    bool ui_built;
    bool pins_built;
    bool fatal_logged;
    uint64_t pixmap_fails;
    uint64_t draw_frames_total;
    uint32_t last_drawn_pins;

    ScConfig cfg;
    const char *env_db_path;
    const char *env_asset_dir;
    const char *env_status_file;
    bool assets_ready;
    char active_asset_dir[384];
    bool test_ipc_enabled;
    uint16_t test_ipc_port;
    bool ic_udp_enabled;
    const char *ic_host;
    uint16_t ic_port;

    ScQtSyms syms;
    void *center_display;
    void *nav_window;
    void *native_map_view;
    void *nav_turn_list;
    void *nav_turn_list_items;
    void *nav_turn_list_bottom;
    void *overlays_dv;

    /* Live MapTransform captured from NativeMapView::updateMapTransform */
    bool has_map_transform;
    ScQtMapTransformBuf map_transform;

    /* Synchronous MapMarkerManager::draw(QPainter&) pin snapshot & QImage cache (speedcam-v2 proven path) */
    volatile sig_atomic_t pin_snap_busy;
    ScPinDrawSnapshot pin_snap;
    ScCachedMarkerQImage marker_qimages[3][5];
    bool route_line_active;
    uint64_t last_pin_repaint_ms;

    /* Lazy-cached DataValue* handles to avoid 5 Hz QString + QHash lookups */
    ScDvCacheEntry dv_cache[kDvCacheCap];
    size_t dv_cache_count;

    /* Previous live GPS sample for speed fallback when CAN VAPI_vehicleSpeed is absent */
    bool has_prev_live_gps;
    double prev_live_lat;
    double prev_live_lon;
    uint64_t prev_live_ms;

    /* Pre-allocated overlay views (no dynamic per-tick allocations) */
    void *banner_container;
    void *banner_icon;
    void *banner_label;
    uint8_t banner_flush_ticks;
    bool banner_docked;
    bool banner_applied_docked;
    ScAssetTheme banner_applied_theme;

    void *capsule_container;
    void *capsule_bg;
    void *capsule_limit_label;
    void *capsule_avg_title;
    void *capsule_avg_label;
    void *capsule_rem_title;
    void *capsule_rem_label;
    uint8_t capsule_flush_ticks;

    /* Audio chime registration & ducked ALSA / qtcar-nav-audio transport */
    bool chime_added;
    bool chime_duck_enabled;
    bool nav_audio_port_explicit;
    bool last_nav_audio_muted;
    uint16_t nav_audio_port;
    char chime_alsa_device[64];
    uint8_t *chime_pcm;
    size_t chime_pcm_len;
    uint32_t chime_pcm_rate;
    bool chime_in_flight;
    volatile sig_atomic_t chime_fallback_pending;

    /* Qt timers & slots */
    ScQSlotObject init_slot;
    ScQSlotObject tick_slot;
    ScQSlotObject dismiss_slot;
    ScQtTimerBuf tick_timer;
    bool tick_timer_started;

    /* Engine & DB */
    TcdbDb *db;
    ScEngine engine;
    ScGpsMuxState gps_mux;
    ScEngineOutput last_out;
    bool has_last_out;

    /* Shadow-state delta gating + UDP mirror / test IPC */
    ScCidRenderShadow shadow;
    ScCidIcUdpSender ic_udp;
    ScCidTestIpc test_ipc;
} ScCidRuntime;

static ScCidRuntime g_rt;
static ScRouteSegBuffer g_route_buf;
static pthread_mutex_t g_route_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_chime_mtx = PTHREAD_MUTEX_INITIALIZER;
static ScRoutePolyline g_tick_route;
static uint32_t g_tick_route_gen = 0u;

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000l);
}

static uint16_t parse_port_env(const char *val, uint16_t fallback)
{
    unsigned long parsed;
    if (val == nullptr || val[0] == '\0') {
        return fallback;
    }
    parsed = strtoul(val, nullptr, 10);
    if (parsed == 0ul || parsed > 65535ul) {
        return fallback;
    }
    return (uint16_t)parsed;
}

static void qstr_to_cstr(const ScQtStringBuf *qstr, char *out, size_t out_sz)
{
    ScQtByteArrayBuf qba;
    char *ptr;
    size_t len;

    if (out == nullptr || out_sz == 0u) {
        return;
    }
    out[0] = '\0';
    if (qstr == nullptr || !g_rt.syms.syms_ok) {
        return;
    }
    memset(&qba, 0, sizeof(qba));
    g_rt.syms.QString_toUtf8(&qba, qstr);
    ptr = g_rt.syms.QByteArray_data(&qba);
    if (ptr != nullptr) {
        len = strlen(ptr);
        if (len >= out_sz) {
            len = out_sz - 1u;
        }
        memcpy(out, ptr, len);
        out[len] = '\0';
    }
    g_rt.syms.QByteArray_dtor(&qba);
}

static const char *qobject_class_name(void *qobj)
{
    ScQtObjectBase *base;
    const ScQt4MetaObject *meta;
    typedef const ScQt4MetaObject *(*MetaObjectFn)(void *);

    if (qobj == nullptr) {
        return nullptr;
    }
    base = (ScQtObjectBase *)qobj;
    if (base->vptr == nullptr || base->vptr[0] == nullptr) {
        return nullptr;
    }
    meta = ((MetaObjectFn)base->vptr[0])(qobj);
    if (meta == nullptr) {
        return nullptr;
    }
    return meta->stringdata;
}

static bool qobject_inherits(void *qobj, const char *target_cls)
{
    ScQtObjectBase *base;
    const ScQt4MetaObject *meta;
    typedef const ScQt4MetaObject *(*MetaObjectFn)(void *);
    int depth = 0;

    if (qobj == nullptr || target_cls == nullptr) {
        return false;
    }
    base = (ScQtObjectBase *)qobj;
    if (base->vptr == nullptr || base->vptr[0] == nullptr) {
        return false;
    }
    meta = ((MetaObjectFn)base->vptr[0])(qobj);
    while (meta != nullptr && depth < 16) {
        if (meta->stringdata != nullptr && strcmp(meta->stringdata, target_cls) == 0) {
            return true;
        }
        meta = meta->superdata;
        depth++;
    }
    return false;
}

static void *find_child_by_classname_rec(void *root, const char *target_cls, int depth)
{
    ScQtObjectBase *base;
    ScQtListData *list_d;
    int32_t i;

    if (root == nullptr || target_cls == nullptr || depth > 16) {
        return nullptr;
    }
    {
        const char *cls = qobject_class_name(root);
        if (cls != nullptr && strcmp(cls, target_cls) == 0) {
            return root;
        }
    }
    base = (ScQtObjectBase *)root;
    if (base->d_ptr == nullptr) {
        return nullptr;
    }
    list_d = base->d_ptr->children_d;
    if (list_d == nullptr) {
        return nullptr;
    }
    for (i = list_d->begin; i < list_d->end; ++i) {
        void *child = list_d->array[i];
        void *hit = find_child_by_classname_rec(child, target_cls, depth + 1);
        if (hit != nullptr) {
            return hit;
        }
    }
    return nullptr;
}

static void *find_child_by_viewname_rec(void *root, const char *target_name, int depth)
{
    ScQtObjectBase *base;
    ScQtListData *list_d;
    int32_t i;

    if (root == nullptr || target_name == nullptr || depth > 16) {
        return nullptr;
    }
    if (qobject_inherits(root, "DisplayView")) {
        ScQtStringBuf qvname;
        char vname[64];
        memset(&qvname, 0, sizeof(qvname));
        g_rt.syms.DisplayView_viewName(&qvname, root);
        qstr_to_cstr(&qvname, vname, sizeof(vname));
        g_rt.syms.QString_dtor(&qvname);
        if (strcmp(vname, target_name) == 0) {
            return root;
        }
    }
    base = (ScQtObjectBase *)root;
    if (base->d_ptr == nullptr) {
        return nullptr;
    }
    list_d = base->d_ptr->children_d;
    if (list_d == nullptr) {
        return nullptr;
    }
    for (i = list_d->begin; i < list_d->end; ++i) {
        void *hit = find_child_by_viewname_rec(list_d->array[i], target_name, depth + 1);
        if (hit != nullptr) {
            return hit;
        }
    }
    return nullptr;
}

static void *find_datavalue(const char *name)
{
    void *mgr;
    ScQtStringBuf qname;
    void *dv;
    size_t i;

    if (!g_rt.syms.syms_ok || name == nullptr) {
        return nullptr;
    }
    for (i = 0u; i < g_rt.dv_cache_count; ++i) {
        if (strcmp(g_rt.dv_cache[i].name, name) == 0) {
            return g_rt.dv_cache[i].dv;
        }
    }
    mgr = g_rt.syms.DataValueManager_instance();
    if (mgr == nullptr) {
        return nullptr;
    }
    g_rt.syms.QString_ctor_cstr(&qname, name);
    dv = g_rt.syms.DataValueManager_findValue(mgr, &qname);
    g_rt.syms.QString_dtor(&qname);
    if (dv != nullptr && g_rt.dv_cache_count < kDvCacheCap && strlen(name) < sizeof(g_rt.dv_cache[0].name)) {
        size_t idx = g_rt.dv_cache_count++;
        memcpy(g_rt.dv_cache[idx].name, name, strlen(name) + 1u);
        g_rt.dv_cache[idx].dv = dv;
    }
    return dv;
}

static bool dv_read_string(const char *name, char *out, size_t out_sz)
{
    void *dv = find_datavalue(name);
    ScQtStringBuf qval;
    if (dv == nullptr) {
        return false;
    }
    if (!g_rt.syms.DataValue_isValid(dv)) {
        return false;
    }
    memset(&qval, 0, sizeof(qval));
    g_rt.syms.DataValue_toString(&qval, dv);
    qstr_to_cstr(&qval, out, out_sz);
    g_rt.syms.QString_dtor(&qval);
    return (out[0] != '\0');
}

static bool dv_read_bool(const char *name, bool fallback)
{
    char buf[32];
    if (!dv_read_string(name, buf, sizeof(buf))) {
        return fallback;
    }
    if (strcmp(buf, "true") == 0 || strcmp(buf, "TRUE") == 0 || strcmp(buf, "1") == 0) {
        return true;
    }
    if (strcmp(buf, "false") == 0 || strcmp(buf, "FALSE") == 0 || strcmp(buf, "0") == 0) {
        return false;
    }
    return fallback;
}

static bool dv_read_int(const char *name, int *out_val)
{
    char buf[32];
    char *endp = nullptr;
    long parsed;

    if (out_val == nullptr || !dv_read_string(name, buf, sizeof(buf))) {
        return false;
    }
    parsed = strtol(buf, &endp, 10);
    if (endp == buf) {
        return false;
    }
    while (*endp == ' ' || *endp == '\t') {
        endp++;
    }
    if (*endp != '\0' || parsed < INT_MIN || parsed > INT_MAX) {
        return false;
    }
    *out_val = (int)parsed;
    return true;
}

static bool dv_read_double_full(const char *name, double *out_val)
{
    void *dv = find_datavalue(name);
    ScQtVariantBuf qvar;
    bool ok = false;
    double v;

    if (dv == nullptr || out_val == nullptr) {
        return false;
    }
    if (!g_rt.syms.DataValue_isValid(dv)) {
        return false;
    }
    memset(&qvar, 0, sizeof(qvar));
    g_rt.syms.RealDataValue_variant(&qvar, dv);
    v = g_rt.syms.QVariant_toDouble(&qvar, &ok);
    g_rt.syms.QVariant_dtor(&qvar);
    if (!ok || !isfinite(v)) {
        return false;
    }
    *out_val = v;
    return true;
}

static uint8_t decode_tracking_mode(void)
{
    char buf[32];
    if (!dv_read_string("NAVGUI_mapTrackingMode", buf, sizeof(buf))) {
        return 0u;
    }
    return sc_cid_parse_tracking_mode(buf, 0u);
}

static uint8_t decode_zoom_level(void)
{
    char buf[32];
    if (!dv_read_string("NAVGUI_mapZoom", buf, sizeof(buf))) {
        return 15u;
    }
    return sc_cid_parse_zoom_level(buf, 15u);
}

static uint8_t decode_shift_state(void)
{
    char buf[32];
    if (!dv_read_string("VAPI_shiftState", buf, sizeof(buf))) {
        return SC_SHIFT_INVALID;
    }
    if (strcmp(buf, "P") == 0 || strcmp(buf, "1") == 0) {
        return SC_SHIFT_PARK;
    }
    if (strcmp(buf, "R") == 0 || strcmp(buf, "2") == 0) {
        return SC_SHIFT_REVERSE;
    }
    if (strcmp(buf, "N") == 0 || strcmp(buf, "3") == 0) {
        return SC_SHIFT_NEUTRAL;
    }
    if (strcmp(buf, "D") == 0 || strcmp(buf, "4") == 0) {
        return SC_SHIFT_DRIVE;
    }
    if (strcmp(buf, "SNA") == 0 || strcmp(buf, "5") == 0) {
        return SC_SHIFT_SNA;
    }
    return SC_SHIFT_INVALID;
}

static uint8_t decode_route_status(void)
{
    char buf[32];
    if (!dv_read_string("NAV_activeRouteStatus", buf, sizeof(buf))) {
        return 0u;
    }
    if (strcmp(buf, "Active") == 0 || strcmp(buf, "2") == 0) {
        return 2u;
    }
    if (strcmp(buf, "Calculating") == 0 || strcmp(buf, "1") == 0) {
        return 1u;
    }
    return 0u;
}

static uint8_t decode_reroute_status(void)
{
    char buf[32];
    if (!dv_read_string("NAV_reroutingStatus", buf, sizeof(buf))) {
        return 0u;
    }
    if (strcmp(buf, "Inactive") == 0 || strcmp(buf, "0") == 0) {
        return 0u;
    }
    return 1u;
}

static bool decode_metric_dist(void)
{
    char buf[32];
    if (!dv_read_string("GUI_distanceUnits", buf, sizeof(buf))) {
        return false;
    }
    if (strcmp(buf, "km") == 0 || strcmp(buf, "KM") == 0 ||
        strcmp(buf, "Kilometers") == 0 || strcmp(buf, "1") == 0) {
        return true;
    }
    return false;
}

static void set_imageview_embedded_png(void *img_view, ScAssetKind kind, ScAssetTheme theme, ScAssetIcon icon)
{
    char asset_path[512];
    ScQtStringBuf qpath;

    if (img_view == nullptr || !g_rt.syms.syms_ok) {
        return;
    }
    if (!g_rt.assets_ready ||
        sc_cid_get_asset_path(
            g_rt.active_asset_dir, kind, theme, icon, asset_path, sizeof(asset_path)) != 0 ||
        access(asset_path, R_OK) != 0) {
        g_rt.pixmap_fails++;
        if (g_rt.pixmap_fails == 1u) {
            fprintf(
                stderr,
                "[speedcam_cid] WARN: missing materialized PNG asset (kind=%d theme=%d icon=%d)\n",
                (int)kind,
                (int)theme,
                (int)icon);
        }
        return;
    }
    g_rt.syms.QString_fromUtf8(&qpath, asset_path, -1);
    g_rt.syms.ImageView_setImage_qstr(img_view, &qpath, SC_IMAGE_RESIZE_SCALED);
    g_rt.syms.QString_dtor(&qpath);
}

static void set_label_cstr(void *label_view, const char *text)
{
    ScQtStringBuf qtxt;
    if (label_view == nullptr || !g_rt.syms.syms_ok) {
        return;
    }
    g_rt.syms.QString_fromUtf8(&qtxt, text != nullptr ? text : "", -1);
    g_rt.syms.LabelView_setText(label_view, &qtxt);
    g_rt.syms.QString_dtor(&qtxt);
}

static void set_label_color_cstr(void *label_view, const char *color_spec)
{
    ScQtSkinColorBuf col;
    if (label_view == nullptr || !g_rt.syms.syms_ok) {
        return;
    }
    g_rt.syms.SkinColor_ctor_cstr(&col, color_spec);
    g_rt.syms.LabelView_setColor(label_view, &col, false);
    g_rt.syms.SkinColor_dtor(&col);
}

static void init_skin_color_argb(ScQtSkinColorBuf *out_col, uint32_t argb)
{
    ScQtColorBuf qc;
    memset(&qc, 0, sizeof(qc));
    memset(out_col, 0, sizeof(*out_col));
    g_rt.syms.QColor_ctor_rgb(&qc, argb);
    g_rt.syms.QColor_setRgba(&qc, argb);
    g_rt.syms.SkinColor_ctor_qcolor(out_col, &qc);
}

static void set_view_bg_argb(void *view, uint32_t argb, float corner_radius)
{
    ScQtSkinColorBuf col;
    if (view == nullptr || !g_rt.syms.syms_ok) {
        return;
    }
    init_skin_color_argb(&col, argb);
    g_rt.syms.DisplayView_setBackgroundColor(view, &col, corner_radius);
    g_rt.syms.SkinColor_dtor(&col);
}

static void set_label_color_argb(void *label_view, uint32_t argb)
{
    ScQtSkinColorBuf col;
    if (label_view == nullptr || !g_rt.syms.syms_ok) {
        return;
    }
    init_skin_color_argb(&col, argb);
    g_rt.syms.LabelView_setColor(label_view, &col, false);
    g_rt.syms.SkinColor_dtor(&col);
}

static void set_view_bg_cstr(void *view, const char *color_spec, float corner_radius)
{
    ScQtSkinColorBuf col;
    if (view == nullptr || !g_rt.syms.syms_ok) {
        return;
    }
    g_rt.syms.SkinColor_ctor_cstr(&col, color_spec);
    g_rt.syms.DisplayView_setBackgroundColor(view, &col, corner_radius);
    g_rt.syms.SkinColor_dtor(&col);
}

static void *create_container_with_style(void *parent_dv, const char *style_spec)
{
    ScQtStringBuf qspec;
    ScQtStyleBuf style;
    void *dv;

    g_rt.syms.QString_ctor_cstr(&qspec, style_spec);
    g_rt.syms.Style_ctor_qstr(&style, &qspec);
    dv = g_rt.syms.ViewFactory_createContainer(parent_dv, &style);
    g_rt.syms.Style_dtor(&style);
    g_rt.syms.QString_dtor(&qspec);
    return dv;
}

static void setup_container_with_style(void *dv, const char *style_spec)
{
    ScQtStringBuf qspec;
    ScQtStyleBuf style;

    g_rt.syms.QString_ctor_cstr(&qspec, style_spec);
    g_rt.syms.Style_ctor_qstr(&style, &qspec);
    g_rt.syms.ViewFactory_setupContainer(dv, &style);
    g_rt.syms.Style_dtor(&style);
    g_rt.syms.QString_dtor(&qspec);
}

static void *create_image_with_style(void *parent_dv, const char *style_spec)
{
    ScQtStringBuf qspec;
    ScQtStyleBuf style;
    void *img;

    g_rt.syms.QString_ctor_cstr(&qspec, style_spec);
    g_rt.syms.Style_ctor_qstr(&style, &qspec);
    img = g_rt.syms.ViewFactory_createImage(parent_dv, nullptr, &style);
    g_rt.syms.Style_dtor(&style);
    g_rt.syms.QString_dtor(&qspec);
    return img;
}

static void *create_label_with_style(void *parent_dv, const char *text, const char *style_spec)
{
    ScQtStringBuf qtxt;
    ScQtStringBuf qspec;
    ScQtStyleBuf style;
    void *lbl;

    g_rt.syms.QString_fromUtf8(&qtxt, text != nullptr ? text : "", -1);
    g_rt.syms.QString_ctor_cstr(&qspec, style_spec);
    g_rt.syms.Style_ctor_qstr(&style, &qspec);
    lbl = g_rt.syms.ViewFactory_createLabel(parent_dv, &qtxt, &style);
    g_rt.syms.Style_dtor(&style);
    g_rt.syms.QString_dtor(&qspec);
    g_rt.syms.QString_dtor(&qtxt);
    return lbl;
}

/* ---------- ScCidUiOps implementation calling QtCar UIFramework ---------- */

/* Map pins are drawn synchronously inside MapMarkerManager::draw(QPainter&) for 24 fps
 * pan/zoom lockstep and Frame-1 visibility (matching proven speedcam-v1/v2 architecture);
 * shadow pin ops are intentionally NULL so I5 settled-idle setter counts remain 0. */

static void ui_set_banner_visible(void *ctx, bool visible)
{
    (void)ctx;
    if (g_rt.banner_container != nullptr) {
        if (visible) {
            g_rt.syms.DisplayView_raise(g_rt.banner_container, nullptr);
            g_rt.syms.DisplayView_show(g_rt.banner_container, true);
            g_rt.syms.DisplayView_setUseLayer(g_rt.banner_container, true, true);
            g_rt.syms.DisplayView_enable(g_rt.banner_container, true, true);
            g_rt.syms.DisplayView_update(g_rt.banner_container);
            g_rt.banner_flush_ticks = 2u;
        } else {
            g_rt.syms.DisplayView_show(g_rt.banner_container, false);
            g_rt.banner_flush_ticks = 0u;
        }
        if (g_rt.overlays_dv != nullptr) {
            g_rt.syms.DisplayView_update(g_rt.overlays_dv);
        }
    }
}

static void apply_banner_theme_colors(ScAssetTheme theme)
{
    uint32_t bg_argb = k_banner_bg_night_argb;
    uint32_t text_argb = k_banner_text_night_argb;
    float radius = g_rt.banner_docked ? 0.0f : 6.0f;

    if (theme == SC_ASSET_THEME_DAY) {
        bg_argb = k_banner_bg_day_argb;
        text_argb = k_banner_text_day_argb;
    } else if (theme == SC_ASSET_THEME_DARK_DAY) {
        bg_argb = k_banner_bg_night_argb;
        text_argb = k_banner_text_dark_argb;
    }

    if (g_rt.banner_container != nullptr) {
        set_view_bg_argb(g_rt.banner_container, bg_argb, radius);
    }
    if (g_rt.banner_label != nullptr) {
        set_label_color_argb(g_rt.banner_label, text_argb);
    }
}

static void ui_set_banner_geom(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h)
{
    (void)ctx;
    if (g_rt.banner_container != nullptr) {
        g_rt.syms.DisplayView_resizeTo(g_rt.banner_container, (int)w, (int)h, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
        g_rt.syms.DisplayView_moveTo(g_rt.banner_container, (int)x, (int)y, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
        if (g_rt.shadow.banner.theme_set && g_rt.banner_docked != g_rt.banner_applied_docked) {
            apply_banner_theme_colors(g_rt.banner_applied_theme);
            g_rt.banner_applied_docked = g_rt.banner_docked;
        }
        if (g_rt.shadow.banner.visible) {
            g_rt.syms.DisplayView_update(g_rt.banner_container);
            if (g_rt.overlays_dv != nullptr) {
                g_rt.syms.DisplayView_update(g_rt.overlays_dv);
            }
        }
    }
}

static void ui_set_banner_theme(void *ctx, ScAssetTheme theme)
{
    (void)ctx;
    g_rt.banner_applied_theme = theme;
    g_rt.banner_applied_docked = g_rt.banner_docked;
    apply_banner_theme_colors(theme);
    if (g_rt.shadow.banner.visible && g_rt.banner_container != nullptr) {
        g_rt.syms.DisplayView_update(g_rt.banner_container);
    }
}

static void ui_set_banner_icon(void *ctx, ScAssetTheme theme, ScAssetIcon icon)
{
    (void)ctx;
    if (g_rt.banner_icon != nullptr) {
        set_imageview_embedded_png(g_rt.banner_icon, SC_ASSET_KIND_TURN_LIST, theme, icon);
    }
    if (g_rt.shadow.banner.visible && g_rt.banner_container != nullptr) {
        g_rt.syms.DisplayView_update(g_rt.banner_container);
    }
}

static void ui_set_banner_text(void *ctx, const char *text)
{
    (void)ctx;
    if (g_rt.banner_label != nullptr) {
        set_label_cstr(g_rt.banner_label, text);
    }
    if (g_rt.shadow.banner.visible && g_rt.banner_container != nullptr) {
        g_rt.syms.DisplayView_update(g_rt.banner_container);
    }
}

static void ui_set_capsule_visible(void *ctx, bool visible)
{
    (void)ctx;
    if (g_rt.capsule_container != nullptr) {
        if (visible) {
            g_rt.syms.DisplayView_raise(g_rt.capsule_container, nullptr);
            g_rt.syms.DisplayView_show(g_rt.capsule_container, true);
            g_rt.syms.DisplayView_setUseLayer(g_rt.capsule_container, true, true);
            g_rt.syms.DisplayView_enable(g_rt.capsule_container, true, true);
            g_rt.syms.DisplayView_update(g_rt.capsule_container);
            g_rt.capsule_flush_ticks = 2u;
        } else {
            g_rt.syms.DisplayView_show(g_rt.capsule_container, false);
            g_rt.capsule_flush_ticks = 0u;
        }
        if (g_rt.overlays_dv != nullptr) {
            g_rt.syms.DisplayView_update(g_rt.overlays_dv);
        }
    }
}

static void ui_set_capsule_geom(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h)
{
    (void)ctx;
    if (g_rt.capsule_container != nullptr) {
        g_rt.syms.DisplayView_resizeTo(g_rt.capsule_container, (int)w, (int)h, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
        g_rt.syms.DisplayView_moveTo(g_rt.capsule_container, (int)x, (int)y, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
        if (g_rt.shadow.capsule.visible) {
            g_rt.syms.DisplayView_update(g_rt.capsule_container);
            if (g_rt.overlays_dv != nullptr) {
                g_rt.syms.DisplayView_update(g_rt.overlays_dv);
            }
        }
    }
}

static void ui_set_capsule_bg(void *ctx, ScAssetTheme theme)
{
    (void)ctx;
    if (g_rt.capsule_container != nullptr) {
        set_view_bg_cstr(g_rt.capsule_container, "nav_v2/turn_list_notification_white_bg", 12.0f);
    }
    if (g_rt.capsule_bg != nullptr) {
        set_imageview_embedded_png(g_rt.capsule_bg, SC_ASSET_KIND_CAPSULE, theme, SC_ASSET_ICON_SPEED_CAMERA);
    }
    if (g_rt.shadow.capsule.visible && g_rt.capsule_container != nullptr) {
        g_rt.syms.DisplayView_update(g_rt.capsule_container);
    }
}

static void ui_set_capsule_limit(void *ctx, const char *limit_text)
{
    (void)ctx;
    if (g_rt.capsule_limit_label != nullptr) {
        set_label_cstr(g_rt.capsule_limit_label, limit_text);
    }
    if (g_rt.shadow.capsule.visible && g_rt.capsule_container != nullptr) {
        g_rt.syms.DisplayView_update(g_rt.capsule_container);
    }
}

static void ui_set_capsule_avg(void *ctx, const char *avg_text, bool overspeed)
{
    (void)ctx;
    if (g_rt.capsule_avg_label != nullptr) {
        /* "red" resolves to #FF3A3A in 2025.20.6 & 2025.38.7 skin-common.conf */
        set_label_color_cstr(g_rt.capsule_avg_label, overspeed ? "red" : "Text/primary");
        set_label_cstr(g_rt.capsule_avg_label, avg_text);
    }
    if (g_rt.shadow.capsule.visible && g_rt.capsule_container != nullptr) {
        g_rt.syms.DisplayView_update(g_rt.capsule_container);
    }
}

static void ui_set_capsule_rem(void *ctx, const char *rem_val, const char *rem_title)
{
    (void)ctx;
    if (g_rt.capsule_rem_title != nullptr) {
        set_label_cstr(g_rt.capsule_rem_title, rem_title);
    }
    if (g_rt.capsule_rem_label != nullptr) {
        set_label_cstr(g_rt.capsule_rem_label, rem_val);
    }
    if (g_rt.shadow.capsule.visible && g_rt.capsule_container != nullptr) {
        g_rt.syms.DisplayView_update(g_rt.capsule_container);
    }
}

static const ScCidUiOps k_qtcar_ui_ops = {
    nullptr,
    nullptr,
    nullptr,
    ui_set_banner_visible,
    ui_set_banner_geom,
    ui_set_banner_theme,
    ui_set_banner_icon,
    ui_set_banner_text,
    ui_set_capsule_visible,
    ui_set_capsule_geom,
    ui_set_capsule_bg,
    ui_set_capsule_limit,
    ui_set_capsule_avg,
    ui_set_capsule_rem
};

/* ---------- View Hierarchy Construction ---------- */

static void on_banner_dismiss_clicked(void *ud)
{
    (void)ud;
    if (!g_rt.init_done || !g_rt.has_last_out) {
        return;
    }
    sc_engine_dismiss_banner(&g_rt.engine, &g_rt.last_out);
}

static void *find_overlays_view(void)
{
    ScQtObjectBase *base;
    ScQtListData *list_d;
    int32_t i;

    if (g_rt.center_display == nullptr || !g_rt.syms.syms_ok) {
        return nullptr;
    }
    base = (ScQtObjectBase *)g_rt.center_display;
    if (base->d_ptr == nullptr || base->d_ptr->children_d == nullptr) {
        return nullptr;
    }
    list_d = base->d_ptr->children_d;
    for (i = list_d->begin; i < list_d->end; ++i) {
        void *child = list_d->array[i];
        const char *cls;
        if (child == nullptr) {
            continue;
        }
        cls = qobject_class_name(child);
        if (cls != nullptr && strcmp(cls, "DisplayDeviceOverlays") == 0) {
            return child;
        }
        /* DisplayDeviceOverlays lacks Q_OBJECT in 2025.20.6/2025.38.7 (className() == "DisplayView")
         * but sets DisplayView::viewName() to "overlays" (never DisplayDeviceHiddenViews). */
        if (qobject_inherits(child, "DisplayView")) {
            ScQtStringBuf qvname;
            char vname[64];
            memset(&qvname, 0, sizeof(qvname));
            g_rt.syms.DisplayView_viewName(&qvname, child);
            qstr_to_cstr(&qvname, vname, sizeof(vname));
            g_rt.syms.QString_dtor(&qvname);
            if (strcmp(vname, "overlays") == 0) {
                return child;
            }
        }
    }
    return nullptr;
}

static void refresh_ui_refs(void)
{
    if (g_rt.nav_window == nullptr) {
        ScQtStringBuf qname;
        g_rt.syms.QString_ctor_cstr(&qname, "NavigationWindow");
        g_rt.nav_window = g_rt.syms.QObjectInspector_getObjectFromName(&qname);
        g_rt.syms.QString_dtor(&qname);
    }
    if (g_rt.nav_window != nullptr) {
        if (g_rt.native_map_view == nullptr) {
            g_rt.native_map_view =
                find_child_by_classname_rec(g_rt.nav_window, "NativeMaps::NativeMapView", 0);
        }
        if (g_rt.nav_turn_list == nullptr) {
            g_rt.nav_turn_list =
                find_child_by_classname_rec(g_rt.nav_window, "NavTurnList::AnchoredView", 0);
        }
        if (g_rt.nav_turn_list_items == nullptr) {
            g_rt.nav_turn_list_items =
                find_child_by_classname_rec(g_rt.nav_window, "NavTurnList::ItemList", 0);
        }
        if (g_rt.nav_turn_list_bottom == nullptr) {
            void *search_root = (g_rt.nav_turn_list != nullptr) ? g_rt.nav_turn_list : g_rt.nav_window;
            g_rt.nav_turn_list_bottom =
                find_child_by_viewname_rec(search_root, "TurnListBottomView", 0);
        }
    }
    if (g_rt.nav_turn_list == nullptr && g_rt.center_display != nullptr) {
        g_rt.nav_turn_list =
            find_child_by_classname_rec(g_rt.center_display, "NavTurnList::AnchoredView", 0);
    }
    if (g_rt.nav_turn_list_items == nullptr && g_rt.center_display != nullptr) {
        g_rt.nav_turn_list_items =
            find_child_by_classname_rec(g_rt.center_display, "NavTurnList::ItemList", 0);
    }
    if (g_rt.nav_turn_list_bottom == nullptr && g_rt.center_display != nullptr) {
        g_rt.nav_turn_list_bottom =
            find_child_by_viewname_rec(g_rt.center_display, "TurnListBottomView", 0);
    }
    if (g_rt.overlays_dv == nullptr) {
        g_rt.overlays_dv = find_overlays_view();
    }
}

static bool build_pin_views(void)
{
    /* Map pins render synchronously inside MapMarkerManager::draw(QPainter&) using
     * MapInterface::screenLocation + cached QImages (speedcam-v1/v2 proven path). */
    if (!g_rt.syms.syms_ok || g_rt.syms.NativeMapView_screenLocation_thunk == nullptr) {
        return false;
    }
    g_rt.pins_built = true;
    return true;
}

static bool build_overlay_views(void)
{
    if (g_rt.banner_container != nullptr && g_rt.capsule_container != nullptr) {
        return true;
    }
    if (g_rt.nav_window == nullptr || g_rt.overlays_dv == nullptr) {
        return false;
    }

    if (g_rt.banner_container == nullptr) {
        g_rt.banner_container = g_rt.syms.ConstructObj_TouchableDisplayView(g_rt.overlays_dv);
        if (g_rt.banner_container == nullptr) {
            return false;
        }
        setup_container_with_style(g_rt.banner_container, "Width:430; Height:60");
        /* ViewFactory::setupContainer sets SC_TOUCH_IGNORE_TOUCHES (0x10); clear it so
         * TouchableDisplayView receives tap-to-dismiss events. */
        g_rt.syms.DisplayView_setTouchBehavior(g_rt.banner_container, SC_TOUCH_IGNORE_TOUCHES, false);
        g_rt.syms.DisplayView_raise(g_rt.banner_container, nullptr);
        g_rt.syms.DisplayView_show(g_rt.banner_container, false);

        g_rt.banner_icon = create_image_with_style(g_rt.banner_container, "Width:24; Height:24");
        if (g_rt.banner_icon != nullptr) {
            g_rt.syms.DisplayView_setTouchBehavior(g_rt.banner_icon, SC_TOUCH_IGNORE_TOUCHES, true);
            g_rt.syms.DisplayView_moveTo(
                g_rt.banner_icon, k_banner_icon_x, k_banner_icon_y, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
            g_rt.syms.DisplayView_resizeTo(
                g_rt.banner_icon, k_banner_icon_sz, k_banner_icon_sz, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
        }

        g_rt.banner_label = create_label_with_style(
            g_rt.banner_container,
            "",
            "FontSize:18; Font:medium; Alignment:left|vcenter|wordwrap");
        if (g_rt.banner_label != nullptr) {
            g_rt.syms.DisplayView_setTouchBehavior(g_rt.banner_label, SC_TOUCH_IGNORE_TOUCHES, true);
            g_rt.syms.DisplayView_moveTo(
                g_rt.banner_label, k_banner_label_x, k_banner_label_y, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
            g_rt.syms.DisplayView_resizeTo(
                g_rt.banner_label, k_banner_label_w, k_banner_label_h, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
        }

        g_rt.syms.DisplayView_enable(g_rt.banner_container, true, true);

        if (sc_init_slot_object(
                &g_rt.dismiss_slot, g_rt.syms.QObject_ctor, on_banner_dismiss_clicked, nullptr)) {
            g_rt.syms.QObject_connect(
                g_rt.banner_container,
                "2released(int)",
                &g_rt.dismiss_slot,
                "1onTriggered()",
                SC_QT_AUTO_CONNECTION);
        }
    }

    if (g_rt.capsule_container == nullptr) {
        g_rt.capsule_container = create_container_with_style(g_rt.overlays_dv, "Width:70; Height:220");
        if (g_rt.capsule_container == nullptr) {
            return false;
        }
        g_rt.syms.DisplayView_setTouchBehavior(g_rt.capsule_container, SC_TOUCH_IGNORE_TOUCHES, true);
        g_rt.syms.DisplayView_raise(g_rt.capsule_container, nullptr);
        g_rt.syms.DisplayView_show(g_rt.capsule_container, false);

        g_rt.capsule_bg = create_image_with_style(g_rt.capsule_container, "Width:70; Height:220");
        if (g_rt.capsule_bg != nullptr) {
            g_rt.syms.DisplayView_moveTo(g_rt.capsule_bg, 0, 0, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
            g_rt.syms.DisplayView_resizeTo(
                g_rt.capsule_bg, SC_CID_CAPSULE_W, SC_CID_CAPSULE_H, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
        }

        g_rt.capsule_limit_label = create_label_with_style(
            g_rt.capsule_container, "", "FontSize:24; Font:bold; Color:Text/primary; Alignment:center");
        if (g_rt.capsule_limit_label != nullptr) {
            g_rt.syms.DisplayView_moveTo(
                g_rt.capsule_limit_label, 2, k_cap_limit_y, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
            g_rt.syms.DisplayView_resizeTo(
                g_rt.capsule_limit_label, 66, k_cap_limit_h, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
        }

        g_rt.capsule_avg_title = create_label_with_style(
            g_rt.capsule_container,
            "Average",
            "FontSize:14; Font:medium; Color:Text/secondary; Alignment:center");
        if (g_rt.capsule_avg_title != nullptr) {
            g_rt.syms.DisplayView_moveTo(
                g_rt.capsule_avg_title, 2, k_cap_avg_title_y, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
            g_rt.syms.DisplayView_resizeTo(
                g_rt.capsule_avg_title, 66, k_cap_avg_title_h, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
        }

        g_rt.capsule_avg_label = create_label_with_style(
            g_rt.capsule_container,
            "--",
            "FontSize:24; Font:mediumNumerical; Color:Text/primary; Alignment:center");
        if (g_rt.capsule_avg_label != nullptr) {
            g_rt.syms.DisplayView_moveTo(
                g_rt.capsule_avg_label, 2, k_cap_avg_val_y, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
            g_rt.syms.DisplayView_resizeTo(
                g_rt.capsule_avg_label, 66, k_cap_avg_val_h, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
        }

        g_rt.capsule_rem_title = create_label_with_style(
            g_rt.capsule_container,
            "Remaining Miles",
            "FontSize:14; Font:medium; Color:Text/secondary; Alignment:center|wordwrap");
        if (g_rt.capsule_rem_title != nullptr) {
            g_rt.syms.DisplayView_moveTo(
                g_rt.capsule_rem_title, 2, k_cap_rem_title_y, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
            g_rt.syms.DisplayView_resizeTo(
                g_rt.capsule_rem_title, 66, k_cap_rem_title_h, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
        }

        g_rt.capsule_rem_label = create_label_with_style(
            g_rt.capsule_container,
            "0.0",
            "FontSize:24; Font:mediumNumerical; Color:Text/primary; Alignment:center");
        if (g_rt.capsule_rem_label != nullptr) {
            g_rt.syms.DisplayView_moveTo(
                g_rt.capsule_rem_label, 2, k_cap_rem_val_y, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
            g_rt.syms.DisplayView_resizeTo(
                g_rt.capsule_rem_label, 66, k_cap_rem_val_h, 0.0f, SC_EASE_IMMEDIATE, 0.0f);
        }

        g_rt.syms.DisplayView_enable(g_rt.capsule_container, true, true);
    }

    return true;
}

/* ---------- Audio Chime Dispatch ---------- */

static void ensure_nav_chime_registered(void *audio)
{
    ScQtStringBuf qwav;
    int announce = SC_AUDIO_ANNOUNCE_USER_FEEDBACK;
    int priority = 1;
    int param_id = 100;
    int mute = 0;
    float vol = 1.0f;
    float adj = 0.0f;
    int zones = SC_AUDIO_ZONE_ALL_MASK;
    int zero = 0;

    if (g_rt.chime_added || audio == nullptr || !g_rt.syms.syms_ok) {
        return;
    }
    g_rt.syms.QString_ctor_cstr(&qwav, k_nav_chime_wav);
    g_rt.syms.Audio_asyncAddChime(
        audio,
        &announce,
        &priority,
        &param_id,
        &qwav,
        &mute,
        &vol,
        &adj,
        &zones,
        &zero,
        &zero,
        &zero,
        nullptr,
        false);
    g_rt.syms.QString_dtor(&qwav);
    g_rt.chime_added = true;
}

static void play_speedcam_chime_stock(void)
{
    void *audio = g_rt.syms.Audio_proxy();
    if (audio != nullptr) {
        int count = 1;
        g_rt.syms.Audio_asyncPlaySpeedAssistWarningChime(audio, &count, nullptr, false);
    }
}

static void *ducked_chime_worker(void *arg)
{
    const uint8_t *pcm = g_rt.chime_pcm;
    size_t len = g_rt.chime_pcm_len;
    uint32_t rate = g_rt.chime_pcm_rate;
    uint16_t port = g_rt.nav_audio_port;
    int rc;

    (void)arg;
    rc = sc_nav_chime_play_alsa(g_rt.chime_alsa_device, pcm, len, rate);
    if (rc != 0 && g_rt.nav_audio_port_explicit) {
        if (rate >= 40000u && pcm != nullptr && len >= 4u) {
            size_t in_cnt = len / 2u;
            size_t out_cnt = in_cnt / 2u;
            int16_t *dec = (int16_t *)malloc(out_cnt * sizeof(int16_t));
            if (dec != nullptr) {
                size_t got = sc_nav_chime_decimate_2x(
                    (const int16_t *)pcm, in_cnt, dec, out_cnt);
                if (got > 0u) {
                    rc = sc_nav_chime_send_tcp(
                        SC_NAV_CHIME_DEFAULT_HOST, port, (const uint8_t *)dec, got * 2u, 200);
                }
                free(dec);
            }
        } else {
            rc = sc_nav_chime_send_tcp(SC_NAV_CHIME_DEFAULT_HOST, port, pcm, len, 200);
        }
    }
    if (rc != 0) {
        g_rt.chime_fallback_pending = 1;
    }

    pthread_mutex_lock(&g_chime_mtx);
    g_rt.chime_in_flight = false;
    pthread_mutex_unlock(&g_chime_mtx);
    return nullptr;
}

static void play_speedcam_chime(void)
{
    void *audio;

    if (g_rt.cfg.chime_mode == SC_CHIME_OFF) {
        return;
    }

    if (g_rt.cfg.chime_mode == SC_CHIME_SPEED_ASSIST) {
        if (!g_rt.last_nav_audio_muted &&
            g_rt.chime_duck_enabled &&
            g_rt.chime_pcm != nullptr &&
            g_rt.chime_pcm_len > 0u &&
            g_rt.chime_pcm_rate > 0u) {
            bool spawned = false;
            pthread_mutex_lock(&g_chime_mtx);
            if (g_rt.chime_in_flight) {
                pthread_mutex_unlock(&g_chime_mtx);
                return;
            }
            g_rt.chime_in_flight = true;
            pthread_mutex_unlock(&g_chime_mtx);

            {
                pthread_attr_t attr;
                pthread_t tid;
                if (pthread_attr_init(&attr) == 0) {
                    (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
                    if (pthread_create(&tid, &attr, ducked_chime_worker, nullptr) == 0) {
                        spawned = true;
                    }
                    pthread_attr_destroy(&attr);
                }
            }
            if (spawned) {
                return;
            }

            pthread_mutex_lock(&g_chime_mtx);
            g_rt.chime_in_flight = false;
            pthread_mutex_unlock(&g_chime_mtx);
        }
        play_speedcam_chime_stock();
        return;
    }

    audio = g_rt.syms.Audio_proxy();

    if (audio != nullptr) {
        int announce = SC_AUDIO_ANNOUNCE_USER_FEEDBACK;
        int priority = 1;
        int param_id = 100;
        int count = 1;
        ensure_nav_chime_registered(audio);
        g_rt.syms.Audio_asyncPlayChime(audio, &announce, &priority, &param_id, &count, nullptr, false);
        return;
    }
    if (g_rt.center_display != nullptr) {
        g_rt.syms.CenterDisplay_playAudioChime(
            g_rt.center_display,
            SC_AUDIO_USER_FEEDBACK_TAP_OR_ALERT,
            false,
            -1.0f,
            SC_AUDIO_ZONE_ALL_MASK,
            0);
    }
}

/* ---------- Synchronous MapMarkerManager::draw(QPainter&) Pin Renderer ---------- */

static void *get_or_load_marker_qimage(ScAssetTheme theme, ScAssetIcon icon, int *out_w, int *out_h)
{
    size_t t_idx = (size_t)theme;
    size_t i_idx = (size_t)icon;
    ScCachedMarkerQImage *cache;
    char asset_path[512];

    if (t_idx >= 3u) {
        t_idx = (size_t)SC_ASSET_THEME_NIGHT;
    }
    if (i_idx >= 5u) {
        i_idx = (size_t)SC_ASSET_ICON_SPEED_CAMERA;
    }
    cache = &g_rt.marker_qimages[t_idx][i_idx];
    if (cache->loaded) {
        if (cache->valid) {
            if (out_w != nullptr) *out_w = cache->width;
            if (out_h != nullptr) *out_h = cache->height;
            return cache->storage;
        }
        if (out_w != nullptr) *out_w = 40;
        if (out_h != nullptr) *out_h = 40;
        return nullptr;
    }

    if (out_w != nullptr) *out_w = 40;
    if (out_h != nullptr) *out_h = 40;
    if (!g_rt.assets_ready || !g_rt.syms.syms_ok) {
        return nullptr;
    }
    if (sc_cid_get_asset_path(
            g_rt.active_asset_dir,
            SC_ASSET_KIND_MARKER,
            (ScAssetTheme)t_idx,
            (ScAssetIcon)i_idx,
            asset_path,
            sizeof(asset_path)) != 0 ||
        access(asset_path, R_OK) != 0) {
        g_rt.pixmap_fails++;
        cache->loaded = true;
        cache->valid = false;
        return nullptr;
    }

    memset(cache->storage, 0, sizeof(cache->storage));
    g_rt.syms.QImage_ctor_cstr(cache->storage, asset_path, nullptr);
    if (!g_rt.syms.QImage_isNull(cache->storage)) {
        cache->loaded = true;
        cache->valid = true;
        cache->width = g_rt.syms.QImage_width(cache->storage);
        cache->height = g_rt.syms.QImage_height(cache->storage);
        if (cache->width <= 0) cache->width = 40;
        if (cache->height <= 0) cache->height = 40;
        if (out_w != nullptr) *out_w = cache->width;
        if (out_h != nullptr) *out_h = cache->height;
        return cache->storage;
    }
    g_rt.syms.QImage_dtor(cache->storage);
    g_rt.pixmap_fails++;
    cache->loaded = true;
    cache->valid = false;
    return nullptr;
}

static bool pin_snap_equals(const ScPinDrawSnapshot *a, const ScPinDrawSnapshot *b)
{
    size_t i;
    if (a->count != b->count ||
        a->render_cap != b->render_cap ||
        a->theme != b->theme ||
        a->route_active != b->route_active) {
        return false;
    }
    for (i = 0u; i < a->count; ++i) {
        if (a->pins[i].cam_idx != b->pins[i].cam_idx ||
            a->pins[i].cam_type != b->pins[i].cam_type) {
            return false;
        }
    }
    return true;
}

static void update_pin_draw_snapshot(
    uint64_t now_ms,
    const ScEngineOutput *eng_out,
    const ScTelemetryInput *tel_in)
{
    ScPinDrawSnapshot next;
    size_t i;
    size_t n;
    bool changed;

    memset(&next, 0, sizeof(next));
    next.theme = sc_pin_asset_theme_from_flags(tel_in->night_mode ? 1 : 0, tel_in->dark_day ? 1 : 0);
    next.route_active = g_rt.route_line_active || (tel_in->nav_active_route_status == 2u);
    if (next.route_active) {
        next.render_cap = SC_PIN_CAP_ACTIVE_NAV;
    } else if (!g_rt.cfg.free_drive_enabled) {
        next.render_cap = 0u;
    } else if (tel_in->shift_state == SC_SHIFT_PARK) {
        next.render_cap = SC_PIN_CAP_PARKED;
    } else {
        next.render_cap = SC_PIN_CAP_FREE_DRIVE;
    }

    n = eng_out->pin_count;
    if (n > SC_MAX_VISIBLE_PINS) {
        n = SC_MAX_VISIBLE_PINS;
    }
    next.count = n;
    for (i = 0u; i < n; ++i) {
        next.pins[i].cam_idx = eng_out->pins[i].cam_idx;
        next.pins[i].lat = (double)eng_out->pins[i].lat_e6 * 1e-6;
        next.pins[i].lon = (double)eng_out->pins[i].lon_e6 * 1e-6;
        next.pins[i].cam_type = eng_out->pins[i].cam_type;
    }

    changed = !pin_snap_equals(&g_rt.pin_snap, &next);
    if (changed) {
        size_t prev_count = g_rt.pin_snap.count;
        bool zero_transition = (prev_count == 0u && next.count > 0u) ||
                               (prev_count > 0u && next.count == 0u);
        bool theme_changed = (g_rt.pin_snap.theme != next.theme);
        bool stationary = (fabs(tel_in->speed_mps) < 1.0);
        bool throttled_change = (g_rt.last_pin_repaint_ms == 0u) ||
                                (now_ms >= g_rt.last_pin_repaint_ms &&
                                 (now_ms - g_rt.last_pin_repaint_ms) >= 500u);
        g_rt.pin_snap_busy = 1;
        g_rt.pin_snap = next;
        g_rt.pin_snap_busy = 0;

        /* Trigger a map repaint when pins appear/disappear, theme changes, while stationary,
         * or when pin set changes while driving (throttled >= 500 ms so retained passed pins
         * do not suppress repaints when new forward cameras enter pin_snap). */
        if ((zero_transition || stationary || theme_changed || throttled_change) &&
            g_rt.native_map_view != nullptr && g_rt.syms.syms_ok) {
            void *map_dv = g_rt.syms.NativeMapView_displayView(g_rt.native_map_view);
            if (map_dv != nullptr) {
                g_rt.syms.DisplayView_update(map_dv);
                g_rt.last_pin_repaint_ms = now_ms;
            }
        }
    }
}

static void draw_pins_on_map(void *marker_mgr, void *painter)
{
    void *map_iface;
    ScQPointF32 projected[SC_MAX_VISIBLE_PINS];
    bool projected_valid[SC_MAX_VISIBLE_PINS];
    ScScreenPinIn sp_in[SC_MAX_VISIBLE_PINS];
    bool sp_keep[SC_MAX_VISIBLE_PINS];
    size_t sp_map[SC_MAX_VISIBLE_PINS];
    size_t sp_n = 0u;
    size_t drawn_count = 0u;
    size_t render_cap;
    size_t scale_idx = SC_MAX_VISIBLE_PINS;
    size_t fallback_idx = SC_MAX_VISIBLE_PINS;
    size_t i;
    size_t n;

    if (marker_mgr == nullptr || painter == nullptr || !g_rt.init_done || !g_rt.syms.syms_ok) {
        return;
    }
    if (g_rt.pin_snap_busy) {
        return;
    }
    n = g_rt.pin_snap.count;
    render_cap = g_rt.pin_snap.render_cap;
    if (n == 0u || render_cap == 0u) {
        g_rt.last_drawn_pins = 0u;
        return;
    }
    if (n > SC_MAX_VISIBLE_PINS) {
        n = SC_MAX_VISIBLE_PINS;
    }

    /* MapInterface* offset in MapMarkerManager is 1064 (0x428) across 2025.20.6 & 2025.38.7 */
    map_iface = *(void **)((char *)marker_mgr + 1064);
    if (map_iface == nullptr) {
        return;
    }

    g_rt.draw_frames_total++;

    for (i = 0u; i < n; ++i) {
        ScQtLocationCoordBuf coord;
        ScQPointF32 pt;
        if (g_rt.pin_snap.pins[i].lat == 0.0 && g_rt.pin_snap.pins[i].lon == 0.0) {
            projected_valid[i] = false;
            continue;
        }
        g_rt.syms.LocationCoordinate_ctor_dd(&coord, g_rt.pin_snap.pins[i].lat, g_rt.pin_snap.pins[i].lon);
        pt = g_rt.syms.NativeMapView_screenLocation_thunk(map_iface, &coord);
        g_rt.syms.LocationCoordinate_dtor(&coord);
        if (!isfinite(pt.xp) || !isfinite(pt.yp)) {
            projected_valid[i] = false;
            continue;
        }
        projected[i] = pt;
        projected_valid[i] = true;
        if (fallback_idx == SC_MAX_VISIBLE_PINS) {
            fallback_idx = i;
        }
        if (scale_idx == SC_MAX_VISIBLE_PINS &&
            pt.xp >= 0.0f && pt.xp <= 1920.0f && pt.yp >= 0.0f && pt.yp <= 1920.0f) {
            scale_idx = i;
        }
    }

    if (fallback_idx >= n) {
        g_rt.last_drawn_pins = 0u;
        return;
    }

    /* Free-drive clutter gate (<= 150 m/px); active route omits zoom cutoff unless active_route_zoom_gate */
    if (!g_rt.pin_snap.route_active || g_rt.cfg.active_route_zoom_gate) {
        size_t z_idx = (scale_idx < n) ? scale_idx : fallback_idx;
        ScQtLocationCoordBuf c1;
        ScQPointF32 p1;
        g_rt.syms.LocationCoordinate_ctor_dd(&c1, g_rt.pin_snap.pins[z_idx].lat + 0.01, g_rt.pin_snap.pins[z_idx].lon);
        p1 = g_rt.syms.NativeMapView_screenLocation_thunk(map_iface, &c1);
        g_rt.syms.LocationCoordinate_dtor(&c1);
        if (isfinite(p1.xp) && isfinite(p1.yp)) {
            float px = hypotf(p1.xp - projected[z_idx].xp, p1.yp - projected[z_idx].yp);
            if (px >= 0.01f) {
                double m_per_px = 1111.95 / (double)px;
                double max_mpp = g_rt.pin_snap.route_active ? 2500.0 : 150.0;
                if (m_per_px > max_mpp) {
                    g_rt.last_drawn_pins = 0u;
                    return;
                }
            }
        }
    }

    /* Filter to viewport, de-overlap via shared Manhattan cull (35 px), and cap post-cull */
    for (i = 0u; i < n; ++i) {
        ScQPointF32 pt;
        if (!projected_valid[i]) {
            continue;
        }
        pt = projected[i];
        if (pt.xp < -100.0f || pt.xp > 2500.0f || pt.yp < -100.0f || pt.yp > 2500.0f) {
            continue;
        }
        sp_in[sp_n].x = pt.xp;
        sp_in[sp_n].y = pt.yp;
        sp_in[sp_n].priority = 1u;
        sp_map[sp_n] = i;
        sp_keep[sp_n] = false;
        sp_n++;
    }

    if (sp_n > 0u) {
        (void)sc_deoverlap_screen_pins(sp_in, sp_n, SC_CID_PIN_MIN_DIST_PX, sp_keep);
    }

    /* Single forward pass, center-anchored 40x40 markers, zero active-pin frame */
    for (i = 0u; i < sp_n && drawn_count < render_cap; ++i) {
        size_t idx;
        ScQPointF32 pt;
        int img_w = 40;
        int img_h = 40;
        ScAssetIcon icon;
        void *qimg;
        ScQPointF32 draw_pt;

        if (!sp_keep[i]) {
            continue;
        }
        idx = sp_map[i];
        pt = projected[idx];

        icon = sc_asset_icon_from_cam_type(g_rt.pin_snap.pins[idx].cam_type);
        qimg = get_or_load_marker_qimage(g_rt.pin_snap.theme, icon, &img_w, &img_h);
        draw_pt.xp = pt.xp - ((float)img_w * 0.5f);
        draw_pt.yp = pt.yp - ((float)img_h * 0.5f);

        if (qimg != nullptr) {
            g_rt.syms.QPainter_drawImage_pointf(painter, &draw_pt, qimg);
        } else {
            int bx = (int)(pt.xp - 12.0f);
            int by = (int)(pt.yp - 12.0f);
            g_rt.syms.QPainter_fillRect_color(painter, bx, by, 24, 24, 12);
            g_rt.syms.QPainter_fillRect_color(painter, bx + 2, by + 2, 20, 20, 7);
        }
        drawn_count++;
    }

    g_rt.last_drawn_pins = (uint32_t)drawn_count;
}

/* ---------- Projection + Tick Evaluation ---------- */

static bool is_turn_list_active_dv(void)
{
    char buf[32];
    if (dv_read_string("NAVGUI_turnListState", buf, sizeof(buf))) {
        if (strcmp(buf, "Active") == 0 ||
            strcmp(buf, "Expanded") == 0 ||
            strcmp(buf, "Minimized") == 0 ||
            strcmp(buf, "Open") == 0) {
            return true;
        }
    }
    if (dv_read_string("NAVGUI_turnListNavState", buf, sizeof(buf))) {
        if (strcmp(buf, "Routing") == 0 || strcmp(buf, "Active") == 0) {
            return true;
        }
    }
    return false;
}

static void project_and_apply_ui(
    uint64_t now_ms,
    const ScEngineOutput *eng_out,
    const ScTelemetryInput *tel_in,
    bool is_rhd)
{
    ScCidLayout layout;
    ScCidRenderDesired desired;
    ScQRectI32 r_anchored;
    ScQRectI32 r_items;
    ScQRectI32 r_bottom;
    bool anchored_vis = false;
    bool items_vis = false;
    bool bottom_vis = false;
    bool turn_list_vis = false;
    bool active_nav = (tel_in->nav_active_route_status == 2u);
    bool banner_docked = false;
    int32_t turn_list_bottom_y = 0;

    if (!g_rt.ui_built) {
        bool pins_ok;
        bool overlays_ok;
        refresh_ui_refs();
        pins_ok = build_pin_views();
        overlays_ok = build_overlay_views();
        if (pins_ok && overlays_ok) {
            sc_cid_shadow_init(&g_rt.shadow);
            g_rt.ui_built = true;
        } else {
            return;
        }
    }

    /* Publish pin snapshot for MapMarkerManager::draw(QPainter&) */
    update_pin_draw_snapshot(now_ms, eng_out, tel_in);

    if (g_rt.nav_turn_list == nullptr || g_rt.nav_turn_list_items == nullptr ||
        g_rt.nav_turn_list_bottom == nullptr) {
        refresh_ui_refs();
    }
    memset(&r_anchored, 0, sizeof(r_anchored));
    memset(&r_items, 0, sizeof(r_items));
    memset(&r_bottom, 0, sizeof(r_bottom));
    if (g_rt.nav_turn_list != nullptr && g_rt.syms.DisplayView_isVisible(g_rt.nav_turn_list, nullptr)) {
        g_rt.syms.DisplayView_relativePositionRect(&r_anchored, g_rt.nav_turn_list, g_rt.overlays_dv);
        if (r_anchored.y2 >= r_anchored.y1) {
            anchored_vis = true;
            turn_list_vis = true;
            turn_list_bottom_y = r_anchored.y2 + 1;
        }
    }
    if (g_rt.nav_turn_list_bottom != nullptr &&
        g_rt.syms.DisplayView_isVisible(g_rt.nav_turn_list_bottom, nullptr)) {
        g_rt.syms.DisplayView_relativePositionRect(&r_bottom, g_rt.nav_turn_list_bottom, g_rt.overlays_dv);
        if (r_bottom.y2 >= r_bottom.y1) {
            bottom_vis = true;
            turn_list_vis = true;
            turn_list_bottom_y = r_bottom.y2 + 1;
        }
    }
    if (g_rt.nav_turn_list_items != nullptr &&
        g_rt.syms.DisplayView_isVisible(g_rt.nav_turn_list_items, nullptr)) {
        g_rt.syms.DisplayView_relativePositionRect(&r_items, g_rt.nav_turn_list_items, g_rt.overlays_dv);
        if (r_items.y2 >= r_items.y1) {
            items_vis = true;
            if (!turn_list_vis) {
                turn_list_vis = true;
                turn_list_bottom_y = r_items.y2 + 1;
            }
        }
    }
    if (!turn_list_vis && (is_turn_list_active_dv() || active_nav)) {
        turn_list_vis = true;
        turn_list_bottom_y = 600;
    }

    sc_compute_cid_layout(turn_list_vis, turn_list_bottom_y, is_rhd, &layout);

    /* Active-nav flush banner docking in DisplayDeviceOverlays coordinates:
     * default cid_banner_embed=false docks flush underneath TurnListBottomView
     * (or NavTurnList::AnchoredView when within bounds) across both LHD and RHD. */
    if (active_nav && turn_list_vis) {
        const ScQRectI32 *dock_r = nullptr;
        if (g_rt.cfg.cid_banner_embed && items_vis) {
            dock_r = &r_items;
        } else if (bottom_vis) {
            dock_r = &r_bottom;
        } else if (anchored_vis && r_anchored.y2 + 1 + SC_CID_BANNER_H <= SC_CID_BOTTOM_SAFE_Y) {
            dock_r = &r_anchored;
        }
        if (dock_r != nullptr) {
            int32_t dock_y = dock_r->y2 + 1;
            int32_t dock_x = (dock_r->x1 >= 0 && dock_r->x1 + SC_CID_BANNER_W <= SC_CID_WIDTH)
                                 ? dock_r->x1
                                 : layout.banner_rect.x;
            bool overlaps_capsule = g_rt.cfg.cid_capsule_fallback &&
                                    dock_x < (layout.capsule_rect.x + layout.capsule_rect.w) &&
                                    (dock_x + SC_CID_BANNER_W) > layout.capsule_rect.x &&
                                    dock_y < (layout.capsule_rect.y + layout.capsule_rect.h) &&
                                    (dock_y + SC_CID_BANNER_H) > layout.capsule_rect.y;
            if (dock_y >= 0 &&
                dock_y + SC_CID_BANNER_H <= SC_CID_BOTTOM_SAFE_Y &&
                !overlaps_capsule) {
                layout.banner_rect.x = dock_x;
                layout.banner_rect.y = dock_y;
                banner_docked = true;
            }
        }
    }
    g_rt.banner_docked = banner_docked;

    /* Pins are rendered synchronously via MapMarkerManager::draw; shadow manages banner & capsule */
    sc_cid_build_desired_cfg(eng_out, tel_in, &layout, nullptr, 0u, &g_rt.cfg, &desired);
    sc_cid_shadow_apply(&g_rt.shadow, &desired, &k_qtcar_ui_ops, nullptr);

    if (g_rt.shadow.banner.visible && g_rt.shadow.banner.theme_set &&
        g_rt.banner_docked != g_rt.banner_applied_docked && g_rt.banner_container != nullptr) {
        apply_banner_theme_colors(g_rt.banner_applied_theme);
        g_rt.banner_applied_docked = g_rt.banner_docked;
        g_rt.syms.DisplayView_update(g_rt.banner_container);
    }

    /* Bounded 2-tick post-show compositor flush so newly revealed cards never stall on Frame 1 */
    if (g_rt.banner_flush_ticks > 0u) {
        g_rt.banner_flush_ticks--;
        if (g_rt.shadow.banner.visible && g_rt.banner_container != nullptr) {
            g_rt.syms.DisplayView_update(g_rt.banner_container);
            if (g_rt.overlays_dv != nullptr) {
                g_rt.syms.DisplayView_update(g_rt.overlays_dv);
            }
        }
    }
    if (g_rt.capsule_flush_ticks > 0u) {
        g_rt.capsule_flush_ticks--;
        if (g_rt.shadow.capsule.visible && g_rt.capsule_container != nullptr) {
            g_rt.syms.DisplayView_update(g_rt.capsule_container);
            if (g_rt.overlays_dv != nullptr) {
                g_rt.syms.DisplayView_update(g_rt.overlays_dv);
            }
        }
    }
}

static double haversine_m_local(double lat1, double lon1, double lat2, double lon2)
{
    const double d2r = 3.14159265358979323846 / 180.0;
    double mean_lat = 0.5 * (lat1 + lat2) * d2r;
    double dx = (lon2 - lon1) * d2r * cos(mean_lat) * 6371000.0;
    double dy = (lat2 - lat1) * d2r * 6371000.0;
    return hypot(dx, dy);
}

static void read_live_telemetry(uint64_t now_ms, ScTelemetryInput *out_in, bool *out_rhd)
{
    ScGpsStreamSample est;
    ScGpsStreamSample geo;
    ScGpsStreamSample chosen;
    uint32_t chosen_id;
    double v_double = 0.0;
    double gps_spd_mps = 0.0;
    bool est_lat_ok = false;
    bool est_lon_ok = false;
    bool geo_lat_ok = false;
    bool geo_lon_ok = false;

    memset(out_in, 0, sizeof(*out_in));
    memset(&est, 0, sizeof(est));
    memset(&geo, 0, sizeof(geo));
    memset(&chosen, 0, sizeof(chosen));

    out_in->now_ms = now_ms;
    out_in->chime_in_voice_mode = true;
    out_in->enable_speed_cam_alerts = dv_read_bool("GUI_enableSpeedCamAlerts", true);
    out_in->mute_nav_vol = dv_read_bool("GUI_muteNavVolume", false);
    if (dv_read_double_full("GUI_navAudioVolume", &v_double)) {
        out_in->nav_audio_vol = v_double;
    } else {
        out_in->nav_audio_vol = 5.0;
    }
    out_in->gui_chime_guidance = dv_read_bool("GUI_chimeGuidance", true);
    out_in->metric_dist = decode_metric_dist();
    {
        bool day_mode = dv_read_bool("GUI_dayMode", true);
        bool solar_day = dv_read_bool("LOC_solarAngleDayMode", false);
        out_in->night_mode = !day_mode;
        out_in->dark_day = !day_mode && solar_day;
    }
    {
        char lang[32];
        if (dv_read_string("GUI_language", lang, sizeof(lang))) {
            out_in->use_en_gb =
                (strncmp(lang, "en-GB", 5) == 0 || strncmp(lang, "en_GB", 5) == 0);
        }
    }

    out_in->shift_state = decode_shift_state();
    out_in->nav_active_route_status = decode_route_status();
    if (g_rt.route_line_active && out_in->nav_active_route_status == 0u) {
        out_in->nav_active_route_status = 2u;
    }
    out_in->nav_rerouting_status = decode_reroute_status();
    out_in->map_tracking_mode = decode_tracking_mode();
    out_in->map_zoom_level = decode_zoom_level();

    if (dv_read_double_full("VAPI_vehicleSpeed", &v_double) && v_double > 0.0) {
        out_in->vapi_vehicle_speed_mph = v_double;
    }
    {
        int disp_speed = 0;
        if (dv_read_int("VAPI_displaySpeed", &disp_speed) && disp_speed > 0) {
            out_in->vapi_display_speed_mph = out_in->metric_dist
                ? ((double)disp_speed * 0.621371192237334)
                : (double)disp_speed;
        }
    }
    if (dv_read_double_full("VAPI_vehicleSpeedLimit", &v_double) &&
        v_double >= 5.0 && v_double <= 100.0) {
        out_in->vapi_speed_limit_mph = (uint8_t)llround(v_double);
    }

    if (dv_read_double_full("LOC_spdUsedForEst", &v_double) && v_double > 0.0) {
        gps_spd_mps = v_double;
    } else if (dv_read_double_full("LOC_averageSpeed", &v_double) && v_double > 0.0) {
        gps_spd_mps = v_double;
    }

    est.timestamp_ms = now_ms;
    est.estimated_gps_valid = dv_read_bool("LOC_estimatedGPSValid", false);
    est_lat_ok = dv_read_double_full("LOC_estimatedLat", &est.lat_deg);
    est_lon_ok = dv_read_double_full("LOC_estimatedLon", &est.lon_deg);
    if (dv_read_double_full("LOC_estimatedHdg", &v_double)) {
        est.heading_deg = v_double;
    }
    est.pos_valid = est.estimated_gps_valid && est_lat_ok && est_lon_ok;
    if (out_in->vapi_vehicle_speed_mph > 0.1) {
        est.speed_mps = out_in->vapi_vehicle_speed_mph * 0.44704;
    } else if (gps_spd_mps > 0.1) {
        est.speed_mps = gps_spd_mps;
        out_in->vapi_vehicle_speed_mph = gps_spd_mps * 2.2369362920544023;
    } else {
        est.speed_mps = 0.0;
    }

    geo.timestamp_ms = now_ms;
    geo_lat_ok = dv_read_double_full("LOC_geoLat", &geo.lat_deg);
    geo_lon_ok = dv_read_double_full("LOC_geoLon", &geo.lon_deg);
    if (dv_read_double_full("LOC_geoHdg", &v_double)) {
        geo.heading_deg = v_double;
    }
    if (dv_read_double_full("LOC_geoSpd", &v_double) && v_double > 0.0) {
        geo.speed_mps = v_double;
    } else {
        geo.speed_mps = est.speed_mps;
    }
    geo.pos_valid = dv_read_bool("LOC_geoValidFix", geo_lat_ok && geo_lon_ok) && geo_lat_ok && geo_lon_ok;

    chosen_id = sc_gps_select_source(&g_rt.gps_mux, now_ms, &est, &geo, &chosen);

    /* Fallback speed from GPS displacement when CAN VAPI_vehicleSpeed & LOC_spd are unavailable */
    if (chosen.pos_valid && chosen.speed_mps < 0.1 && g_rt.has_prev_live_gps && now_ms > g_rt.prev_live_ms) {
        double dt_s = (double)(now_ms - g_rt.prev_live_ms) / 1000.0;
        if (dt_s >= 0.05 && dt_s <= 2.5) {
            double dm = haversine_m_local(g_rt.prev_live_lat, g_rt.prev_live_lon, chosen.lat_deg, chosen.lon_deg);
            double derived = dm / dt_s;
            if (derived >= 0.5 && derived <= 90.0) {
                chosen.speed_mps = derived;
                if (out_in->vapi_vehicle_speed_mph < 0.1) {
                    out_in->vapi_vehicle_speed_mph = derived * 2.2369362920544023;
                }
            }
        }
    }
    if (chosen.pos_valid) {
        g_rt.has_prev_live_gps = true;
        g_rt.prev_live_lat = chosen.lat_deg;
        g_rt.prev_live_lon = chosen.lon_deg;
        g_rt.prev_live_ms = now_ms;
    }

    out_in->gps_msg_id = chosen_id;
    out_in->pos_valid = chosen.pos_valid;
    out_in->estimated_gps_valid = est.estimated_gps_valid;
    out_in->lat_deg = chosen.lat_deg;
    out_in->lon_deg = chosen.lon_deg;
    out_in->heading_deg = chosen.heading_deg;
    out_in->speed_mps = chosen.speed_mps;

    if (out_rhd != nullptr) {
        *out_rhd = g_rt.syms.VehicleUtils_rightHandDrive();
    }
}

static void on_tick(void *ud)
{
    uint64_t now_ms;
    ScTelemetryInput tel_in;
    ScEngineOutput eng_out;
    TsicPacket pkt;
    bool is_rhd = false;
    bool dismiss_req = false;

    (void)ud;
    if (!g_rt.init_done || !g_rt.syms.syms_ok) {
        return;
    }
    if (g_rt.chime_fallback_pending) {
        g_rt.chime_fallback_pending = 0;
        play_speedcam_chime_stock();
    }

    now_ms = monotonic_ms();
    read_live_telemetry(now_ms, &tel_in, &is_rhd);

    if (g_rt.test_ipc.enabled) {
        (void)sc_cid_test_ipc_poll(&g_rt.test_ipc, now_ms);
        sc_cid_apply_test_override(&g_rt.test_ipc, now_ms, &tel_in, &is_rhd, &dismiss_req);
        if (dismiss_req && g_rt.has_last_out) {
            sc_engine_dismiss_banner(&g_rt.engine, &g_rt.last_out);
        }
    }

    pthread_mutex_lock(&g_route_mtx);
    if (g_tick_route_gen != g_route_buf.merged.generation) {
        g_tick_route = g_route_buf.merged;
        g_tick_route_gen = g_tick_route.generation;
    }
    pthread_mutex_unlock(&g_route_mtx);
    tel_in.route = (g_tick_route.count >= 2u) ? &g_tick_route : nullptr;

    sc_engine_tick(&g_rt.engine, &tel_in, &eng_out);
    g_rt.last_out = eng_out;
    g_rt.has_last_out = true;
    g_rt.last_nav_audio_muted = (tel_in.mute_nav_vol || tel_in.nav_audio_vol <= 0.01);

    if (eng_out.play_chime) {
        play_speedcam_chime();
    }

    project_and_apply_ui(now_ms, &eng_out, &tel_in, is_rhd);

    if (g_rt.ic_udp.enabled) {
        TsipPacket pin_pkt;
        sc_engine_build_tsic(&g_rt.engine, &tel_in, &eng_out, &pkt);
        (void)sc_cid_ic_udp_maybe_send(&g_rt.ic_udp, now_ms, &pkt);
        sc_engine_build_tsip(&g_rt.engine, &tel_in, &eng_out, &pin_pkt);
        (void)sc_cid_ic_udp_maybe_send_pins(&g_rt.ic_udp, now_ms, &pin_pkt);
    }

    if (g_rt.test_ipc.enabled && g_rt.env_status_file != nullptr) {
        ScCidStatusSnapshot snap;

        memset(&snap, 0, sizeof(snap));
        snap.ticks_total = g_rt.shadow.ticks_total;
        snap.setter_calls_total = g_rt.shadow.setter_calls_total;
        snap.active_zone = eng_out.zone_active;
        snap.zone_id = eng_out.active_zone_id;
        snap.avg_speed_mph = eng_out.avg_speed_mph;
        snap.overspeed = eng_out.overspeed;
        snap.approach_state = eng_out.approach_state;
        snap.pin_count = eng_out.pin_count;
        snap.rhd = is_rhd;
        snap.syms_ok = g_rt.syms.syms_ok;
        snap.db_loaded = (g_rt.db != nullptr);
        snap.ic_udp_sent = g_rt.ic_udp.packets_sent + g_rt.ic_udp.pin_packets_sent;
        snap.has_map_transform = g_rt.has_map_transform;
        snap.overlays_ok = (g_rt.overlays_dv != nullptr);
        snap.nav_win_ok = (g_rt.nav_window != nullptr);
        snap.pins_ok = g_rt.pins_built;
        snap.banner_ok = (g_rt.banner_container != nullptr);
        snap.banner_vis = eng_out.banner_visible;
        snap.banner_have_vis = g_rt.shadow.banner.visible;
        snap.capsule_ok = (g_rt.capsule_container != nullptr);
        snap.pins_vis = g_rt.last_drawn_pins;
        snap.pin0_x = -9999;
        snap.pin0_y = -9999;
        snap.pixmap_fails = g_rt.pixmap_fails;
        snap.route_pts = g_tick_route.count;
        snap.route_matched = eng_out.route_matched;
        snap.route_gen = g_tick_route.generation;
        (void)sc_cid_write_status_file(g_rt.env_status_file, true, &snap);
    }
}

static void on_qt_init(void *ud)
{
    const char *db_path;
    const char *asset_dir;
    (void)ud;

    if (g_rt.init_done || g_rt.disabled) {
        return;
    }

    if (!g_rt.syms.syms_ok && !qtcar_syms_resolve(&g_rt.syms)) {
        g_rt.fatal_logged = true;
        return;
    }

    sc_cid_shadow_init(&g_rt.shadow);

    asset_dir = (g_rt.env_asset_dir != nullptr && g_rt.env_asset_dir[0] != '\0')
                    ? g_rt.env_asset_dir
                    : k_default_asset_dir;
    if (sc_cid_materialize_assets(asset_dir) == 0 &&
        strlen(asset_dir) < sizeof(g_rt.active_asset_dir)) {
        memcpy(g_rt.active_asset_dir, asset_dir, strlen(asset_dir) + 1u);
        g_rt.assets_ready = true;
    } else {
        fprintf(stderr, "[speedcam_cid] WARN: failed to materialize assets in '%s'\n", asset_dir);
    }

    db_path = (g_rt.env_db_path != nullptr && g_rt.env_db_path[0] != '\0')
                  ? g_rt.env_db_path
                  : k_default_db_path;
    if (sc_cid_path_is_non_var(db_path)) {
        TcdbError err = TCDB_OK;
        g_rt.db = tcdb_open_file_ex(db_path, &err);
        if (g_rt.db == nullptr) {
            fprintf(stderr, "[speedcam_cid] WARN: failed to open DB '%s' (%s)\n", db_path, tcdb_error_str(err));
        }
    } else {
        fprintf(stderr, "[speedcam_cid] WARN: refusing /var DB path '%s'\n", db_path);
    }

    sc_engine_init(&g_rt.engine, g_rt.db);
    sc_engine_set_config(&g_rt.engine, &g_rt.cfg);

    if (g_rt.ic_udp_enabled) {
        if (sc_cid_ic_udp_init(&g_rt.ic_udp, true, g_rt.ic_host, g_rt.ic_port) != 0) {
            fprintf(stderr,
                    "[speedcam_cid] WARN: IC UDP disabled (invalid or missing numeric IPv4 SPEEDCAM_IC_HOST)\n");
        }
    }
    if (g_rt.test_ipc_enabled) {
        (void)sc_cid_test_ipc_init(&g_rt.test_ipc, true, g_rt.test_ipc_port);
    }

    if (g_rt.chime_duck_enabled) {
        if (sc_nav_chime_load_native_pcm(
                k_speed_assist_s16,
                k_nav_chime_wav,
                &g_rt.chime_pcm,
                &g_rt.chime_pcm_len,
                &g_rt.chime_pcm_rate) != 0) {
            fprintf(stderr, "[speedcam_cid] WARN: failed loading ducked chime PCM; using stock speed-assist chime\n");
        }
    }

    refresh_ui_refs();
    if (build_pin_views() && build_overlay_views()) {
        sc_cid_shadow_init(&g_rt.shadow);
        g_rt.ui_built = true;
    }

    if (sc_init_slot_object(&g_rt.tick_slot, g_rt.syms.QObject_ctor, on_tick, nullptr)) {
        g_rt.syms.QTimer_ctor(&g_rt.tick_timer, nullptr);
        g_rt.syms.QTimer_setInterval(&g_rt.tick_timer, 200);
        g_rt.syms.QObject_connect(
            &g_rt.tick_timer, "2timeout()", &g_rt.tick_slot, "1onTriggered()", SC_QT_AUTO_CONNECTION);
        g_rt.syms.QTimer_start(&g_rt.tick_timer);
        g_rt.tick_timer_started = true;
    }

    g_rt.init_done = true;
}

/* ---------- Stage 1 Passive Constructor & LD_PRELOAD Interposers ---------- */

static bool is_target_qtcar_process(void)
{
    int fd = open("/proc/self/cmdline", O_RDONLY);
    char buf[512];
    ssize_t n;
    const char *slash;
    const char *base;

    if (fd < 0) {
        return true; /* Fail-open on non-Linux syntax checks */
    }
    n = read(fd, buf, sizeof(buf) - 1u);
    close(fd);
    if (n <= 0) {
        return false;
    }
    buf[n] = '\0';
    slash = strrchr(buf, '/');
    base = (slash != nullptr) ? (slash + 1) : buf;
    return (strcmp(base, "QtCar") == 0);
}

static void strip_own_preload(void)
{
    const char *orig = getenv("LD_PRELOAD");
    char buf[4096];
    char out_env[4096];
    char *saveptr = nullptr;
    char *tok;

    if (orig == nullptr || orig[0] == '\0') {
        return;
    }
    strncpy(buf, orig, sizeof(buf) - 1u);
    buf[sizeof(buf) - 1u] = '\0';
    out_env[0] = '\0';

    tok = strtok_r(buf, " :", &saveptr);
    while (tok != nullptr) {
        if (strstr(tok, "libspeedcam_cid") == nullptr) {
            if (out_env[0] != '\0') {
                strncat(out_env, ":", sizeof(out_env) - strlen(out_env) - 1u);
            }
            strncat(out_env, tok, sizeof(out_env) - strlen(out_env) - 1u);
        }
        tok = strtok_r(nullptr, " :", &saveptr);
    }
    if (out_env[0] != '\0') {
        setenv("LD_PRELOAD", out_env, 1);
    } else {
        unsetenv("LD_PRELOAD");
    }
}

__attribute__((constructor)) static void sc_cid_ctor(void)
{
    const char *dis = getenv("SPEEDCAM_CID_DISABLE");
    const char *ipc = getenv("SPEEDCAM_TEST_IPC");
    const char *ic_en = getenv("SPEEDCAM_IC_UDP_ENABLE");

    memset(&g_rt, 0, sizeof(g_rt));
    sc_config_default(&g_rt.cfg);
    g_rt.ic_udp.sock_fd = -1;
    g_rt.test_ipc.sock_fd = -1;
    pthread_mutex_lock(&g_route_mtx);
    sc_route_buf_init(&g_route_buf);
    memset(&g_tick_route, 0, sizeof(g_tick_route));
    g_tick_route_gen = 0u;
    pthread_mutex_unlock(&g_route_mtx);

    if (!is_target_qtcar_process()) {
        g_rt.disabled = true;
        return;
    }
    g_rt.in_qtcar = true;
    strip_own_preload();

    if (dis != nullptr && strcmp(dis, "1") == 0) {
        g_rt.disabled = true;
        return;
    }

    sc_config_from_env(&g_rt.cfg);
    g_rt.env_db_path = getenv("SPEEDCAM_DB_PATH");
    g_rt.env_asset_dir = getenv("SPEEDCAM_ASSET_DIR");
    g_rt.env_status_file = getenv("SPEEDCAM_STATUS_FILE");
    g_rt.test_ipc_enabled = (ipc != nullptr && strcmp(ipc, "1") == 0);
    g_rt.test_ipc_port =
        parse_port_env(getenv("SPEEDCAM_TEST_IPC_PORT"), (uint16_t)SC_CID_TEST_IPC_DEFAULT_PORT);
    g_rt.ic_udp_enabled = (ic_en != nullptr && strcmp(ic_en, "1") == 0);
    g_rt.ic_host = getenv("SPEEDCAM_IC_HOST");
    g_rt.ic_port =
        parse_port_env(getenv("SPEEDCAM_IC_PORT"), (uint16_t)SC_CID_IC_UDP_DEFAULT_PORT);
    {
        const char *duck = getenv("SPEEDCAM_CHIME_DUCK");
        const char *nav_port_env = getenv("SPEEDCAM_NAV_AUDIO_PORT");
        const char *alsa_dev = getenv("SPEEDCAM_CHIME_ALSA_DEVICE");
        g_rt.chime_duck_enabled = !(duck != nullptr && strcmp(duck, "0") == 0);
        g_rt.nav_audio_port_explicit = (nav_port_env != nullptr && nav_port_env[0] != '\0');
        g_rt.nav_audio_port = parse_port_env(nav_port_env, (uint16_t)SC_NAV_CHIME_DEFAULT_PORT);
        if (alsa_dev != nullptr && alsa_dev[0] != '\0') {
            snprintf(g_rt.chime_alsa_device, sizeof(g_rt.chime_alsa_device), "%s", alsa_dev);
        } else {
            snprintf(
                g_rt.chime_alsa_device,
                sizeof(g_rt.chime_alsa_device),
                "%s",
                SC_NAV_CHIME_DEFAULT_ALSA_DEVICE);
        }
    }
}

extern "C" void _ZN16MapMarkerManager4drawER8QPainter(void *marker_mgr, void *painter)
{
    typedef void (*OrigFn)(void *, void *);
    static OrigFn s_orig = nullptr;
    if (s_orig == nullptr) {
        s_orig = (OrigFn)dlsym(RTLD_NEXT, "_ZN16MapMarkerManager4drawER8QPainter");
    }

    /* Draw camera pins BEFORE MapMarkerManager::draw so CarMarkerView (red vehicle arrow),
     * guidance dots, and UI cards render naturally ON TOP of camera pins. */
    if (!g_rt.disabled && g_rt.in_qtcar && g_rt.init_done && g_rt.syms.syms_ok) {
        draw_pins_on_map(marker_mgr, painter);
    }

    if (s_orig != nullptr) {
        s_orig(marker_mgr, painter);
    }
}

static bool extract_coord_elem(const uint8_t *elem, int32_t *out_lat_e6, int32_t *out_lon_e6)
{
    double lat = 0.0;
    double lon = 0.0;

    if (elem == nullptr) {
        return false;
    }
    memcpy(&lat, elem + 8, sizeof(double));
    memcpy(&lon, elem + 16, sizeof(double));
    if (!isfinite(lat) || !isfinite(lon) ||
        lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0 ||
        (lat == 0.0 && lon == 0.0)) {
        return false;
    }
    *out_lat_e6 = (int32_t)llround(lat * 1000000.0);
    *out_lon_e6 = (int32_t)llround(lon * 1000000.0);
    return true;
}

static size_t extract_qlist_coords_bounded(
    const void *geo_points,
    ScRouteCoordE6 *out_pts,
    size_t max_pts)
{
    const uint8_t *d;
    int32_t begin = 0;
    int32_t end = 0;
    size_t raw_count;
    void *const *array;
    size_t valid_total = 0u;
    int32_t prev_lat = 0;
    int32_t prev_lon = 0;
    bool has_prev = false;
    size_t i;

    if (geo_points == nullptr || out_pts == nullptr || max_pts < 2u) {
        return 0u;
    }

    d = *(const uint8_t *const *)geo_points;
    if (d == nullptr) {
        return 0u;
    }

    memcpy(&begin, d + 8, sizeof(begin));
    memcpy(&end, d + 12, sizeof(end));
    if (begin < 0 || end < begin) {
        return 0u;
    }

    raw_count = (size_t)(end - begin);
    if (raw_count < 2u || raw_count > 65536u) {
        return 0u;
    }

    array = (void *const *)(d + 20);
    for (i = 0u; i < raw_count; ++i) {
        int32_t lat_e6 = 0;
        int32_t lon_e6 = 0;
        if (!extract_coord_elem((const uint8_t *)array[(size_t)begin + i], &lat_e6, &lon_e6)) {
            continue;
        }
        if (has_prev && lat_e6 == prev_lat && lon_e6 == prev_lon) {
            continue;
        }
        prev_lat = lat_e6;
        prev_lon = lon_e6;
        has_prev = true;
        valid_total++;
    }

    if (valid_total < 2u) {
        return 0u;
    }

    {
        size_t v_idx = 0u;
        size_t k = 0u;
        size_t target_v = 0u;
        size_t out_n = 0u;
        bool decimate = (valid_total > max_pts);
        has_prev = false;

        for (i = 0u; i < raw_count; ++i) {
            int32_t lat_e6 = 0;
            int32_t lon_e6 = 0;
            if (!extract_coord_elem((const uint8_t *)array[(size_t)begin + i], &lat_e6, &lon_e6)) {
                continue;
            }
            if (has_prev && lat_e6 == prev_lat && lon_e6 == prev_lon) {
                continue;
            }
            prev_lat = lat_e6;
            prev_lon = lon_e6;
            has_prev = true;

            if (!decimate) {
                if (out_n < max_pts) {
                    out_pts[out_n].lat_e6 = lat_e6;
                    out_pts[out_n].lon_e6 = lon_e6;
                    out_n++;
                }
            } else if (v_idx == target_v && out_n < max_pts) {
                out_pts[out_n].lat_e6 = lat_e6;
                out_pts[out_n].lon_e6 = lon_e6;
                out_n++;
                k++;
                if (k < max_pts) {
                    target_v = (k == max_pts - 1u)
                        ? (valid_total - 1u)
                        : (size_t)(((uint64_t)k * (uint64_t)(valid_total - 1u)) /
                                   (uint64_t)(max_pts - 1u));
                } else {
                    target_v = valid_total;
                }
            }
            v_idx++;
        }
        return (out_n >= 2u) ? out_n : 0u;
    }
}

extern "C" void _ZN10NativeMaps14RouteLineModel12setRouteLineEiiRK5QListI18LocationCoordinateEb(
    void *self,
    int trip_seg,
    int route_id,
    const void *geo_points,
    bool is_completed)
{
    typedef void (*OrigFn)(void *, int, int, const void *, bool);
    static OrigFn s_orig = nullptr;
    static ScRouteCoordE6 s_seg_scratch[SC_ROUTE_SEG_MAX_PTS];
    if (s_orig == nullptr) {
        s_orig = (OrigFn)dlsym(
            RTLD_NEXT, "_ZN10NativeMaps14RouteLineModel12setRouteLineEiiRK5QListI18LocationCoordinateEb");
    }

    if (!g_rt.disabled && g_rt.in_qtcar && trip_seg >= 0 && (size_t)trip_seg < SC_CID_MAX_ROUTE_SEGS) {
        pthread_mutex_lock(&g_route_mtx);
        size_t extracted = extract_qlist_coords_bounded(
            geo_points, s_seg_scratch, SC_ROUTE_SEG_MAX_PTS);
        if (extracted >= 2u) {
            sc_route_buf_set_segment(&g_route_buf, trip_seg, s_seg_scratch, extracted);
        } else {
            sc_route_buf_set_segment(&g_route_buf, trip_seg, nullptr, 0u);
        }
        g_rt.route_line_active = (g_route_buf.merged.count >= 2u);
        pthread_mutex_unlock(&g_route_mtx);
    }

    if (s_orig != nullptr) {
        s_orig(self, trip_seg, route_id, geo_points, is_completed);
    }
}

extern "C" void _ZN10NativeMaps14RouteLineModel9clearDataEv(void *self)
{
    typedef void (*OrigFn)(void *);
    static OrigFn s_orig = nullptr;
    if (s_orig == nullptr) {
        s_orig = (OrigFn)dlsym(RTLD_NEXT, "_ZN10NativeMaps14RouteLineModel9clearDataEv");
    }

    if (!g_rt.disabled && g_rt.in_qtcar) {
        pthread_mutex_lock(&g_route_mtx);
        sc_route_buf_clear(&g_route_buf);
        g_rt.route_line_active = false;
        pthread_mutex_unlock(&g_route_mtx);
    }

    if (s_orig != nullptr) {
        s_orig(self);
    }
}

extern "C" void *_ZN13CenterDisplay6createEii(int w, int h)
{
    typedef void *(*OrigFn)(int, int);
    typedef void (*QObjCtorFn)(void *, void *);
    typedef void (*SingleShotFn)(int, void *, const char *);

    OrigFn orig = (OrigFn)dlsym(RTLD_NEXT, "_ZN13CenterDisplay6createEii");
    void *cd;

    if (orig == nullptr) {
        fprintf(stderr, "[speedcam_cid] FATAL: dlsym(RTLD_NEXT, _ZN13CenterDisplay6createEii) failed\n");
        return nullptr;
    }

    /* Resolve QtCar symbols before orig() so updateMapTransform during CenterDisplay::create()
     * can capture the initial stationary MapTransform immediately. */
    if (!g_rt.disabled && !g_rt.syms.syms_ok) {
        if (!qtcar_syms_resolve(&g_rt.syms)) {
            g_rt.fatal_logged = true;
        }
    }

    cd = orig(w, h);
    g_rt.center_display = cd;

    if (!g_rt.disabled && !g_rt.init_scheduled && cd != nullptr) {
        QObjCtorFn qobj_ctor = (QObjCtorFn)dlsym(RTLD_DEFAULT, "_ZN7QObjectC1EPS_");
        SingleShotFn single_shot = (SingleShotFn)dlsym(RTLD_DEFAULT, "_ZN6QTimer10singleShotEiP7QObjectPKc");
        if (qobj_ctor != nullptr && single_shot != nullptr &&
            sc_init_slot_object(&g_rt.init_slot, qobj_ctor, on_qt_init, nullptr)) {
            g_rt.init_scheduled = true;
            single_shot(0, &g_rt.init_slot, "1onTriggered()");
        } else if (!g_rt.fatal_logged) {
            g_rt.fatal_logged = true;
            fprintf(stderr, "[speedcam_cid] FATAL: Qt4 QTimer/QObject init symbols missing — failing closed\n");
        }
    }
    return cd;
}

extern "C" void _ZN10NativeMaps13NativeMapView18updateMapTransformERKNS_12MapTransformEb(
    void *self,
    const void *map_transform_ref,
    bool animated)
{
    typedef void (*OrigFn)(void *, const void *, bool);
    static OrigFn s_orig = nullptr;
    if (s_orig == nullptr) {
        s_orig = (OrigFn)dlsym(
            RTLD_NEXT, "_ZN10NativeMaps13NativeMapView18updateMapTransformERKNS_12MapTransformEb");
    }

    if (s_orig != nullptr) {
        s_orig(self, map_transform_ref, animated);
    }

    if (g_rt.disabled || !g_rt.syms.syms_ok || map_transform_ref == nullptr) {
        return;
    }

    if (g_rt.native_map_view == nullptr && self != nullptr) {
        g_rt.native_map_view = self;
    }

    if (self == g_rt.native_map_view) {
        /* Skip unused 328-byte MapTransform copy/assign on every pan/zoom frame;
         * live pin rendering uses MapTransform passed directly inside MapMarkerManager::draw(). */
        g_rt.has_map_transform = true;
    }
}
