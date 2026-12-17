#include "render_shadow.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void safe_copy(char *dst, size_t dst_sz, const char *src)
{
    size_t n;
    if (dst == NULL || dst_sz == 0u) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    n = strlen(src);
    if (n >= dst_sz) {
        n = dst_sz - 1u;
    }
    if (n > 0u) {
        memcpy(dst, src, n);
    }
    dst[n] = '\0';
}

static bool pin_geom_valid(float x, float y)
{
    if (!isfinite(x) || !isfinite(y)) {
        return false;
    }
    if (x < -80.0f || x > (float)(SC_CID_WIDTH + 80)) {
        return false;
    }
    if (y < -80.0f || y > (float)(SC_CID_HEIGHT + 80)) {
        return false;
    }
    return true;
}

void sc_cid_shadow_init(ScCidRenderShadow *shadow)
{
    size_t i;
    if (shadow == NULL) {
        return;
    }
    memset(shadow, 0, sizeof(*shadow));
    shadow->initialized = true;
    for (i = 0; i < SC_CID_PIN_POOL_SIZE; ++i) {
        shadow->pins[i].theme = SC_ASSET_THEME_DAY;
        shadow->pins[i].icon = SC_ASSET_ICON_SPEED_CAMERA;
        shadow->pins[i].x = -1;
        shadow->pins[i].y = -1;
    }
    shadow->banner.theme = SC_ASSET_THEME_DAY;
    shadow->banner.icon_theme = SC_ASSET_THEME_DAY;
    shadow->banner.icon = SC_ASSET_ICON_SPEED_CAMERA;
    shadow->banner.x = -1;
    shadow->banner.y = -1;
    shadow->capsule.theme = SC_ASSET_THEME_DAY;
    shadow->capsule.x = -1;
    shadow->capsule.y = -1;
}

