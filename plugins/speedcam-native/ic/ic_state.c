#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "ic_state.h"

#include "embedded_ic_assets.h"
#include "../core/speedcam_engine.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void ic_rx_init(IcRxState *st) {
    if (st == NULL) {
        return;
    }
    memset(st, 0, sizeof(*st));
}

void ic_pins_rx_init(IcPinsRxState *st) {
    if (st == NULL) {
        return;
    }
    memset(st, 0, sizeof(*st));
}

static bool is_duplicate_or_stale_seq(uint32_t last_seq, uint32_t new_seq) {
    uint32_t diff;
    if (new_seq == last_seq) {
        return true;
    }
    diff = last_seq - new_seq;
    /* Within a small window below last_seq => out-of-order UDP packet.
     * Large jumps (e.g. CID restart resetting seq=1) are accepted. */
    if (diff > 0u && diff < 1024u) {
        return true;
    }
    return false;
}

static bool is_live_duplicate_seq(
    bool has_packet,
    bool expired,
    uint32_t pkt_ttl_ms,
    uint64_t last_rx_ms,
    uint32_t last_seq,
    uint64_t now_ms,
    uint32_t new_seq) {
    uint32_t ttl;
    if (!has_packet || expired) {
        return false;
    }
    ttl = (pkt_ttl_ms != 0u) ? pkt_ttl_ms : TSIC_DEFAULT_TTL_MS;
    return !tsic_is_expired(now_ms, last_rx_ms, ttl) &&
           is_duplicate_or_stale_seq(last_seq, new_seq);
}

static bool is_ttl_expired(
    bool has_packet,
    bool expired,
    uint32_t pkt_ttl_ms,
    uint64_t last_rx_ms,
    uint64_t now_ms) {
    uint32_t ttl;
    if (!has_packet || expired) {
        return false;
    }
    ttl = (pkt_ttl_ms != 0u) ? pkt_ttl_ms : TSIC_DEFAULT_TTL_MS;
    return tsic_is_expired(now_ms, last_rx_ms, ttl);
}

bool ic_rx_ingest(IcRxState *st, const uint8_t *buf, size_t len, uint64_t now_ms) {
    TsicPacket decoded;
    if (st == NULL || buf == NULL) {
        return false;
    }
    if (tsic_decode(buf, len, &decoded) != 0) {
        st->packets_dropped++;
        return false;
    }
    if (is_live_duplicate_seq(
            st->has_packet, st->expired, st->pkt.ttl_ms,
            st->last_rx_ms, st->last_seq, now_ms, decoded.seq)) {
        st->packets_dropped++;
        return false;
    }

    st->pkt = decoded;
    st->has_packet = true;
    st->expired = false;
    st->last_seq = decoded.seq;
    st->last_rx_ms = now_ms;
    st->packets_accepted++;
    return true;
}

bool ic_rx_check_expiry(IcRxState *st, uint64_t now_ms) {
    if (st == NULL ||
        !is_ttl_expired(st->has_packet, st->expired, st->pkt.ttl_ms, st->last_rx_ms, now_ms)) {
        return false;
    }
    st->has_packet = false;
    st->expired = true;
    memset(&st->pkt, 0, sizeof(st->pkt));
    st->ttl_expiries++;
    return true;
}

bool ic_pins_rx_ingest(IcPinsRxState *st, const uint8_t *buf, size_t len, uint64_t now_ms) {
    TsipPacket decoded;
    if (st == NULL || buf == NULL) {
        return false;
    }
    if (tsip_decode(buf, len, &decoded) != 0) {
        st->packets_dropped++;
        return false;
    }
    if (is_live_duplicate_seq(
            st->has_packet, st->expired, st->pkt.ttl_ms,
            st->last_rx_ms, st->last_seq, now_ms, decoded.seq)) {
        st->packets_dropped++;
        return false;
    }

    st->pkt = decoded;
    st->has_packet = true;
    st->expired = false;
    st->last_seq = decoded.seq;
    st->last_rx_ms = now_ms;
    st->packets_accepted++;
    return true;
}

bool ic_pins_rx_check_expiry(IcPinsRxState *st, uint64_t now_ms) {
    if (st == NULL ||
        !is_ttl_expired(st->has_packet, st->expired, st->pkt.ttl_ms, st->last_rx_ms, now_ms)) {
        return false;
    }
    st->has_packet = false;
    st->expired = true;
    memset(&st->pkt, 0, sizeof(st->pkt));
    st->ttl_expiries++;
    return true;
}

IcAnimAction ic_anim_set_want_visible(IcAnimState *anim, bool want_visible) {
    if (anim == NULL) {
        return IC_ANIM_ACT_NONE;
    }
    if (want_visible) {
        if (anim->phase == IC_ANIM_EXPANDED) {
            return IC_ANIM_ACT_NONE;
        }
        /* Re-entering a zone mid-collapse cancels the pending hide and expands again. */
        anim->phase = IC_ANIM_EXPANDED;
        return IC_ANIM_ACT_EXPAND;
    }
    if (anim->phase == IC_ANIM_EXPANDED) {
        anim->phase = IC_ANIM_COLLAPSING;
        return IC_ANIM_ACT_COLLAPSE;
    }
    return IC_ANIM_ACT_NONE;
}

IcAnimAction ic_anim_on_collapse_timer(IcAnimState *anim) {
    if (anim == NULL) {
        return IC_ANIM_ACT_NONE;
    }
    if (anim->phase == IC_ANIM_COLLAPSING) {
        anim->phase = IC_ANIM_HIDDEN;
        return IC_ANIM_ACT_HIDE_NOW;
    }
    return IC_ANIM_ACT_NONE;
}

static IcThemeMode theme_from_flags(uint16_t flags) {
    if ((flags & TSIC_FLAG_DARK_DAY) != 0u) {
        return IC_THEME_DARK_DAY;
    }
    if ((flags & TSIC_FLAG_NIGHT_MODE) != 0u) {
        return IC_THEME_NIGHT;
    }
    return IC_THEME_DAY;
}

IcThemeMode ic_pin_theme_from_flags(uint8_t tsip_flags) {
    if ((tsip_flags & TSIP_FLAG_NIGHT_MODE) != 0u &&
        (tsip_flags & TSIP_FLAG_DARK_DAY) == 0u) {
        return IC_THEME_NIGHT;
    }
    return IC_THEME_DAY;
}