void sc_cid_build_desired_cfg(
    const ScEngineOutput *eng_out,
    const ScTelemetryInput *tel_in,
    const ScCidLayout *layout,
    const ScCidProjectedPin *projected_pins,
    size_t projected_count,
    const ScConfig *cfg,
    ScCidRenderDesired *out_desired)
{
    ScConfig local_cfg;
    const ScConfig *eff_cfg;
    ScAssetTheme theme;
    bool night_mode;
    bool active_nav;
    size_t pin_cap;
    size_t in_count;
    ScScreenPinIn sp_in[SC_CID_PIN_POOL_SIZE];
    bool sp_keep[SC_CID_PIN_POOL_SIZE];
    size_t sp_map[SC_CID_PIN_POOL_SIZE];
    size_t sp_n = 0;
    size_t slot = 0;
    size_t i;

    if (out_desired == NULL) {
        return;
    }
    memset(out_desired, 0, sizeof(*out_desired));
    if (eng_out == NULL || tel_in == NULL || layout == NULL) {
        return;
    }
    if (cfg != NULL) {
        eff_cfg = cfg;
    } else {
        sc_config_default(&local_cfg);
        eff_cfg = &local_cfg;
    }

    night_mode = tel_in->night_mode;
    theme = sc_asset_theme_from_flags(night_mode ? 1 : 0, tel_in->dark_day ? 1 : 0);
    active_nav = (tel_in->nav_active_route_status == 2u);
    if (active_nav) {
        pin_cap = SC_PIN_CAP_ACTIVE_NAV;
    } else if (!eff_cfg->free_drive_enabled) {
        pin_cap = 0u;
    } else if (tel_in->shift_state == SC_SHIFT_PARK) {
        pin_cap = SC_PIN_CAP_PARKED;
    } else {
        pin_cap = SC_PIN_CAP_FREE_DRIVE;
    }
    if (pin_cap > SC_CID_PIN_POOL_SIZE) {
        pin_cap = SC_CID_PIN_POOL_SIZE;
    }

    /* 1. Map Pins: screen-space Manhattan de-overlap (35 px) + post-cull cap (10 nav / 16 free / 32 parked) */
    in_count = eng_out->pin_count;
    if (in_count > projected_count) {
        in_count = projected_count;
    }
    if (in_count > SC_CID_PIN_POOL_SIZE) {
        in_count = SC_CID_PIN_POOL_SIZE;
    }

    if (projected_pins != NULL && pin_cap > 0u) {
        for (i = 0; i < in_count; ++i) {
            if (!projected_pins[i].valid ||
                !pin_geom_valid(projected_pins[i].screen_x, projected_pins[i].screen_y)) {
                continue;
            }
            sp_in[sp_n].x = projected_pins[i].screen_x;
            sp_in[sp_n].y = projected_pins[i].screen_y;
            sp_in[sp_n].priority = (uint8_t)((eng_out->pins[i].cam_type == TCDB_CAM_RED_LIGHT ||
                                              eng_out->pins[i].cam_type == TCDB_CAM_RED_LIGHT_SPEED)
                                                 ? 2u
                                                 : 1u);
            sp_map[sp_n] = i;
            sp_keep[sp_n] = false;
            sp_n++;
        }
    }

    if (sp_n > 0u && pin_cap > 0u) {
        (void)sc_deoverlap_screen_pins(sp_in, sp_n, SC_CID_PIN_MIN_DIST_PX, sp_keep);
        for (i = 0; i < sp_n && slot < pin_cap; ++i) {
            size_t src_idx;
            if (!sp_keep[i]) {
                continue;
            }
            src_idx = sp_map[i];
            out_desired->pins[slot].visible = true;
            out_desired->pins[slot].theme = theme;
            out_desired->pins[slot].icon = sc_asset_icon_from_cam_type(eng_out->pins[src_idx].cam_type);
            out_desired->pins[slot].x = (int32_t)lroundf(sp_in[i].x) - SC_CID_PIN_HALF_SIZE;
            out_desired->pins[slot].y = (int32_t)lroundf(sp_in[i].y) - SC_CID_PIN_HALF_SIZE;
            slot++;
        }
    }

    /* 2. Approach Banner (active-nav + free-drive) */
    if (eng_out->banner_visible && eng_out->approach_active) {
        out_desired->banner.visible = true;
        out_desired->banner.x = layout->banner_rect.x;
        out_desired->banner.y = layout->banner_rect.y;
        out_desired->banner.w = layout->banner_rect.w;
        out_desired->banner.h = layout->banner_rect.h;
        out_desired->banner.night_mode = night_mode;
        out_desired->banner.theme = theme;
        out_desired->banner.icon_theme = theme;
        out_desired->banner.icon = sc_asset_icon_from_tsic_state(eng_out->approach_state);
        safe_copy(out_desired->banner.text, sizeof(out_desired->banner.text), eng_out->banner_text);
    }

    /* 3. Average-Speed Capsule (70x220, disabled by default on CID unless cid_capsule_fallback) */
    if (eng_out->zone_active && eff_cfg->cid_capsule_fallback) {
        char limit_buf[12];
        char avg_buf[12];
        char rem_val[16];
        char rem_title[24];
        bool is_var = (eng_out->current_limit_mph == 0u);

        sc_format_limit(eng_out->current_limit_mph, is_var, limit_buf, sizeof(limit_buf));
        sc_format_avg_speed(
            eng_out->avg_speed_mph,
            tel_in->metric_dist,
            eng_out->no_entry_avg,
            avg_buf,
            sizeof(avg_buf));
        sc_format_remaining_loc(
            eng_out->remaining_m,
            tel_in->metric_dist,
            tel_in->use_en_gb,
            rem_val,
            sizeof(rem_val),
            rem_title,
            sizeof(rem_title));

        out_desired->capsule.visible = true;
        out_desired->capsule.x = layout->capsule_rect.x;
        out_desired->capsule.y = layout->capsule_rect.y;
        out_desired->capsule.w = layout->capsule_rect.w;
        out_desired->capsule.h = layout->capsule_rect.h;
        out_desired->capsule.theme = theme;
        out_desired->capsule.overspeed = eng_out->overspeed;
        safe_copy(out_desired->capsule.limit_text, sizeof(out_desired->capsule.limit_text), limit_buf);
        safe_copy(out_desired->capsule.avg_text, sizeof(out_desired->capsule.avg_text), avg_buf);
        safe_copy(out_desired->capsule.rem_val, sizeof(out_desired->capsule.rem_val), rem_val);
        safe_copy(out_desired->capsule.rem_title, sizeof(out_desired->capsule.rem_title), rem_title);
    }
}