static void colors_for_theme(
    IcThemeMode theme,
    uint32_t *primary_out,
    uint32_t *secondary_out) {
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

static IcIconKind icon_from_packet(const TsicPacket *pkt, bool allow_approach_alert) {
    if (allow_approach_alert && (pkt->flags & TSIC_FLAG_APPROACH_ACTIVE) != 0u) {
        switch (pkt->approach_state) {
            case TSIC_STATE_RED_LIGHT_SPEED_CAM:
                return IC_ICON_RED_LIGHT_CAMERA;
            case TSIC_STATE_DANGEROUS_ZONE_BEGIN:
            case TSIC_STATE_DANGEROUS_ZONE_END:
                return IC_ICON_DANGER_ZONE;
            case TSIC_STATE_AVERAGE_SPEED_ZONE_BEGIN:
            case TSIC_STATE_AVERAGE_SPEED_ZONE_END:
                return IC_ICON_AVERAGE_SPEED_CAMERA;
            case TSIC_STATE_MOBILE_SPEED_CAM_ZONE_BEGIN:
            case TSIC_STATE_MOBILE_SPEED_CAM_ZONE_END:
                return IC_ICON_MOBILE_SPEED_CAMERA;
            case TSIC_STATE_FIXED_SPEED_CAM:
            case TSIC_STATE_VARIABLE_SPEED_CAM:
                return IC_ICON_SPEED_CAMERA;
            default:
                break;
        }
    }
    if ((pkt->flags & TSIC_FLAG_ZONE_ACTIVE) != 0u) {
        return IC_ICON_AVERAGE_SPEED_CAMERA;
    }
    return IC_ICON_NONE;
}

static const char *approach_title_from_icon(IcIconKind icon) {
    switch (icon) {
        case IC_ICON_RED_LIGHT_CAMERA:
            return "Red Light";
        case IC_ICON_DANGER_ZONE:
            return "Danger";
        case IC_ICON_AVERAGE_SPEED_CAMERA:
            return "Avg Zone";
        case IC_ICON_MOBILE_SPEED_CAMERA:
            return "Mobile";
        case IC_ICON_SPEED_CAMERA:
        default:
            return "Camera";
    }
}

void ic_build_ui_target_ex(
    const IcRxState *st,
    float layout_scale,
    bool is_rhd,
    bool nested_in_sign_view,
    bool allow_approach_alert,
    bool apply_scale,
    IcUiTarget *out) {
    ScIcLayout lay;
    float s;

    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));

    s = (isfinite(layout_scale) && layout_scale >= 1.0f) ? layout_scale : 1.0f;
    if (nested_in_sign_view) {
        sc_compute_ic_nested_capsule_layout(apply_scale, s, &lay);
        out->nested_mode = true;
        out->rect = lay.capsule_rect;
        out->collapsed_h = (int32_t)lroundf((float)SC_IC_CAPSULE_COLLAPSED_H * lay.layout_scale);
    } else {
        float eff_scale = apply_scale ? s : 1.0f;
        int32_t screen_w = (int32_t)lroundf(1280.0f * eff_scale);
        int32_t screen_h = (int32_t)lroundf(480.0f * eff_scale);
        sc_compute_ic_layout(screen_w, screen_h, is_rhd, &lay);
        out->nested_mode = false;
        out->rect = lay.capsule_rect;
        out->collapsed_h = lay.capsule_rect.h;
    }

    out->theme = IC_THEME_DAY;
    colors_for_theme(out->theme, &out->primary_color_argb, &out->secondary_color_argb);
    out->avg_color_argb = out->primary_color_argb;

    if (st == NULL || !st->has_packet || st->expired) {
        out->visible = false;
        return;
    }

    {
        const TsicPacket *pkt = &st->pkt;
        bool zone_active = (pkt->flags & TSIC_FLAG_ZONE_ACTIVE) != 0u;
        bool approach_active = (pkt->flags & TSIC_FLAG_APPROACH_ACTIVE) != 0u;
        bool show_approach = approach_active && allow_approach_alert;
        bool metric_dist = (pkt->flags & TSIC_FLAG_METRIC_DIST) != 0u;
        bool use_en_gb = (pkt->flags & TSIC_FLAG_EN_GB) != 0u;
        bool is_var = (pkt->flags & TSIC_FLAG_LIMIT_VARIABLE) != 0u;
        bool no_entry = (pkt->flags & TSIC_FLAG_NO_ENTRY_AVG) != 0u;
        bool overspeed = (pkt->flags & TSIC_FLAG_OVERSPEED) != 0u;

        if (!zone_active && !show_approach) {
            out->visible = false;
            return;
        }

        out->visible = true;
        out->theme = theme_from_flags(pkt->flags);
        colors_for_theme(out->theme, &out->primary_color_argb, &out->secondary_color_argb);
        out->avg_color_argb = overspeed ? IC_COLOR_OVERSPEED_RGB : out->primary_color_argb;
        out->icon = icon_from_packet(pkt, allow_approach_alert);

        if (zone_active) {
            uint8_t lim = (pkt->limit_mph <= 255u) ? (uint8_t)pkt->limit_mph : 255u;
            if (nested_in_sign_view) {
                /* Reserve nested capsule area below stock ClusterSpeedSign for avg speed & distance. */
                out->icon = IC_ICON_NONE;
            }
            snprintf(out->avg_title, sizeof(out->avg_title), "Average");
            sc_format_avg_speed(
                (double)pkt->avg_speed_x10_mph / 10.0,
                metric_dist,
                no_entry,
                out->avg_text,
                sizeof(out->avg_text));
            sc_format_limit(lim, is_var, out->limit_text, sizeof(out->limit_text));
            sc_format_remaining_loc(
                pkt->remaining_m,
                metric_dist,
                use_en_gb,
                out->dist_text,
                sizeof(out->dist_text),
                out->dist_title,
                sizeof(out->dist_title));
            snprintf(out->dist_title, sizeof(out->dist_title), "%s",
                     metric_dist ? "km Left" : "Miles Left");
        } else {
            out->avg_text[0] = '\0';
            snprintf(out->avg_title, sizeof(out->avg_title), "%s",
                     approach_title_from_icon(out->icon));
            sc_format_limit(pkt->approach_limit_mph, is_var, out->limit_text, sizeof(out->limit_text));
            sc_format_remaining_loc(
                (uint32_t)pkt->approach_dist_m,
                metric_dist,
                use_en_gb,
                out->dist_text,
                sizeof(out->dist_text),
                out->dist_title,
                sizeof(out->dist_title));
            snprintf(out->dist_title, sizeof(out->dist_title), "%s",
                     metric_dist ? "km Ahead" : "mi Ahead");
        }
    }
}

void ic_build_ui_target(const IcRxState *st, float layout_scale, bool is_rhd, IcUiTarget *out) {
    ic_build_ui_target_ex(st, layout_scale, is_rhd, false, false, true, out);
}

void ic_shadow_init(IcRenderShadow *shadow) {
    if (shadow == NULL) {
        return;
    }
    memset(shadow, 0, sizeof(*shadow));
}

static bool rect_equal(ScRect a, ScRect b) {
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

uint32_t ic_render_apply_delta(
    IcRenderShadow *shadow,
    const IcUiTarget *target,
    const IcRenderOps *ops,
    void *ctx) {
    uint32_t calls = 0u;
    bool first;

    if (shadow == NULL || target == NULL || ops == NULL) {
        return 0u;
    }

    first = !shadow->initialized;

    if (!target->visible) {
        if (first || shadow->last.visible) {
            if (ops->set_visible != NULL) {
                ops->set_visible(ctx, false);
                calls++;
            }
            shadow->last.visible = false;
            shadow->initialized = true;
        }
        shadow->setter_calls_total += calls;
        return calls;
    }

    {
        bool init_attrs = (first || !shadow->attrs_initialized);

        if (init_attrs || !rect_equal(shadow->last.rect, target->rect)) {
            if (ops->set_geometry != NULL) {
                ops->set_geometry(ctx, target->rect);
                calls++;
            }
            shadow->last.rect = target->rect;
        }

        {
            bool theme_changed = (init_attrs || shadow->last.theme != target->theme);
            if (theme_changed) {
                if (ops->set_theme != NULL) {
                    ops->set_theme(ctx, target->theme);
                    calls++;
                }
                shadow->last.theme = target->theme;
            }

            if (init_attrs || shadow->last.icon != target->icon || theme_changed) {
                if (ops->set_icon != NULL) {
                    ops->set_icon(ctx, target->icon, target->theme);
                    calls++;
                }
                shadow->last.icon = target->icon;
            }
        }

        if (init_attrs || strncmp(shadow->last.avg_title, target->avg_title, sizeof(target->avg_title)) != 0) {
            if (ops->set_avg_title != NULL) {
                ops->set_avg_title(ctx, target->avg_title);
                calls++;
            }
            snprintf(shadow->last.avg_title, sizeof(shadow->last.avg_title), "%s", target->avg_title);
        }

        if (init_attrs || strncmp(shadow->last.avg_text, target->avg_text, sizeof(target->avg_text)) != 0) {
            if (ops->set_avg_text != NULL) {
                ops->set_avg_text(ctx, target->avg_text);
                calls++;
            }
            snprintf(shadow->last.avg_text, sizeof(shadow->last.avg_text), "%s", target->avg_text);
        }

        if (init_attrs || shadow->last.avg_color_argb != target->avg_color_argb) {
            if (ops->set_avg_color != NULL) {
                ops->set_avg_color(ctx, target->avg_color_argb);
                calls++;
            }
            shadow->last.avg_color_argb = target->avg_color_argb;
        }

        if (init_attrs || strncmp(shadow->last.limit_text, target->limit_text, sizeof(target->limit_text)) != 0) {
            if (ops->set_limit_text != NULL) {
                ops->set_limit_text(ctx, target->limit_text);
                calls++;
            }
            snprintf(shadow->last.limit_text, sizeof(shadow->last.limit_text), "%s", target->limit_text);
        }

        if (init_attrs || strncmp(shadow->last.dist_text, target->dist_text, sizeof(target->dist_text)) != 0) {
            if (ops->set_dist_text != NULL) {
                ops->set_dist_text(ctx, target->dist_text);
                calls++;
            }
            snprintf(shadow->last.dist_text, sizeof(shadow->last.dist_text), "%s", target->dist_text);
        }

        if (init_attrs || strncmp(shadow->last.dist_title, target->dist_title, sizeof(target->dist_title)) != 0) {
            if (ops->set_dist_title != NULL) {
                ops->set_dist_title(ctx, target->dist_title);
                calls++;
            }
            snprintf(shadow->last.dist_title, sizeof(shadow->last.dist_title), "%s", target->dist_title);
        }

        if (init_attrs || !shadow->last.visible) {
            if (ops->set_visible != NULL) {
                ops->set_visible(ctx, true);
                calls++;
            }
            shadow->last.visible = true;
        }
    }

    shadow->initialized = true;
    shadow->attrs_initialized = true;
    shadow->setter_calls_total += calls;
    return calls;
}

bool ic_validate_healthy_path(const char *path) {
    size_t len;
    if (path == NULL || path[0] != '/') {
        return false;
    }
    len = strlen(path);
    if (strncmp(path, "/var", 4) == 0 && (path[4] == '\0' || path[4] == '/')) {
        return false;
    }
    if (strstr(path, "/var/") != NULL) {
        return false;
    }
    if (len >= 4u && strcmp(path + len - 4u, "/var") == 0) {
        return false;
    }
    return true;
}

static void set_err_msg(char *err_buf, size_t err_sz, const char *msg, int errnum) {
    if (err_buf == NULL || err_sz == 0u) {
        return;
    }
    if (errnum != 0) {
        snprintf(err_buf, err_sz, "%s: %s", msg, strerror(errnum));
    } else {
        snprintf(err_buf, err_sz, "%s", msg);
    }
}

static int write_all_fd(int fd, const uint8_t *data, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        off += (size_t)w;
    }
    return 0;
}