void sc_cid_build_desired(
    const ScEngineOutput *eng_out,
    const ScTelemetryInput *tel_in,
    const ScCidLayout *layout,
    const ScCidProjectedPin *projected_pins,
    size_t projected_count,
    ScCidRenderDesired *out_desired)
{
    ScConfig def_cfg;
    sc_config_default(&def_cfg);
    sc_cid_build_desired_cfg(
        eng_out, tel_in, layout, projected_pins, projected_count, &def_cfg, out_desired);
}

uint32_t sc_cid_shadow_apply(
    ScCidRenderShadow *shadow,
    const ScCidRenderDesired *desired,
    const ScCidUiOps *ops,
    void *ctx)
{
    uint32_t calls = 0;
    size_t i;

    if (shadow == NULL || desired == NULL || ops == NULL) {
        return 0u;
    }
    if (!shadow->initialized) {
        sc_cid_shadow_init(shadow);
    }

    shadow->ticks_total++;

    /* Pins */
    for (i = 0; i < SC_CID_PIN_POOL_SIZE; ++i) {
        const ScCidPinState *want = &desired->pins[i];
        ScCidPinState *have = &shadow->pins[i];

        if (!want->visible) {
            if (have->visible) {
                if (ops->set_pin_visible != NULL) {
                    ops->set_pin_visible(ctx, i, false);
                    calls++;
                }
                have->visible = false;
            }
            continue;
        }

        if (!have->pixmap_set || have->theme != want->theme || have->icon != want->icon) {
            if (ops->set_pin_pixmap != NULL) {
                ops->set_pin_pixmap(ctx, i, want->theme, want->icon);
                calls++;
            }
            have->theme = want->theme;
            have->icon = want->icon;
            have->pixmap_set = true;
        }
        if (have->x != want->x || have->y != want->y) {
            if (ops->set_pin_pos != NULL) {
                ops->set_pin_pos(ctx, i, want->x, want->y);
                calls++;
            }
            have->x = want->x;
            have->y = want->y;
        }
        if (!have->visible) {
            if (ops->set_pin_visible != NULL) {
                ops->set_pin_visible(ctx, i, true);
                calls++;
            }
            have->visible = true;
        }
    }

    /* Approach Banner */
    {
        const ScCidBannerState *want = &desired->banner;
        ScCidBannerState *have = &shadow->banner;

        if (!want->visible) {
            if (have->visible) {
                if (ops->set_banner_visible != NULL) {
                    ops->set_banner_visible(ctx, false);
                    calls++;
                }
                have->visible = false;
            }
        } else {
            if (have->x != want->x || have->y != want->y ||
                have->w != want->w || have->h != want->h) {
                if (ops->set_banner_geom != NULL) {
                    ops->set_banner_geom(ctx, want->x, want->y, want->w, want->h);
                    calls++;
                }
                have->x = want->x;
                have->y = want->y;
                have->w = want->w;
                have->h = want->h;
            }
            if (!have->theme_set || have->theme != want->theme) {
                if (ops->set_banner_theme != NULL) {
                    ops->set_banner_theme(ctx, want->theme);
                    calls++;
                }
                have->theme = want->theme;
                have->night_mode = want->night_mode;
                have->theme_set = true;
            }
            if (!have->icon_set || have->icon_theme != want->theme || have->icon != want->icon) {
                if (ops->set_banner_icon != NULL) {
                    ops->set_banner_icon(ctx, want->theme, want->icon);
                    calls++;
                }
                have->icon_theme = want->theme;
                have->icon = want->icon;
                have->icon_set = true;
            }
            if (strncmp(have->text, want->text, sizeof(have->text)) != 0) {
                if (ops->set_banner_text != NULL) {
                    ops->set_banner_text(ctx, want->text);
                    calls++;
                }
                safe_copy(have->text, sizeof(have->text), want->text);
            }
            if (!have->visible) {
                if (ops->set_banner_visible != NULL) {
                    ops->set_banner_visible(ctx, true);
                    calls++;
                }
                have->visible = true;
            }
        }
    }

    /* Average-Speed Capsule */
    {
        const ScCidCapsuleState *want = &desired->capsule;
        ScCidCapsuleState *have = &shadow->capsule;

        if (!want->visible) {
            if (have->visible) {
                if (ops->set_capsule_visible != NULL) {
                    ops->set_capsule_visible(ctx, false);
                    calls++;
                }
                have->visible = false;
            }
        } else {
            if (have->x != want->x || have->y != want->y ||
                have->w != want->w || have->h != want->h) {
                if (ops->set_capsule_geom != NULL) {
                    ops->set_capsule_geom(ctx, want->x, want->y, want->w, want->h);
                    calls++;
                }
                have->x = want->x;
                have->y = want->y;
                have->w = want->w;
                have->h = want->h;
            }
            if (!have->bg_set || have->theme != want->theme) {
                if (ops->set_capsule_bg != NULL) {
                    ops->set_capsule_bg(ctx, want->theme);
                    calls++;
                }
                have->theme = want->theme;
                have->bg_set = true;
            }
            if (strncmp(have->limit_text, want->limit_text, sizeof(have->limit_text)) != 0) {
                if (ops->set_capsule_limit != NULL) {
                    ops->set_capsule_limit(ctx, want->limit_text);
                    calls++;
                }
                safe_copy(have->limit_text, sizeof(have->limit_text), want->limit_text);
            }
            if (!have->avg_set || have->overspeed != want->overspeed ||
                strncmp(have->avg_text, want->avg_text, sizeof(have->avg_text)) != 0) {
                if (ops->set_capsule_avg != NULL) {
                    ops->set_capsule_avg(ctx, want->avg_text, want->overspeed);
                    calls++;
                }
                have->overspeed = want->overspeed;
                safe_copy(have->avg_text, sizeof(have->avg_text), want->avg_text);
                have->avg_set = true;
            }
            if (strncmp(have->rem_val, want->rem_val, sizeof(have->rem_val)) != 0 ||
                strncmp(have->rem_title, want->rem_title, sizeof(have->rem_title)) != 0) {
                if (ops->set_capsule_rem != NULL) {
                    ops->set_capsule_rem(ctx, want->rem_val, want->rem_title);
                    calls++;
                }
                safe_copy(have->rem_val, sizeof(have->rem_val), want->rem_val);
                safe_copy(have->rem_title, sizeof(have->rem_title), want->rem_title);
            }
            if (!have->visible) {
                if (ops->set_capsule_visible != NULL) {
                    ops->set_capsule_visible(ctx, true);
                    calls++;
                }
                have->visible = true;
            }
        }
    }

    shadow->setter_calls_total += calls;
    return calls;
}

uint8_t sc_cid_parse_tracking_mode(const char *val, uint8_t fallback)
{
    char *endptr = NULL;
    long v;

    if (val == NULL || val[0] == '\0') {
        return fallback;
    }
    if (strcmp(val, "NorthUp") == 0) {
        return 0u;
    }
    if (strcmp(val, "HeadingUp") == 0) {
        return 1u;
    }
    if (strcmp(val, "Overview") == 0) {
        return 2u;
    }
    if (strcmp(val, "TripOverview") == 0) {
        return 3u;
    }
    if (strcmp(val, "Guidance") == 0) {
        return 4u;
    }
    v = strtol(val, &endptr, 10);
    if (endptr != val && *endptr == '\0' && v >= 0l && v <= 255l) {
        return (uint8_t)v;
    }
    return fallback;
}

uint8_t sc_cid_parse_zoom_level(const char *val, uint8_t fallback)
{
    char *endptr = NULL;
    double d;

    if (val == NULL || val[0] == '\0') {
        return fallback;
    }
    d = strtod(val, &endptr);
    if (endptr == val || *endptr != '\0' || !isfinite(d) || d < 0.0) {
        return fallback;
    }
    if (d > 255.0) {
        return 255u;
    }
    return (uint8_t)floor(d);
}