static int write_file_atomic_0644(
    const char *path,
    const uint8_t *data,
    size_t len,
    bool append_newline,
    char *err_buf,
    size_t err_sz) {
    char tmp_path[560];
    int n;
    int fd;

    n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld", path, (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
        errno = ENAMETOOLONG;
        set_err_msg(err_buf, err_sz, "temp path too long", errno);
        return -1;
    }

    fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) {
        set_err_msg(err_buf, err_sz, "open temp file failed", errno);
        return -1;
    }

    if (data != NULL && len > 0u) {
        if (write_all_fd(fd, data, len) != 0) {
            int saved = errno;
            close(fd);
            unlink(tmp_path);
            errno = saved;
            set_err_msg(err_buf, err_sz, "write temp file failed", errno);
            return -1;
        }
        if (append_newline && data[len - 1u] != (uint8_t)'\n') {
            const uint8_t nl = (uint8_t)'\n';
            if (write_all_fd(fd, &nl, 1u) != 0) {
                int saved = errno;
                close(fd);
                unlink(tmp_path);
                errno = saved;
                set_err_msg(err_buf, err_sz, "write newline failed", errno);
                return -1;
            }
        }
    }

    if (fchmod(fd, 0644) != 0) {
        int saved = errno;
        close(fd);
        unlink(tmp_path);
        errno = saved;
        set_err_msg(err_buf, err_sz, "fchmod 0644 failed", errno);
        return -1;
    }
    if (close(fd) != 0) {
        int saved = errno;
        unlink(tmp_path);
        errno = saved;
        set_err_msg(err_buf, err_sz, "close temp file failed", errno);
        return -1;
    }
    if (rename(tmp_path, path) != 0) {
        int saved = errno;
        unlink(tmp_path);
        errno = saved;
        set_err_msg(err_buf, err_sz, "rename temp file failed", errno);
        return -1;
    }
    return 0;
}

static int ensure_dir_tree(const char *dir_path, size_t lstat_from) {
    char buf[512];
    size_t len;
    size_t i;
    struct stat st;

    if (dir_path == NULL || dir_path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    len = strlen(dir_path);
    if (len >= sizeof(buf)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(buf, dir_path, len + 1u);
    while (len > 1u && buf[len - 1u] == '/') {
        buf[--len] = '\0';
    }

    for (i = 1u; i < len; ++i) {
        if (buf[i] == '/') {
            if (buf[i - 1u] == '/') {
                continue;
            }
            buf[i] = '\0';
            if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
                return -1;
            }
            if (i >= lstat_from) {
                if (lstat(buf, &st) != 0 || !S_ISDIR(st.st_mode)) {
                    errno = ENOTDIR;
                    return -1;
                }
            }
            buf[i] = '/';
        }
    }

    if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    if (lstat(buf, &st) != 0 || !S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    return 0;
}

int ic_write_healthy_atomic(const char *path, const char *status_line) {
    const uint8_t *data = NULL;
    size_t len = 0u;
    bool append_nl = false;

    if (!ic_validate_healthy_path(path)) {
        errno = EACCES;
        return -1;
    }
    if (status_line != NULL && status_line[0] != '\0') {
        data = (const uint8_t *)status_line;
        len = strlen(status_line);
        append_nl = true;
    }
    return write_file_atomic_0644(path, data, len, append_nl, NULL, 0u);
}

int ic_materialize_assets(const char *asset_dir, char *err_buf, size_t err_sz) {
    char base_dir[384];
    size_t base_len;
    size_t i;

    if (err_buf != NULL && err_sz > 0u) {
        err_buf[0] = '\0';
    }
    if (!ic_validate_healthy_path(asset_dir) || asset_dir[0] != '/' ||
        strstr(asset_dir, "..") != NULL) {
        errno = EACCES;
        set_err_msg(err_buf, err_sz, "invalid, relative, or /var asset_dir", 0);
        return -1;
    }
    base_len = strlen(asset_dir);
    if (base_len >= sizeof(base_dir)) {
        errno = ENAMETOOLONG;
        set_err_msg(err_buf, err_sz, "asset_dir path too long", errno);
        return -1;
    }
    memcpy(base_dir, asset_dir, base_len + 1u);
    while (base_len > 1u && base_dir[base_len - 1u] == '/') {
        base_dir[--base_len] = '\0';
    }
    if (base_dir[0] == '\0' || strcmp(base_dir, "/") == 0) {
        errno = EINVAL;
        set_err_msg(err_buf, err_sz, "refusing root asset_dir", 0);
        return -1;
    }

    {
        size_t lstat_from = (strncmp(base_dir, "/tmp/", 5) == 0) ? 5u : base_len;
        if (ensure_dir_tree(base_dir, lstat_from) != 0) {
            set_err_msg(err_buf, err_sz, "failed to create asset_dir", errno);
            return -1;
        }

        for (i = 0u; i < SC_IC_ASSET_COUNT; ++i) {
            const ScIcEmbeddedAsset *asset = &sc_ic_embedded_assets[i];
            char dst_path[512];
            char parent_dir[512];
            char *slash;
            int n;

            if (asset->rel_path == NULL || asset->data == NULL || asset->size == 0u) {
                errno = EINVAL;
                set_err_msg(err_buf, err_sz, "invalid embedded asset entry", 0);
                return -1;
            }
            n = snprintf(dst_path, sizeof(dst_path), "%s/%s", base_dir, asset->rel_path);
            if (n <= 0 || (size_t)n >= sizeof(dst_path)) {
                errno = ENAMETOOLONG;
                set_err_msg(err_buf, err_sz, "asset destination path too long", errno);
                return -1;
            }

            memcpy(parent_dir, dst_path, (size_t)n + 1u);
            slash = strrchr(parent_dir, '/');
            if (slash != NULL) {
                *slash = '\0';
                if (ensure_dir_tree(parent_dir, lstat_from) != 0) {
                    set_err_msg(err_buf, err_sz, "failed to create asset subdirectory", errno);
                    return -1;
                }
            }

            if (write_file_atomic_0644(
                    dst_path, asset->data, asset->size, false, err_buf, err_sz) != 0) {
                return -1;
            }
        }
    }

    return 0;
}

int ic_marker_asset_index(uint8_t cam_type, IcThemeMode theme) {
    int theme_idx;
    int icon_offset;

    switch (theme) {
        case IC_THEME_NIGHT:
            theme_idx = 1;
            break;
        case IC_THEME_DARK_DAY:
            theme_idx = 2;
            break;
        case IC_THEME_DAY:
        default:
            theme_idx = 0;
            break;
    }

    if (cam_type == (uint8_t)TCDB_CAM_RED_LIGHT ||
        cam_type == (uint8_t)TCDB_CAM_RED_LIGHT_SPEED) {
        icon_offset = 1;
    } else if (cam_type >= (uint8_t)TCDB_CAM_DANGER_ZONE &&
               cam_type <= (uint8_t)TCDB_CAM_DANGER_ZONE_END) {
        icon_offset = 2;
    } else if ((cam_type >= (uint8_t)TCDB_CAM_AVERAGE_SPEED_ENTRY &&
                cam_type <= (uint8_t)TCDB_CAM_AVERAGE_SPEED_EXIT) ||
               cam_type == (uint8_t)TCDB_CAM_AVERAGE_SPEED_ZONE) {
        icon_offset = 3;
    } else if (cam_type >= (uint8_t)TCDB_CAM_MOBILE_SPEED &&
               cam_type <= (uint8_t)TCDB_CAM_MOBILE_ZONE_END) {
        icon_offset = 4;
    } else {
        icon_offset = 0;
    }

    return 13 + theme_idx * 5 + icon_offset;
}
