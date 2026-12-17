#include "speedcam_engine.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define DEG_TO_RAD (M_PI / 180.0)
#define EARTH_R_M  6371000.0
#define MPS_TO_MPH 2.2369362920544023
#define MPH_TO_MPS 0.44704

#define SC_MAX_QUERY_HITS 256u
#define SC_MAX_ROUTE_HITS 1024u

static double clamp_d(double v, double lo, double hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static uint64_t elapsed_ms_since(uint64_t now_ms, uint64_t since_ms)
{
    return (now_ms >= since_ms) ? (now_ms - since_ms) : 0u;
}

static double normalize_deg(double deg)
{
    double r = fmod(deg, 360.0);
    if (r < 0.0) {
        r += 360.0;
    }
    return r;
}

static double angle_diff_deg(double a, double b)
{
    double d = fabs(normalize_deg(a) - normalize_deg(b));
    if (d > 180.0) {
        d = 360.0 - d;
    }
    return d;
}

/* Converts (lat2, lon2) relative to (lat1, lon1) into (east_m, north_m). */
static void latlon_delta_m(double lat1, double lon1, double lat2, double lon2, double *east_m, double *north_m)
{
    double mean_lat = 0.5 * (lat1 + lat2) * DEG_TO_RAD;
    *east_m = (lon2 - lon1) * DEG_TO_RAD * cos(mean_lat) * EARTH_R_M;
    *north_m = (lat2 - lat1) * DEG_TO_RAD * EARTH_R_M;
}

static void gantry_frame_m(
    double veh_lat,
    double veh_lon,
    double veh_heading_deg,
    const TcdbCamRecord *cam,
    double *out_along_m,
    double *out_lateral_m,
    double *out_dist_m)
{
    double cam_lat = (double)cam->lat_e6 * 1e-6;
    double cam_lon = (double)cam->lon_e6 * 1e-6;
    double east_m, north_m;
    bool is_bidir = ((cam->flags & TCDB_FLAG_BIDIRECTIONAL) != 0u ||
                     cam->bearing_deg == TCDB_BEARING_BIDIR);
    double ref_deg = is_bidir ? veh_heading_deg : (double)cam->bearing_deg;
    double brg_rad = ref_deg * DEG_TO_RAD;
    double ux = sin(brg_rad);
    double uy = cos(brg_rad);

    latlon_delta_m(cam_lat, cam_lon, veh_lat, veh_lon, &east_m, &north_m);
    *out_along_m = east_m * ux + north_m * uy;
    *out_lateral_m = fabs(east_m * (-uy) + north_m * ux);
    *out_dist_m = hypot(east_m, north_m);
}

static bool cam_is_bidir(const TcdbCamRecord *cam)
{
    return (cam->flags & TCDB_FLAG_BIDIRECTIONAL) != 0u ||
           cam->bearing_deg == TCDB_BEARING_BIDIR ||
           cam->bearing_tol_deg >= 180u;
}

static bool cam_bearing_matches(const TcdbCamRecord *cam, double heading_deg)
{
    if (cam_is_bidir(cam)) {
        return true;
    }
    return angle_diff_deg(heading_deg, (double)cam->bearing_deg) <= (double)cam->bearing_tol_deg;
}

static double free_drive_pin_radius_m(double speed_mps)
{
    return clamp_d(speed_mps * 25.0, 350.0, 1200.0);
}

static bool free_drive_lateral_ok(
    const TcdbCamRecord *cam,
    double along_m,
    double veh_lateral_m,
    double speed_mps,
    double eff_heading,
    bool for_alert)
{
    bool is_bidir = cam_is_bidir(cam);

    if ((cam->flags & TCDB_FLAG_SLIP_ROAD) != 0u) {
        if (speed_mps >= 22.35) {
            if (is_bidir) {
                return false;
            }
            if (veh_lateral_m > 8.0) {
                return false;
            }
            if (angle_diff_deg(eff_heading, (double)cam->bearing_deg) > 15.0) {
                return false;
            }
        } else {
            if (veh_lateral_m > 10.0) {
                return false;
            }
            if (!is_bidir && angle_diff_deg(eff_heading, (double)cam->bearing_deg) > 20.0) {
                return false;
            }
        }
        return true;
    }

    if (is_bidir) {
        if (for_alert) {
            return veh_lateral_m <= 14.0;
        }
        return veh_lateral_m <= fmin(40.0, fmax(14.0, along_m * 0.08));
    }

    if (for_alert) {
        return veh_lateral_m <= 22.0;
    }
    return veh_lateral_m <= fmin(100.0, fmax(30.0, along_m * 0.15));
}

static bool crossed_gantry(
    const ScEngine *eng,
    double veh_lat,
    double veh_lon,
    double eff_heading,
    const TcdbCamRecord *cam)
{
    double along_m, lat_m, dist_m;
    if (!cam_bearing_matches(cam, eff_heading)) {
        return false;
    }
    gantry_frame_m(veh_lat, veh_lon, eff_heading, cam, &along_m, &lat_m, &dist_m);
    if (lat_m > 30.0) {
        return false;
    }
    if (along_m >= -15.0 && along_m <= 30.0) {
        return true;
    }
    if (eng->has_prev_pos) {
        double prev_along, prev_lat, prev_dist;
        gantry_frame_m(eng->prev_lat_deg, eng->prev_lon_deg, eff_heading, cam, &prev_along, &prev_lat, &prev_dist);
        if (prev_along < 0.0 && along_m >= 0.0 && prev_lat <= 30.0) {
            return true;
        }
    }
    return false;
}

static void reset_zone_state(ScEngine *eng)
{
    eng->zone_active = false;
    eng->active_zone_idx = TCDB_NONE_U16;
    eng->entry_ts_ms = 0u;
    eng->s_entry_m = 0.0;
    eng->s_now_m = 0.0;
    eng->last_proj_s_m = 0.0;
    eng->max_harmonic_s_m = 0.0;
    eng->path_cursor = 0u;
    eng->no_entry_avg = false;
    eng->current_limit_mph = 0u;
    eng->harmonic_dist_sum_m = 0.0;
    eng->harmonic_inv_sum = 0.0;
    eng->turnoff_active = false;
    eng->turnoff_since_ms = 0u;
    eng->lateral_only_active = false;
    eng->lateral_only_since_ms = 0u;
    eng->reversal_active = false;
    eng->reversal_since_ms = 0u;
    eng->dr_dist_m = 0.0;
}

static void parse_env_bool(const char *name, bool *dst)
{
    const char *v = getenv(name);
    if (v == NULL) {
        return;
    }
    if (strcmp(v, "0") == 0) {
        *dst = false;
    } else if (strcmp(v, "1") == 0) {
        *dst = true;
    }
}

void sc_config_default(ScConfig *cfg)
{
    if (cfg == NULL) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->free_drive_enabled = true;
    cfg->offline_route_fallback = true;
    cfg->red_light_banner = false;
    cfg->cid_capsule_fallback = false;
    cfg->ic_approach_alert = false;
    cfg->active_route_zoom_gate = false;
    cfg->chime_mode = SC_CHIME_SPEED_ASSIST;
    cfg->chime_overspeed_only = true;
    cfg->chime_overspeed_margin_mph = 1.0;
    cfg->speed_scaled_approach = true;
    cfg->cid_banner_embed = false;
    cfg->passed_pin_retain_ms = SC_PASSED_PIN_RETAIN_MS;
}

void sc_config_from_env(ScConfig *cfg)
{
    typedef struct {
        const char *name;
        bool *dst;
    } EnvBoolMap;
    const char *cm;
    size_t i;

    if (cfg == NULL) {
        return;
    }
    sc_config_default(cfg);

    {
        const EnvBoolMap map[] = {
            { "SPEEDCAM_FREE_DRIVE",            &cfg->free_drive_enabled },
            { "SPEEDCAM_OFFLINE_ROUTE_FALLBACK", &cfg->offline_route_fallback },
            { "SPEEDCAM_RED_LIGHT_BANNER",      &cfg->red_light_banner },
            { "SPEEDCAM_CID_CAPSULE_FALLBACK",  &cfg->cid_capsule_fallback },
            { "SPEEDCAM_IC_APPROACH_ALERT",     &cfg->ic_approach_alert },
            { "SPEEDCAM_ACTIVE_ROUTE_ZOOM_GATE", &cfg->active_route_zoom_gate },
            { "SPEEDCAM_CHIME_OVERSPEED_ONLY",  &cfg->chime_overspeed_only },
            { "SPEEDCAM_SPEED_SCALED_APPROACH", &cfg->speed_scaled_approach },
            { "SPEEDCAM_CID_BANNER_EMBED",      &cfg->cid_banner_embed }
        };
        for (i = 0u; i < sizeof(map) / sizeof(map[0]); ++i) {
            parse_env_bool(map[i].name, map[i].dst);
        }
    }

    cm = getenv("SPEEDCAM_CHIME_MODE");
    if (cm != NULL) {
        if (strcmp(cm, "off") == 0) {
            cfg->chime_mode = SC_CHIME_OFF;
        } else if (strcmp(cm, "nav_chime") == 0) {
            cfg->chime_mode = SC_CHIME_NAV;
        } else if (strcmp(cm, "speed_assist") == 0) {
            cfg->chime_mode = SC_CHIME_SPEED_ASSIST;
        }
    }

    {
        const char *ms = getenv("SPEEDCAM_CHIME_OVERSPEED_MARGIN_MPH");
        if (ms != NULL && ms[0] != '\0') {
            char *endp = NULL;
            double mv = strtod(ms, &endp);
            if (endp != ms && *endp == '\0' && isfinite(mv) && mv >= 0.0 && mv <= 20.0) {
                cfg->chime_overspeed_margin_mph = mv;
            }
        }
    }
    {
        const char *pm = getenv("SPEEDCAM_PASSED_PIN_RETAIN_MS");
        if (pm != NULL && pm[0] != '\0') {
            char *endp = NULL;
            unsigned long long pv = strtoull(pm, &endp, 10);
            if (endp != pm && *endp == '\0' && pv <= 600000ULL) {
                cfg->passed_pin_retain_ms = (uint64_t)pv;
            }
        }
    }
}

void sc_engine_set_config(ScEngine *eng, const ScConfig *cfg)
{
    if (eng == NULL || cfg == NULL) {
        return;
    }
    eng->cfg = *cfg;
}

void sc_engine_init(ScEngine *eng, const TcdbDb *db)
{
    if (eng == NULL) {
        return;
    }
    memset(eng, 0, sizeof(*eng));
    eng->db = db;
    eng->active_zone_idx = TCDB_NONE_U16;
    eng->dismissed_cam_idx = TCDB_NONE_U32;
    sc_config_default(&eng->cfg);
}

void sc_engine_reset(ScEngine *eng)
{
    const TcdbDb *db;
    ScConfig cfg;
    if (eng == NULL) {
        return;
    }
    db = eng->db;
    cfg = eng->cfg;
    sc_engine_init(eng, db);
    eng->cfg = cfg;
}

uint32_t sc_gps_select_source(
    ScGpsMuxState *mux,
    uint64_t now_ms,
    const ScGpsStreamSample *est,
    const ScGpsStreamSample *geo,
    ScGpsStreamSample *out_selected)
{
    bool est_ok;
    bool geo_ok;

    if (mux == NULL || out_selected == NULL) {
        return 0u;
    }
    memset(out_selected, 0, sizeof(*out_selected));

    if (!mux->initialized) {
        mux->initialized = true;
        mux->first_invalid_ms = now_ms;
    }

    est_ok = (est != NULL && est->pos_valid && est->estimated_gps_valid && !est->hdg_flipped);
    geo_ok = (geo != NULL && geo->pos_valid && !geo->hdg_flipped);

    if (est_ok) {
        mux->est_seen_valid = true;
        mux->last_est_valid_ms = now_ms;
        mux->active_msg_id = SC_GPS_MSG_ESTIMATED;
        *out_selected = *est;
        return SC_GPS_MSG_ESTIMATED;
    }

    if (mux->est_seen_valid) {
        if (now_ms < mux->last_est_valid_ms) {
            mux->last_est_valid_ms = now_ms;
        }
        if (elapsed_ms_since(now_ms, mux->last_est_valid_ms) < SC_GPS_DEBOUNCE_MS) {
            /* Hold off falling back to lagging GEO during 1.5 s debounce window */
            mux->active_msg_id = 0u;
            return 0u;
        }
    } else {
        if (now_ms < mux->first_invalid_ms) {
            mux->first_invalid_ms = now_ms;
        }
        if (elapsed_ms_since(now_ms, mux->first_invalid_ms) < SC_GPS_DEBOUNCE_MS) {
            mux->active_msg_id = 0u;
            return 0u;
        }
    }

    if (geo_ok) {
        mux->active_msg_id = SC_GPS_MSG_GEO;
        *out_selected = *geo;
        return SC_GPS_MSG_GEO;
    }

    mux->active_msg_id = 0u;
    return 0u;
}

typedef struct {
    uint16_t seg_idx;
    double s_m;
    double lateral_m;
    double bearing_deg;
    uint8_t limit_mph;
} PolyProjResult;

static bool project_onto_zone_polyline(
    const TcdbDb *db,
    const TcdbZoneRecord *z,
    double lat_deg,
    double lon_deg,
    uint16_t seg_start,
    uint16_t seg_end,
    PolyProjResult *out)
{
    uint16_t s;
    bool found = false;
    double best_lat = 1e18;

    if (z->path_count < 2u) {
        return false;
    }
    if (seg_end >= z->path_count - 1u) {
        seg_end = (uint16_t)(z->path_count - 2u);
    }
    if (seg_start > seg_end) {
        seg_start = 0u;
    }

    for (s = seg_start; s <= seg_end; ++s) {
        const TcdbZonePathNode *a = &db->zone_paths[z->path_first + s];
        const TcdbZonePathNode *b = &db->zone_paths[z->path_first + s + 1u];
        double alat = (double)a->lat_e6 * 1e-6;
        double alon = (double)a->lon_e6 * 1e-6;
        double blat = (double)b->lat_e6 * 1e-6;
        double blon = (double)b->lon_e6 * 1e-6;
        double abx, aby, apx, apy, len2, t, qx, qy, lat_d, seg_dist;

        latlon_delta_m(alat, alon, blat, blon, &abx, &aby);
        latlon_delta_m(alat, alon, lat_deg, lon_deg, &apx, &apy);
        len2 = abx * abx + aby * aby;
        if (len2 > 1e-6) {
            double t_raw = (apx * abx + apy * aby) / len2;
            if (s == (uint16_t)(z->path_count - 2u) && t_raw > 1.0) {
                t = t_raw;
            } else {
                t = clamp_d(t_raw, 0.0, 1.0);
            }
        } else {
            t = 0.0;
        }
        qx = t * abx;
        qy = t * aby;
        lat_d = hypot(apx - qx, apy - qy);
        seg_dist = (double)(b->cum_dist_m - a->cum_dist_m);

        if (!found || lat_d < best_lat) {
            found = true;
            best_lat = lat_d;
            out->seg_idx = s;
            out->s_m = (double)a->cum_dist_m + t * seg_dist;
            out->lateral_m = lat_d;
            out->bearing_deg = (double)a->bearing_deg;
            out->limit_mph = (a->speed_limit_mph > 0u) ? a->speed_limit_mph : z->zone_limit_mph;
        }
    }

    return found;
}

static void accumulate_harmonic_span(
    ScEngine *eng,
    const TcdbZoneRecord *z,
    double from_s_m,
    double to_s_m,
    uint8_t fallback_limit)
{
    const TcdbDb *db = eng->db;
    uint16_t i;

    if (to_s_m <= from_s_m) {
        return;
    }

    if (z->path_count < 2u) {
        if (fallback_limit > 0u) {
            double ds = to_s_m - from_s_m;
            eng->harmonic_dist_sum_m += ds;
            eng->harmonic_inv_sum += ds / (double)fallback_limit;
        }
        return;
    }

    for (i = 0u; i < z->path_count - 1u; ++i) {
        const TcdbZonePathNode *a = &db->zone_paths[z->path_first + i];
        const TcdbZonePathNode *b = &db->zone_paths[z->path_first + i + 1u];
        double seg_a = (double)a->cum_dist_m;
        double seg_b = (double)b->cum_dist_m;
        double lo, hi, ds;
        uint8_t lim;

        if (seg_b <= from_s_m) {
            continue;
        }
        if (seg_a >= to_s_m) {
            break;
        }
        lo = (from_s_m > seg_a) ? from_s_m : seg_a;
        hi = (to_s_m < seg_b) ? to_s_m : seg_b;
        ds = hi - lo;
        lim = (a->speed_limit_mph > 0u) ? a->speed_limit_mph : z->zone_limit_mph;
        if (ds > 0.0 && lim > 0u) {
            eng->harmonic_dist_sum_m += ds;
            eng->harmonic_inv_sum += ds / (double)lim;
        }
    }

    /* Handle any residual beyond last path node up to total_length_m + 10 */
    {
        double path_end = (double)db->zone_paths[z->path_first + z->path_count - 1u].cum_dist_m;
        if (to_s_m > path_end && fallback_limit > 0u) {
            double lo = (from_s_m > path_end) ? from_s_m : path_end;
            double ds = to_s_m - lo;
            if (ds > 0.0) {
                eng->harmonic_dist_sum_m += ds;
                eng->harmonic_inv_sum += ds / (double)fallback_limit;
            }
        }
    }
}

static void start_zone_at_entry(
    ScEngine *eng,
    uint16_t zone_idx,
    uint64_t now_ms,
    double lat_deg,
    double lon_deg)
{
    const TcdbDb *db = eng->db;
    const TcdbZoneRecord *z = &db->zones[zone_idx];
    PolyProjResult proj;

    reset_zone_state(eng);
    eng->zone_active = true;
    eng->active_zone_idx = zone_idx;
    eng->entry_ts_ms = now_ms;
    eng->no_entry_avg = false;

    if (z->path_count >= 2u &&
        project_onto_zone_polyline(db, z, lat_deg, lon_deg, 0u, (uint16_t)(z->path_count - 2u), &proj)) {
        eng->path_cursor = proj.seg_idx;
        eng->s_entry_m = proj.s_m;
        eng->s_now_m = proj.s_m;
        eng->last_proj_s_m = proj.s_m;
        eng->max_harmonic_s_m = proj.s_m;
        eng->current_limit_mph = proj.limit_mph;
    } else {
        eng->current_limit_mph = z->zone_limit_mph;
    }
}

static double approach_threshold_m_for(const TcdbCamRecord *cam, double speed_mps, bool scaled)
{
    double limit_floor;
    if (cam->cam_type == TCDB_CAM_AVERAGE_SPEED_EXIT) {
        return 400.0;
    }
    if (cam->cam_type == TCDB_CAM_VARIABLE ||
        (cam->flags & TCDB_FLAG_VARIABLE_LIMIT) != 0u ||
        cam->speed_limit_mph == 0u ||
        cam->speed_limit_mph >= 60u) {
        limit_floor = 750.0;
    } else if (cam->speed_limit_mph <= 30u) {
        limit_floor = 300.0;
    } else {
        limit_floor = 500.0;
    }
    if (scaled) {
        return clamp_d(fmax(limit_floor, speed_mps * 15.0), 300.0, 800.0);
    }
    return limit_floor;
}

static uint8_t cam_to_approach_state(uint8_t cam_type, bool red_light_banner)
{
    switch (cam_type) {
    case TCDB_CAM_FIXED:
        return TSIC_STATE_FIXED_SPEED_CAM;
    case TCDB_CAM_RED_LIGHT:
        return red_light_banner ? TSIC_STATE_RED_LIGHT_SPEED_CAM : TSIC_STATE_NONE;
    case TCDB_CAM_RED_LIGHT_SPEED:
        return TSIC_STATE_RED_LIGHT_SPEED_CAM;
    case TCDB_CAM_AVERAGE_SPEED_ENTRY:
        return TSIC_STATE_AVERAGE_SPEED_ZONE_BEGIN;
    case TCDB_CAM_AVERAGE_SPEED_EXIT:
        return TSIC_STATE_AVERAGE_SPEED_ZONE_END;
    case TCDB_CAM_VARIABLE:
        return TSIC_STATE_VARIABLE_SPEED_CAM;
    case TCDB_CAM_MOBILE_ZONE_BEGIN:
        return TSIC_STATE_MOBILE_SPEED_CAM_ZONE_BEGIN;
    case TCDB_CAM_MOBILE_ZONE_END:
        return TSIC_STATE_MOBILE_SPEED_CAM_ZONE_END;
    case TCDB_CAM_DANGER_ZONE_BEGIN:
        return TSIC_STATE_DANGEROUS_ZONE_BEGIN;
    case TCDB_CAM_DANGER_ZONE_END:
        return TSIC_STATE_DANGEROUS_ZONE_END;
    case TCDB_CAM_AVERAGE_SPEED_ZONE:
        return TSIC_STATE_AVERAGE_SPEED_ZONE_BEGIN;
    case TCDB_CAM_MOBILE_SPEED:
    case TCDB_CAM_DANGER_ZONE:
    default:
        return TSIC_STATE_NONE;
    }
}

static void banner_string_for_state(uint8_t state, char *buf, size_t sz)
{
    switch (state) {
    case TSIC_STATE_AVERAGE_SPEED_ZONE_BEGIN:
        snprintf(buf, sz, "Entering average speed zone");
        break;
    case TSIC_STATE_AVERAGE_SPEED_ZONE_END:
        snprintf(buf, sz, "Leaving average speed zone");
        break;
    case TSIC_STATE_FIXED_SPEED_CAM:
    case TSIC_STATE_RED_LIGHT_SPEED_CAM:
    case TSIC_STATE_VARIABLE_SPEED_CAM:
        snprintf(buf, sz, "Speed camera ahead");
        break;
    case TSIC_STATE_DANGEROUS_ZONE_BEGIN:
        snprintf(buf, sz, "Entering control zone");
        break;
    case TSIC_STATE_DANGEROUS_ZONE_END:
        snprintf(buf, sz, "Leaving control zone");
        break;
    case TSIC_STATE_MOBILE_SPEED_CAM_ZONE_BEGIN:
        snprintf(buf, sz, "Entering mobile speed camera zone");
        break;
    case TSIC_STATE_MOBILE_SPEED_CAM_ZONE_END:
        snprintf(buf, sz, "Leaving mobile speed camera zone");
        break;
    default:
        if (sz > 0u) {
            buf[0] = '\0';
        }
        break;
    }
}

static void clear_cam_cooldown_if_passed(ScEngine *eng, uint32_t cam_idx)
{
    size_t i;
    for (i = 0u; i < SC_COOLDOWN_SLOTS; ++i) {
        if (eng->cam_cooldowns[i].active && eng->cam_cooldowns[i].cam_idx == cam_idx) {
            eng->cam_cooldowns[i].active = false;
        }
    }
}

static bool can_chime_for_cam(const ScEngine *eng, uint32_t cam_idx, uint64_t now_ms)
{
    size_t i;
    if (eng->has_global_chime) {
        if (now_ms < eng->last_global_chime_ms ||
            elapsed_ms_since(now_ms, eng->last_global_chime_ms) < SC_CHIME_GLOBAL_GAP_MS) {
            return false;
        }
    }
    for (i = 0u; i < SC_COOLDOWN_SLOTS; ++i) {
        if (eng->cam_cooldowns[i].active && eng->cam_cooldowns[i].cam_idx == cam_idx) {
            if (now_ms < eng->cam_cooldowns[i].last_chime_ms ||
                elapsed_ms_since(now_ms, eng->cam_cooldowns[i].last_chime_ms) < SC_CHIME_CAM_COOLDOWN_MS) {
                return false;
            }
        }
    }
    return true;
}

static void record_chime(ScEngine *eng, uint32_t cam_idx, uint64_t now_ms)
{
    size_t i;
    eng->has_global_chime = true;
    eng->last_global_chime_ms = now_ms;
    for (i = 0u; i < SC_COOLDOWN_SLOTS; ++i) {
        if (eng->cam_cooldowns[i].active && eng->cam_cooldowns[i].cam_idx == cam_idx) {
            eng->cam_cooldowns[i].last_chime_ms = now_ms;
            return;
        }
    }
    i = eng->cooldown_rr % SC_COOLDOWN_SLOTS;
    eng->cooldown_rr++;
    eng->cam_cooldowns[i].active = true;
    eng->cam_cooldowns[i].cam_idx = cam_idx;
    eng->cam_cooldowns[i].last_chime_ms = now_ms;
}

typedef struct {
    uint32_t cam_idx;
    double dist_m;
} PinCandidate;

static void sort_pin_candidates(PinCandidate *arr, size_t n)
{
    size_t i, j;
    for (i = 1u; i < n; ++i) {
        PinCandidate key = arr[i];
        j = i;
        while (j > 0u && arr[j - 1u].dist_m > key.dist_m) {
            arr[j] = arr[j - 1u];
            j--;
        }
        arr[j] = key;
    }
}

static void insert_bounded_pin_candidate(
    PinCandidate *arr,
    size_t *n,
    size_t cap,
    uint32_t cam_idx,
    double dist_m)
{
    size_t pos;
    if (cap == 0u) {
        return;
    }
    if (*n == cap && dist_m >= arr[cap - 1u].dist_m) {
        return;
    }
    pos = (*n < cap) ? (*n)++ : (cap - 1u);
    while (pos > 0u && arr[pos - 1u].dist_m > dist_m) {
        arr[pos] = arr[pos - 1u];
        pos--;
    }
    arr[pos].cam_idx = cam_idx;
    arr[pos].dist_m = dist_m;
}

static void prune_passed_pins(ScEngine *eng, const TcdbDb *db, uint64_t now_ms, bool is_reverse)
{
    size_t i;
    uint64_t retain_ms = eng->cfg.passed_pin_retain_ms;

    if (is_reverse || retain_ms == 0u) {
        for (i = 0u; i < SC_PASSED_PIN_SLOTS; ++i) {
            eng->passed_pins[i].active = false;
        }
        return;
    }

    for (i = 0u; i < SC_PASSED_PIN_SLOTS; ++i) {
        ScPassedPinSlot *slot = &eng->passed_pins[i];
        if (!slot->active) {
            continue;
        }
        if (db == NULL ||
            slot->cam_idx >= db->header.cam_count ||
            now_ms < slot->passed_ms ||
            (now_ms - slot->passed_ms) >= retain_ms) {
            slot->active = false;
        }
    }
}

static void record_passed_pin(ScEngine *eng, uint32_t cam_idx, uint64_t now_ms)
{
    size_t i;
    size_t free_idx = SC_PASSED_PIN_SLOTS;

    if (eng->cfg.passed_pin_retain_ms == 0u) {
        return;
    }
    for (i = 0u; i < SC_PASSED_PIN_SLOTS; ++i) {
        if (eng->passed_pins[i].active) {
            if (eng->passed_pins[i].cam_idx == cam_idx) {
                return; /* Preserve original pass timestamp */
            }
        } else if (free_idx == SC_PASSED_PIN_SLOTS) {
            free_idx = i;
        }
    }
    if (free_idx == SC_PASSED_PIN_SLOTS) {
        free_idx = (size_t)(eng->passed_pin_rr % SC_PASSED_PIN_SLOTS);
        eng->passed_pin_rr++;
    }
    eng->passed_pins[free_idx].cam_idx = cam_idx;
    eng->passed_pins[free_idx].passed_ms = now_ms;
    eng->passed_pins[free_idx].active = true;
}

static void clear_passed_pin(ScEngine *eng, uint32_t cam_idx)
{
    size_t i;
    for (i = 0u; i < SC_PASSED_PIN_SLOTS; ++i) {
        if (eng->passed_pins[i].active && eng->passed_pins[i].cam_idx == cam_idx) {
            eng->passed_pins[i].active = false;
        }
    }
}

static bool was_prev_forward_cam(const ScEngine *eng, uint32_t cam_idx, double *out_prev_dist_m)
{
    size_t i;
    for (i = 0u; i < eng->prev_forward_count; ++i) {
        if (eng->prev_forward_cams[i] == cam_idx) {
            if (out_prev_dist_m != NULL) {
                *out_prev_dist_m = eng->prev_forward_dists[i];
            }
            return true;
        }
    }
    return false;
}

static bool cam_in_candidates(const PinCandidate *cands, size_t cand_n, uint32_t cam_idx)
{
    size_t i;
    for (i = 0u; i < cand_n; ++i) {
        if (cands[i].cam_idx == cam_idx) {
            return true;
        }
    }
    return false;
}

static bool cam_in_output_pins(const ScEngineOutput *out, uint32_t cam_idx)
{
    size_t i;
    for (i = 0u; i < out->pin_count; ++i) {
        if (out->pins[i].cam_idx == cam_idx) {
            return true;
        }
    }
    return false;
}

void sc_engine_tick(ScEngine *eng, const ScTelemetryInput *in, ScEngineOutput *out)
{
    const TcdbDb *db;
    TcdbCamHit hits[SC_MAX_QUERY_HITS];
    size_t hit_count = 0u;
    size_t i;
    double dt_s = 0.0;
    double safe_speed_mps;
    double safe_vapi_mph;
    double safe_nav_vol;
    bool coords_ok;
    bool hdg_finite;
    bool is_reverse;
    bool is_park;
    bool is_neutral;
    bool is_shift_unknown;
    bool in_drive;
    bool gps_ok;
    double eff_heading;
    bool active_nav;
    bool source_allowed;
    bool overview_mode;
    bool pins_allowed;
    bool alerts_allowed;
    bool parked_or_stationary_pins;
    ScRouteProj veh_proj;
    bool use_route_corridor = false;

    if (eng == NULL || in == NULL || out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->active_zone_idx = TCDB_NONE_U16;
    out->approach_cam_idx = TCDB_NONE_U32;
    out->chime_cam_idx = TCDB_NONE_U32;

    db = eng->db;
    if (db == NULL) {
        return;
    }

    if (eng->has_ticked && in->now_ms >= eng->last_tick_ms) {
        dt_s = (double)(in->now_ms - eng->last_tick_ms) / 1000.0;
    }
    eng->last_tick_ms = in->now_ms;
    eng->has_ticked = true;

    safe_speed_mps = (isfinite(in->speed_mps) && in->speed_mps > 0.0) ? in->speed_mps : 0.0;
    safe_vapi_mph = (isfinite(in->vapi_vehicle_speed_mph) && in->vapi_vehicle_speed_mph > 0.0)
                      ? in->vapi_vehicle_speed_mph
                      : 0.0;
    safe_nav_vol = (isfinite(in->nav_audio_vol) && in->nav_audio_vol > 0.0) ? in->nav_audio_vol : 0.0;
    coords_ok = isfinite(in->lat_deg) && isfinite(in->lon_deg);
    hdg_finite = isfinite(in->heading_deg);

    is_reverse = (in->shift_state == SC_SHIFT_REVERSE) || in->hdg_flipped;
    is_park = (in->shift_state == SC_SHIFT_PARK);
    is_neutral = (in->shift_state == SC_SHIFT_NEUTRAL);
    is_shift_unknown = (in->shift_state == SC_SHIFT_INVALID || in->shift_state == SC_SHIFT_SNA);
    active_nav = (in->nav_active_route_status == 2u);
    source_allowed = active_nav ? eng->cfg.offline_route_fallback : eng->cfg.free_drive_enabled;

    /* Rule (e): explicit Park or Reverse or disabled offline source clears active zone immediately */
    if ((is_park || is_reverse || !source_allowed) && eng->zone_active) {
        reset_zone_state(eng);
    }

    /* Drive evaluation: explicit Drive, OR unknown/invalid shift (bench / CAN startup) while moving >= 0.5 m/s */
    in_drive = !is_reverse &&
               (in->shift_state == SC_SHIFT_DRIVE ||
                (is_shift_unknown && safe_speed_mps >= 0.5));
    if (!in->pos_valid || !coords_ok) {
        gps_ok = false;
        eng->est_invalid_active = false;
    } else if (in->estimated_gps_valid || in->gps_msg_id == SC_GPS_MSG_GEO) {
        gps_ok = true;
        eng->est_invalid_active = false;
    } else {
        /* Raw telemetry with pos_valid && !estimated_gps_valid: debounce 1.5 s before GEO fallback */
        if (!eng->est_invalid_active || in->now_ms < eng->est_invalid_since_ms) {
            eng->est_invalid_active = true;
            eng->est_invalid_since_ms = in->now_ms;
        }
        gps_ok = (elapsed_ms_since(in->now_ms, eng->est_invalid_since_ms) >= SC_GPS_DEBOUNCE_MS);
    }

    /* Freeze heading when speed < 2.0 m/s (4.5 mph) */
    if (in_drive && gps_ok && hdg_finite) {
        if (safe_speed_mps >= SC_MIN_MOVING_SPEED_MPS || !eng->has_valid_heading) {
            eng->last_valid_heading_deg = normalize_deg(in->heading_deg);
            eng->has_valid_heading = true;
        }
    }
    eff_heading = eng->has_valid_heading
                    ? eng->last_valid_heading_deg
                    : (hdg_finite ? normalize_deg(in->heading_deg) : 0.0);

    memset(&veh_proj, 0, sizeof(veh_proj));

    if (gps_ok) {
        hit_count = tcdb_query_radius(db, in->lat_deg, in->lon_deg, 2000.0, hits, SC_MAX_QUERY_HITS);
        if (hit_count > SC_MAX_QUERY_HITS) {
            hit_count = SC_MAX_QUERY_HITS;
        }
        if (active_nav && eng->cfg.offline_route_fallback &&
            in->route != NULL && in->route->count >= 2u) {
            if (in->route->generation != eng->last_route_gen) {
                eng->last_route_gen = in->route->generation;
                eng->route_cursor = 0u;
            }
            sc_route_project_vehicle(
                in->route,
                in->lat_deg,
                in->lon_deg,
                eff_heading,
                eng->has_valid_heading || hdg_finite,
                eng->route_cursor,
                &veh_proj);
            if (veh_proj.valid) {
                use_route_corridor = true;
                out->route_matched = true;
                eng->route_cursor = veh_proj.seg_idx;
            }
        }
    }

    /* 1. Clear cooldown early if any tracked camera was passed and > 150 m away */
    if (gps_ok) {
        for (i = 0u; i < hit_count; ++i) {
            const TcdbCamRecord *c = &db->cams[hits[i].cam_idx];
            double along_m, lat_m, dist_m;
            gantry_frame_m(in->lat_deg, in->lon_deg, eff_heading, c, &along_m, &lat_m, &dist_m);
            if (along_m > SC_CHIME_PASS_CLEAR_M) {
                /* Vehicle has moved > 150 m past gantry along cam bearing */
                clear_cam_cooldown_if_passed(eng, hits[i].cam_idx);
            }
        }
    }

    /* 2. Independent Zone Entry Detector (runs even when already in a zone,
     *    supporting consecutive back-to-back A -> B zone transitions!). */
    if (in_drive && source_allowed && gps_ok && safe_speed_mps >= 0.5) {
        for (i = 0u; i < hit_count; ++i) {
            const TcdbCamRecord *c = &db->cams[hits[i].cam_idx];
            if (c->cam_type == TCDB_CAM_AVERAGE_SPEED_ENTRY &&
                c->zone_idx != TCDB_NONE_U16 &&
                c->zone_idx != eng->active_zone_idx &&
                crossed_gantry(eng, in->lat_deg, in->lon_deg, eff_heading, c)) {
                start_zone_at_entry(eng, c->zone_idx, in->now_ms, in->lat_deg, in->lon_deg);
                break;
            }
        }
    }

    /* 3. Mid-zone / slip-road join when not already in a zone */
    if (in_drive && source_allowed && gps_ok && !eng->zone_active) {
        uint16_t seen_zones[16];
        size_t seen_n = 0u;
        for (i = 0u; i < hit_count; ++i) {
            const TcdbCamRecord *c = &db->cams[hits[i].cam_idx];
            uint16_t zidx = c->zone_idx;
            bool dup = false;
            size_t j;
            if (zidx == TCDB_NONE_U16) {
                continue;
            }
            for (j = 0u; j < seen_n; ++j) {
                if (seen_zones[j] == zidx) {
                    dup = true;
                    break;
                }
            }
            if (!dup && seen_n < 16u) {
                seen_zones[seen_n++] = zidx;
            }
        }

        for (i = 0u; i < seen_n; ++i) {
            const TcdbZoneRecord *z = &db->zones[seen_zones[i]];
            PolyProjResult proj;
            if (z->path_count >= 2u &&
                project_onto_zone_polyline(
                    db, z, in->lat_deg, in->lon_deg, 0u, (uint16_t)(z->path_count - 2u), &proj)) {
                if (proj.lateral_m <= 25.0 &&
                    proj.s_m > 15.0 &&
                    proj.s_m < (double)z->total_length_m &&
                    angle_diff_deg(eff_heading, proj.bearing_deg) <= 35.0) {
                    reset_zone_state(eng);
                    eng->zone_active = true;
                    eng->active_zone_idx = seen_zones[i];
                    eng->no_entry_avg = false;
                    eng->entry_ts_ms = in->now_ms;
                    eng->path_cursor = proj.seg_idx;
                    eng->s_entry_m = proj.s_m;
                    eng->s_now_m = proj.s_m;
                    eng->last_proj_s_m = proj.s_m;
                    eng->max_harmonic_s_m = proj.s_m;
                    eng->current_limit_mph = proj.limit_mph;
                    break;
                }
            }
        }
    }

    /* 4. Mid-zone checkpoint anchoring */
    if (in_drive && source_allowed && gps_ok && eng->zone_active && eng->no_entry_avg) {
        for (i = 0u; i < hit_count; ++i) {
            const TcdbCamRecord *c = &db->cams[hits[i].cam_idx];
            if (c->cam_type == TCDB_CAM_AVERAGE_SPEED_CHECKPOINT &&
                c->zone_idx == eng->active_zone_idx &&
                crossed_gantry(eng, in->lat_deg, in->lon_deg, eff_heading, c)) {
                const TcdbZoneRecord *z = &db->zones[eng->active_zone_idx];
                PolyProjResult proj;
                double anchor_s = eng->s_now_m;
                if (z->path_count >= 2u &&
                    project_onto_zone_polyline(
                        db, z, in->lat_deg, in->lon_deg, 0u, (uint16_t)(z->path_count - 2u), &proj)) {
                    anchor_s = proj.s_m;
                    eng->path_cursor = proj.seg_idx;
                    eng->current_limit_mph = proj.limit_mph;
                }
                eng->no_entry_avg = false;
                eng->entry_ts_ms = in->now_ms;
                eng->s_entry_m = anchor_s;
                eng->s_now_m = anchor_s;
                eng->last_proj_s_m = anchor_s;
                eng->max_harmonic_s_m = anchor_s;
                eng->harmonic_dist_sum_m = 0.0;
                eng->harmonic_inv_sum = 0.0;
                break;
            }
        }
    }

    /* 5. Active zone progression, multi-limit harmonic math, tunnel DR, and exits (a)-(e) */
    if (eng->zone_active) {
        const TcdbZoneRecord *z = &db->zones[eng->active_zone_idx];
        double cur_lateral = 0.0;
        double cur_hdiff = 0.0;
        bool have_zone_proj = false;
        double eff_zone_end_m = (double)z->total_length_m;
        bool have_route_cutoff = false;
        bool exited = false;

        if (!gps_ok) {
            double clamped_dt = clamp_d(dt_s, 0.0, 0.5);
            if (!eng->gps_lost || in->now_ms < eng->gps_lost_ms) {
                eng->gps_lost = true;
                eng->gps_lost_ms = in->now_ms;
            }
            eng->dr_dist_m += (safe_vapi_mph * MPH_TO_MPS) * clamped_dt;
            if (elapsed_ms_since(in->now_ms, eng->gps_lost_ms) > SC_GPS_DEBOUNCE_MS) {
                eng->s_now_m = eng->last_proj_s_m + eng->dr_dist_m;
                if (!eng->no_entry_avg && eng->s_now_m > eng->max_harmonic_s_m) {
                    accumulate_harmonic_span(
                        eng, z, eng->max_harmonic_s_m, eng->s_now_m, eng->current_limit_mph);
                    eng->max_harmonic_s_m = eng->s_now_m;
                }
                if (eng->s_now_m >= (double)z->total_length_m + 10.0) {
                    exited = true;
                }
            }
        } else {
            PolyProjResult proj;
            uint16_t s0 = (eng->path_cursor >= 2u) ? (uint16_t)(eng->path_cursor - 2u) : 0u;
            uint32_t s1_u32 = (uint32_t)eng->path_cursor + 6u;
            uint16_t s1 = 0u;
            bool have_proj = false;

            if (z->path_count >= 2u) {
                uint16_t max_seg = (uint16_t)(z->path_count - 2u);
                s1 = (s1_u32 > (uint32_t)max_seg) ? max_seg : (uint16_t)s1_u32;
                if (eng->gps_lost) {
                    /* Tunnel recovery: widen search across entire zone polyline */
                    have_proj = project_onto_zone_polyline(db, z, in->lat_deg, in->lon_deg, 0u, max_seg, &proj);
                } else {
                    have_proj = project_onto_zone_polyline(db, z, in->lat_deg, in->lon_deg, s0, s1, &proj);
                }
            }
            eng->gps_lost = false;
            eng->dr_dist_m = 0.0;

            if (have_proj) {
                double hdiff = angle_diff_deg(eff_heading, proj.bearing_deg);

                have_zone_proj = true;
                cur_hdiff = hdiff;
                eng->path_cursor = proj.seg_idx;
                eng->s_now_m = proj.s_m;
                eng->last_proj_s_m = proj.s_m;
                eng->current_limit_mph = proj.limit_mph;
                cur_lateral = proj.lateral_m;

                if (!eng->no_entry_avg && eng->s_now_m > eng->max_harmonic_s_m) {
                    accumulate_harmonic_span(
                        eng, z, eng->max_harmonic_s_m, eng->s_now_m, proj.limit_mph);
                    eng->max_harmonic_s_m = eng->s_now_m;
                }

                /* Rule (a): passed exit + 10 m */
                if (eng->s_now_m >= (double)z->total_length_m + 10.0) {
                    exited = true;
                }

                /* Rule (b): combined turn-off lateral > 25 m && heading diff > 35 deg for >= 2.0 s */
                if (!exited && proj.lateral_m > 25.0 && hdiff > 35.0) {
                    if (!eng->turnoff_active || in->now_ms < eng->turnoff_since_ms) {
                        eng->turnoff_active = true;
                        eng->turnoff_since_ms = in->now_ms;
                    } else if (elapsed_ms_since(in->now_ms, eng->turnoff_since_ms) >= 2000u) {
                        exited = true;
                    }
                } else {
                    eng->turnoff_active = false;
                    eng->turnoff_since_ms = 0u;
                }

                /* Rule (c): lateral-only > 35 m for >= 4.0 s */
                if (!exited && proj.lateral_m > 35.0) {
                    if (!eng->lateral_only_active || in->now_ms < eng->lateral_only_since_ms) {
                        eng->lateral_only_active = true;
                        eng->lateral_only_since_ms = in->now_ms;
                    } else if (elapsed_ms_since(in->now_ms, eng->lateral_only_since_ms) >= 4000u) {
                        exited = true;
                    }
                } else {
                    eng->lateral_only_active = false;
                    eng->lateral_only_since_ms = 0u;
                }

                /* Rule (d): opposite reversal heading diff > 120 deg && speed >= 2.0 m/s for >= 2.0 s */
                if (!exited && hdiff > 120.0 && safe_speed_mps >= SC_MIN_MOVING_SPEED_MPS) {
                    if (!eng->reversal_active || in->now_ms < eng->reversal_since_ms) {
                        eng->reversal_active = true;
                        eng->reversal_since_ms = in->now_ms;
                    } else if (elapsed_ms_since(in->now_ms, eng->reversal_since_ms) >= 2000u) {
                        exited = true;
                    }
                } else {
                    eng->reversal_active = false;
                    eng->reversal_since_ms = 0u;
                }
            }

            /* Branch 2B: early SPECS zone departure cutoff along active route */
            if (!exited && use_route_corridor && in->nav_rerouting_status == 0u) {
                double cutoff_m = sc_route_compute_zone_cutoff_m(
                    db, z, eng->path_cursor, eng->s_now_m, in->route, &veh_proj);
                if (cutoff_m < (double)z->total_length_m - 50.0) {
                    eff_zone_end_m = cutoff_m;
                    have_route_cutoff = true;
                    if (have_zone_proj &&
                        eng->s_now_m >= cutoff_m - 25.0 &&
                        (cur_lateral > 12.0 || cur_hdiff > 20.0)) {
                        exited = true;
                    }
                }
            }
        }

        if (exited) {
            reset_zone_state(eng);
        } else {
            double rem = eff_zone_end_m - eng->s_now_m;
            out->zone_active = true;
            out->active_zone_idx = eng->active_zone_idx;
            out->active_zone_id = z->zone_id;
            out->no_entry_avg = eng->no_entry_avg;
            out->current_limit_mph = eng->current_limit_mph;
            out->s_now_m = eng->s_now_m;
            out->lateral_m = cur_lateral;
            out->path_cursor = eng->path_cursor;
            out->remaining_m = (rem > 0.0) ? (uint32_t)llround(rem) : 0u;
            if (have_route_cutoff) {
                out->route_zone_cutoff_m = (uint32_t)llround(eff_zone_end_m);
            }

            if (eng->harmonic_inv_sum > 0.0 && eng->harmonic_dist_sum_m > 0.0) {
                out->effective_limit_mph = eng->harmonic_dist_sum_m / eng->harmonic_inv_sum;
            } else {
                out->effective_limit_mph = (double)eng->current_limit_mph;
            }

            if (!eng->no_entry_avg) {
                double elapsed_s = (in->now_ms >= eng->entry_ts_ms)
                                     ? (double)(in->now_ms - eng->entry_ts_ms) / 1000.0
                                     : 0.0;
                if (elapsed_s < 1.0) {
                    out->avg_speed_mph = (safe_vapi_mph > 0.0)
                                           ? safe_vapi_mph
                                           : (safe_speed_mps * MPS_TO_MPH);
                } else {
                    double delta_m = eng->s_now_m - eng->s_entry_m;
                    if (delta_m < 0.0) {
                        delta_m = 0.0;
                    }
                    out->avg_speed_mph = (delta_m / elapsed_s) * MPS_TO_MPH;
                }
                if (out->effective_limit_mph > 0.0 &&
                    out->avg_speed_mph > out->effective_limit_mph) {
                    out->overspeed = true;
                }
            }
        }
    } else if (!gps_ok) {
        if (!eng->gps_lost || in->now_ms < eng->gps_lost_ms) {
            eng->gps_lost = true;
            eng->gps_lost_ms = in->now_ms;
        }
    } else {
        eng->gps_lost = false;
        eng->gps_lost_ms = 0u;
    }

    /* 6. Map pins & Approach alert / Audio chime (Drive only) */
    overview_mode = (in->map_tracking_mode == 2u || in->map_tracking_mode == 3u);
    parked_or_stationary_pins = !in_drive && !is_reverse && (is_park || is_neutral || is_shift_unknown);
    pins_allowed = !is_reverse && gps_ok &&
                   (active_nav
                        ? (eng->cfg.offline_route_fallback &&
                           (!eng->cfg.active_route_zoom_gate || in->map_zoom_level >= 11u))
                        : (eng->cfg.free_drive_enabled && in->map_zoom_level >= 11u));
    if (parked_or_stationary_pins && !eng->cfg.free_drive_enabled) {
        pins_allowed = false;
    }
    alerts_allowed = in_drive && source_allowed && in->enable_speed_cam_alerts;
    prune_passed_pins(eng, db, in->now_ms, is_reverse);
    if (!gps_ok || is_reverse || parked_or_stationary_pins) {
        if (is_reverse) {
            eng->prev_forward_count = 0u;
        } else if (!gps_ok || parked_or_stationary_pins) {
            eng->prev_forward_count = 0u;
        }
    }

    if ((alerts_allowed || pins_allowed) && gps_ok) {
        PinCandidate cands[SC_MAX_QUERY_HITS];
        size_t cand_n = 0u;
        size_t cap = SC_CANDIDATE_PIN_CAP;
        if (cap > SC_MAX_VISIBLE_PINS) {
            cap = SC_MAX_VISIBLE_PINS;
        }
        double best_approach_dist = 1e18;
        uint32_t best_approach_idx = TCDB_NONE_U32;
        uint8_t best_approach_state = TSIC_STATE_NONE;

        if (use_route_corridor) {
            uint32_t route_cam_idxs[SC_MAX_ROUTE_HITS];
            size_t r_cnt = sc_route_query_forward_cams(
                db,
                in->route,
                veh_proj.seg_idx,
                veh_proj.s_m,
                SC_ROUTE_LOOKAHEAD_M,
                route_cam_idxs,
                SC_MAX_ROUTE_HITS);

            for (i = 0u; i < r_cnt; ++i) {
                uint32_t cam_idx = route_cam_idxs[i];
                const TcdbCamRecord *c = &db->cams[cam_idx];
                double route_dist_m = 0.0;
                double snap_lat_m = 0.0;
                double euclid_dist_m;

                if (c->cam_type == TCDB_CAM_AVERAGE_SPEED_CHECKPOINT) {
                    continue;
                }
                if (c->cam_type == TCDB_CAM_AVERAGE_SPEED_ENTRY) {
                    if (eng->zone_active && c->zone_idx == eng->active_zone_idx) {
                        continue;
                    }
                } else if (c->cam_type == TCDB_CAM_AVERAGE_SPEED_EXIT) {
                    if (!eng->zone_active || c->zone_idx != eng->active_zone_idx) {
                        continue;
                    }
                }

                if (!sc_route_snap_camera(
                        in->route, &veh_proj, SC_ROUTE_LOOKAHEAD_M, c, &route_dist_m, &snap_lat_m)) {
                    continue;
                }
                (void)snap_lat_m;

                euclid_dist_m = tcdb_distance_m(
                    in->lat_deg,
                    in->lon_deg,
                    (double)c->lat_e6 * 1e-6,
                    (double)c->lon_e6 * 1e-6);
                if (!parked_or_stationary_pins &&
                    eng->cfg.passed_pin_retain_ms == 0u &&
                    euclid_dist_m < SC_PIN_HIDE_DIST_M) {
                    continue;
                }

                if (pins_allowed) {
                    insert_bounded_pin_candidate(cands, &cand_n, cap, cam_idx, route_dist_m);
                }

                if (alerts_allowed) {
                    double thresh = approach_threshold_m_for(c, safe_speed_mps, eng->cfg.speed_scaled_approach);
                    uint8_t st = cam_to_approach_state(c->cam_type, eng->cfg.red_light_banner);
                    if (st != TSIC_STATE_NONE && route_dist_m <= thresh && route_dist_m < best_approach_dist) {
                        best_approach_dist = route_dist_m;
                        best_approach_idx = cam_idx;
                        best_approach_state = st;
                    }
                }
            }
        } else {
            for (i = 0u; i < hit_count; ++i) {
                const TcdbCamRecord *c = &db->cams[hits[i].cam_idx];
                double along_m, dist_m;
                double cam_lat = (double)c->lat_e6 * 1e-6;
                double cam_lon = (double)c->lon_e6 * 1e-6;
                double east_m, north_m, hx, hy;

                /* Never emit AVERAGE_SPEED_CHECKPOINT as a map pin */
                if (c->cam_type == TCDB_CAM_AVERAGE_SPEED_CHECKPOINT) {
                    continue;
                }

                /* Defect #4: suppress EXIT pin unless inside this zone; hide ENTRY when inside this zone */
                if (c->cam_type == TCDB_CAM_AVERAGE_SPEED_ENTRY) {
                    if (eng->zone_active && c->zone_idx == eng->active_zone_idx) {
                        continue;
                    }
                } else if (c->cam_type == TCDB_CAM_AVERAGE_SPEED_EXIT) {
                    if (!eng->zone_active || c->zone_idx != eng->active_zone_idx) {
                        continue;
                    }
                }

                latlon_delta_m(in->lat_deg, in->lon_deg, cam_lat, cam_lon, &east_m, &north_m);
                dist_m = hypot(east_m, north_m);

                if (parked_or_stationary_pins) {
                    /* Parked / stationary bench: show surrounding map pins (360 deg within 800 m), suppress banners & chimes */
                    if (pins_allowed && dist_m <= 800.0 && cand_n < SC_MAX_QUERY_HITS) {
                        cands[cand_n].cam_idx = hits[i].cam_idx;
                        cands[cand_n].dist_m = dist_m;
                        cand_n++;
                    }
                    continue;
                }

                if (!cam_bearing_matches(c, eff_heading)) {
                    continue;
                }
                /* Forward along vehicle heading */
                hx = sin(eff_heading * DEG_TO_RAD);
                hy = cos(eff_heading * DEG_TO_RAD);
                along_m = east_m * hx + north_m * hy;

                if (along_m <= 0.0) {
                    if (in_drive && !parked_or_stationary_pins &&
                        pins_allowed && eng->cfg.passed_pin_retain_ms > 0u) {
                        double behind_lat_m = fabs(east_m * (-hy) + north_m * hx);
                        if (was_prev_forward_cam(eng, hits[i].cam_idx, NULL) ||
                            (dist_m <= SC_PASSED_PIN_DETECT_M && behind_lat_m <= 35.0)) {
                            record_passed_pin(eng, hits[i].cam_idx, in->now_ms);
                        }
                    }
                    continue;
                }
                /* Hide < 25.0 m while driving only when passed-pin retention is disabled */
                if (eng->cfg.passed_pin_retain_ms == 0u && dist_m < SC_PIN_HIDE_DIST_M) {
                    continue;
                }

                {
                    double veh_lateral_m = fabs(east_m * (-hy) + north_m * hx);
                    bool pin_radius_ok = active_nav ? true : (dist_m <= free_drive_pin_radius_m(safe_speed_mps));
                    bool pin_cone_ok = free_drive_lateral_ok(
                        c, along_m, veh_lateral_m, safe_speed_mps, eff_heading, false);

                    if (pins_allowed && pin_radius_ok && pin_cone_ok && cand_n < SC_MAX_QUERY_HITS) {
                        cands[cand_n].cam_idx = hits[i].cam_idx;
                        cands[cand_n].dist_m = dist_m;
                        cand_n++;
                    }

                    /* Approach alert & audio evaluation (Drive only; independent of map zoom < 11 and overview mode) */
                    if (alerts_allowed) {
                        double thresh = approach_threshold_m_for(c, safe_speed_mps, eng->cfg.speed_scaled_approach);
                        uint8_t st = cam_to_approach_state(c->cam_type, eng->cfg.red_light_banner);
                        double g_along_m, g_lat_m, g_dist_m;
                        double alert_lat_cap = ((c->flags & TCDB_FLAG_SLIP_ROAD) != 0u)
                                                 ? 10.0
                                                 : (cam_is_bidir(c) ? 14.0 : 22.0);
                        gantry_frame_m(in->lat_deg, in->lon_deg, eff_heading, c, &g_along_m, &g_lat_m, &g_dist_m);
                        (void)g_along_m;
                        if (st != TSIC_STATE_NONE &&
                            g_lat_m <= alert_lat_cap &&
                            free_drive_lateral_ok(
                                c, along_m, veh_lateral_m, safe_speed_mps, eff_heading, true) &&
                            g_dist_m <= thresh &&
                            g_dist_m < best_approach_dist) {
                            best_approach_dist = g_dist_m;
                            best_approach_idx = hits[i].cam_idx;
                            best_approach_state = st;
                        }
                    }
                }
            }
        }

        if (in_drive && !parked_or_stationary_pins &&
            pins_allowed && eng->cfg.passed_pin_retain_ms > 0u) {
            for (i = 0u; i < eng->prev_forward_count; ++i) {
                uint32_t prev_cam = eng->prev_forward_cams[i];
                if (!cam_in_candidates(cands, cand_n, prev_cam) && prev_cam < db->header.cam_count) {
                    const TcdbCamRecord *pc = &db->cams[prev_cam];
                    double d_now = tcdb_distance_m(
                        in->lat_deg,
                        in->lon_deg,
                        (double)pc->lat_e6 * 1e-6,
                        (double)pc->lon_e6 * 1e-6);
                    if (eng->prev_forward_dists[i] <= SC_PASSED_PIN_DETECT_M ||
                        d_now <= SC_PASSED_PIN_DETECT_M) {
                        record_passed_pin(eng, prev_cam, in->now_ms);
                    }
                }
            }
        }

        if (pins_allowed) {
            uint32_t valid_passed[SC_PASSED_PIN_SLOTS];
            size_t valid_passed_n = 0u;
            size_t reserved_passed = 0u;
            size_t fwd_limit = cap;

            sort_pin_candidates(cands, cand_n);
            for (i = 0u; i < cand_n; ++i) {
                clear_passed_pin(eng, cands[i].cam_idx);
            }
            if (in_drive && !parked_or_stationary_pins) {
                size_t save_n = (cand_n < SC_MAX_VISIBLE_PINS) ? cand_n : SC_MAX_VISIBLE_PINS;
                eng->prev_forward_count = save_n;
                for (i = 0u; i < save_n; ++i) {
                    const TcdbCamRecord *sc = &db->cams[cands[i].cam_idx];
                    eng->prev_forward_cams[i] = cands[i].cam_idx;
                    eng->prev_forward_dists[i] = tcdb_distance_m(
                        in->lat_deg,
                        in->lon_deg,
                        (double)sc->lat_e6 * 1e-6,
                        (double)sc->lon_e6 * 1e-6);
                }
            }
            if (!is_reverse && eng->cfg.passed_pin_retain_ms > 0u) {
                for (i = 0u; i < SC_PASSED_PIN_SLOTS; ++i) {
                    const ScPassedPinSlot *ps = &eng->passed_pins[i];
                    const TcdbCamRecord *c;
                    if (!ps->active || ps->cam_idx >= db->header.cam_count) {
                        continue;
                    }
                    if (cam_in_candidates(cands, cand_n, ps->cam_idx)) {
                        continue;
                    }
                    c = &db->cams[ps->cam_idx];
                    if (c->cam_type == TCDB_CAM_AVERAGE_SPEED_CHECKPOINT) {
                        continue;
                    }
                    if (c->cam_type == TCDB_CAM_AVERAGE_SPEED_ENTRY &&
                        eng->zone_active && c->zone_idx == eng->active_zone_idx) {
                        continue;
                    }
                    if (c->cam_type == TCDB_CAM_AVERAGE_SPEED_EXIT &&
                        (!eng->zone_active || c->zone_idx != eng->active_zone_idx)) {
                        continue;
                    }
                    valid_passed[valid_passed_n++] = ps->cam_idx;
                }
            }
            reserved_passed = (valid_passed_n < 8u) ? valid_passed_n : 8u;
            if (reserved_passed > 0u && cand_n + reserved_passed > cap) {
                fwd_limit = (cap > reserved_passed) ? (cap - reserved_passed) : 0u;
            }
            out->pin_count = (cand_n < fwd_limit) ? cand_n : fwd_limit;
            for (i = 0u; i < out->pin_count; ++i) {
                const TcdbCamRecord *c = &db->cams[cands[i].cam_idx];
                out->pins[i].cam_idx = cands[i].cam_idx;
                out->pins[i].lat_e6 = c->lat_e6;
                out->pins[i].lon_e6 = c->lon_e6;
                out->pins[i].cam_type = c->cam_type;
                out->pins[i].speed_limit_mph = c->speed_limit_mph;
                out->pins[i].flags = c->flags;
                out->pins[i].dist_m = cands[i].dist_m;
            }
            for (i = 0u; i < valid_passed_n && out->pin_count < cap; ++i) {
                uint32_t p_idx = valid_passed[i];
                const TcdbCamRecord *c = &db->cams[p_idx];
                size_t slot_idx;
                if (cam_in_output_pins(out, p_idx)) {
                    continue;
                }
                slot_idx = out->pin_count++;
                out->pins[slot_idx].cam_idx = p_idx;
                out->pins[slot_idx].lat_e6 = c->lat_e6;
                out->pins[slot_idx].lon_e6 = c->lon_e6;
                out->pins[slot_idx].cam_type = c->cam_type;
                out->pins[slot_idx].speed_limit_mph = c->speed_limit_mph;
                out->pins[slot_idx].flags = c->flags;
                out->pins[slot_idx].dist_m = tcdb_distance_m(
                    in->lat_deg,
                    in->lon_deg,
                    (double)c->lat_e6 * 1e-6,
                    (double)c->lon_e6 * 1e-6);
            }
        }

        if (best_approach_idx != TCDB_NONE_U32) {
            const TcdbCamRecord *ac = &db->cams[best_approach_idx];
            double veh_mph = (safe_vapi_mph > 0.0)
                               ? safe_vapi_mph
                               : (safe_speed_mps * MPS_TO_MPH);
            double eval_mph = (isfinite(in->vapi_display_speed_mph) && in->vapi_display_speed_mph > 0.0)
                                ? in->vapi_display_speed_mph
                                : veh_mph;
            bool approach_is_var = (ac->cam_type == TCDB_CAM_VARIABLE ||
                                    (ac->flags & TCDB_FLAG_VARIABLE_LIMIT) != 0u ||
                                    ac->speed_limit_mph == 0u);
            uint8_t chime_limit_mph = (ac->speed_limit_mph > 0u)
                                        ? ac->speed_limit_mph
                                        : (out->zone_active ? out->current_limit_mph : 0u);
            uint8_t effective_limit_mph = chime_limit_mph;
            double margin_mph = (isfinite(eng->cfg.chime_overspeed_margin_mph) &&
                                 eng->cfg.chime_overspeed_margin_mph >= 0.0)
                                  ? eng->cfg.chime_overspeed_margin_mph
                                  : 1.0;
            bool chime_audio_ok = false;
            bool overspeed_ok = false;

            if (in->vapi_speed_limit_mph >= 5u && in->vapi_speed_limit_mph <= 100u) {
                if (effective_limit_mph > 0u && !approach_is_var &&
                    in->vapi_speed_limit_mph > effective_limit_mph &&
                    (uint8_t)(in->vapi_speed_limit_mph - effective_limit_mph) <= 20u) {
                    effective_limit_mph = in->vapi_speed_limit_mph;
                } else if (effective_limit_mph == 0u && !out->zone_active) {
                    effective_limit_mph = in->vapi_speed_limit_mph;
                }
            }

            if (eng->cfg.chime_mode == SC_CHIME_SPEED_ASSIST) {
                chime_audio_ok = true;
            } else if (eng->cfg.chime_mode == SC_CHIME_NAV) {
                chime_audio_ok = !in->mute_nav_vol &&
                                 safe_nav_vol > 0.0 &&
                                 (in->gui_chime_guidance || in->chime_in_voice_mode);
            }

            if (eng->cfg.chime_overspeed_only) {
                if (effective_limit_mph > 0u) {
                    overspeed_ok = (eval_mph > (double)effective_limit_mph + margin_mph);
                } else if (out->zone_active && out->overspeed) {
                    overspeed_ok = true;
                }
            } else {
                overspeed_ok = true;
            }

            out->approach_active = true;
            out->approach_state = best_approach_state;
            out->approach_cam_idx = best_approach_idx;
            out->approach_limit_mph = ac->speed_limit_mph;
            out->approach_dist_m = (best_approach_dist > 65535.0)
                                     ? 65535u
                                     : (uint16_t)llround(best_approach_dist);
            out->approach_is_variable = approach_is_var;
            banner_string_for_state(best_approach_state, out->banner_text, sizeof(out->banner_text));

            if (overview_mode) {
                /* Overview tracking modes (2/3) hide CID banner while keeping map pins
                 * and preserving banner_dismissed state + audio chimes (stock MCU2 rule). */
                out->banner_visible = false;
            } else if (eng->banner_dismissed &&
                       eng->dismissed_cam_idx == best_approach_idx &&
                       eng->dismissed_state == best_approach_state) {
                out->banner_visible = false;
            } else {
                eng->banner_dismissed = false;
                out->banner_visible = true;
            }

            if (chime_audio_ok &&
                overspeed_ok &&
                can_chime_for_cam(eng, best_approach_idx, in->now_ms)) {
                out->play_chime = true;
                out->chime_cam_idx = best_approach_idx;
                record_chime(eng, best_approach_idx, in->now_ms);
            }
        } else {
            eng->banner_dismissed = false;
        }
    } else {
        eng->banner_dismissed = false;
    }

    if (gps_ok) {
        eng->has_prev_pos = true;
        eng->prev_lat_deg = in->lat_deg;
        eng->prev_lon_deg = in->lon_deg;
    }
}

void sc_engine_dismiss_banner(ScEngine *eng, const ScEngineOutput *last_out)
{
    if (eng == NULL || last_out == NULL || !last_out->approach_active) {
        return;
    }
    eng->banner_dismissed = true;
    eng->dismissed_cam_idx = last_out->approach_cam_idx;
    eng->dismissed_state = last_out->approach_state;
}

void sc_engine_build_tsic(
    ScEngine *eng,
    const ScTelemetryInput *in,
    const ScEngineOutput *out,
    TsicPacket *out_pkt)
{
    uint16_t flags = 0u;
    if (eng == NULL || in == NULL || out == NULL || out_pkt == NULL) {
        return;
    }

    memset(out_pkt, 0, sizeof(*out_pkt));
    out_pkt->magic[0] = TSIC_MAGIC_0;
    out_pkt->magic[1] = TSIC_MAGIC_1;
    out_pkt->magic[2] = TSIC_MAGIC_2;
    out_pkt->magic[3] = TSIC_MAGIC_3;
    out_pkt->version = TSIC_VERSION;
    out_pkt->seq = ++eng->tsic_seq;
    out_pkt->ttl_ms = TSIC_DEFAULT_TTL_MS;

    if (out->zone_active) {
        flags |= TSIC_FLAG_ZONE_ACTIVE;
        if (out->no_entry_avg) {
            flags |= TSIC_FLAG_NO_ENTRY_AVG;
            out_pkt->avg_speed_x10_mph = 0u;
        } else {
            double safe_avg = (isfinite(out->avg_speed_mph) && out->avg_speed_mph > 0.0)
                                ? out->avg_speed_mph
                                : 0.0;
            double x10_floor = floor(safe_avg * 10.0);
            out_pkt->avg_speed_x10_mph = (x10_floor >= 65535.0) ? 65535u : (uint16_t)x10_floor;
        }
        if (out->overspeed) {
            flags |= TSIC_FLAG_OVERSPEED;
        }
        if (out->current_limit_mph > 0u) {
            flags &= (uint16_t)~TSIC_FLAG_LIMIT_VARIABLE;
            out_pkt->limit_mph = (uint16_t)out->current_limit_mph;
        } else if (!isfinite(out->effective_limit_mph) || out->effective_limit_mph <= 0.0) {
            flags |= TSIC_FLAG_LIMIT_VARIABLE;
            out_pkt->limit_mph = 0u;
        } else {
            double lim = out->effective_limit_mph;
            out_pkt->limit_mph = (lim > 65535.0) ? 65535u : (uint16_t)llround(lim);
        }
        out_pkt->remaining_m = out->remaining_m;
    }

    if (in->metric_dist) flags |= TSIC_FLAG_METRIC_DIST;
    if (in->night_mode)  flags |= TSIC_FLAG_NIGHT_MODE;
    if (in->dark_day)    flags |= TSIC_FLAG_DARK_DAY;
    if (in->use_en_gb)   flags |= TSIC_FLAG_EN_GB;

    if (out->approach_active) {
        flags |= TSIC_FLAG_APPROACH_ACTIVE;
        out_pkt->approach_state = out->approach_state;
        out_pkt->approach_limit_mph = out->approach_limit_mph;
        out_pkt->approach_dist_m = out->approach_dist_m;
    }

    out_pkt->flags = flags;
}

void sc_engine_build_tsip(
    ScEngine *eng,
    const ScTelemetryInput *in,
    const ScEngineOutput *out,
    TsipPacket *out_pkt)
{
    uint16_t flags = 0u;
    bool pins_enabled;
    size_t count = 0u;
    size_t i;

    if (eng == NULL || in == NULL || out == NULL || out_pkt == NULL) {
        return;
    }

    memset(out_pkt, 0, sizeof(*out_pkt));
    out_pkt->magic[0] = TSIP_MAGIC_0;
    out_pkt->magic[1] = TSIP_MAGIC_1;
    out_pkt->magic[2] = TSIP_MAGIC_2;
    out_pkt->magic[3] = TSIP_MAGIC_3;
    out_pkt->version = TSIP_VERSION;
    out_pkt->seq = ++eng->tsip_seq;
    out_pkt->ttl_ms = TSIC_DEFAULT_TTL_MS;

    if (in->night_mode) {
        flags |= TSIP_FLAG_NIGHT_MODE;
    }
    if (in->dark_day) {
        flags |= TSIP_FLAG_DARK_DAY;
    }
    if (in->nav_active_route_status == 2u) {
        flags |= TSIP_FLAG_ROUTE_ACTIVE;
    }
    out_pkt->flags = flags;

    pins_enabled = (in->nav_active_route_status == 2u) || eng->cfg.free_drive_enabled;
    if (pins_enabled && out->pin_count > 0u) {
        count = (out->pin_count > TSIP_MAX_PINS) ? TSIP_MAX_PINS : out->pin_count;
        if (count > SC_MAX_VISIBLE_PINS) {
            count = SC_MAX_VISIBLE_PINS;
        }
        out_pkt->pin_count = (uint8_t)count;
        for (i = 0u; i < count; ++i) {
            out_pkt->pins[i].lat_e6 = out->pins[i].lat_e6;
            out_pkt->pins[i].lon_e6 = out->pins[i].lon_e6;
            out_pkt->pins[i].cam_type = out->pins[i].cam_type;
        }
    }
}

size_t sc_deoverlap_screen_pins(
    const ScScreenPinIn *in_pins,
    size_t count,
    float min_px_dist,
    bool *out_keep)
{
    size_t i, j;
    size_t kept = 0u;

    if (in_pins == NULL || out_keep == NULL || count == 0u) {
        return 0u;
    }

    for (i = 0u; i < count; ++i) {
        out_keep[i] = false;
    }

    /* Route/distance-ordered greedy Manhattan suppression (|dx| + |dy| <= min_px_dist) */
    for (i = 0u; i < count; ++i) {
        bool overlap = false;
        if (!isfinite(in_pins[i].x) || !isfinite(in_pins[i].y)) {
            continue;
        }
        for (j = 0u; j < i; ++j) {
            if (out_keep[j]) {
                float dx = fabsf(in_pins[i].x - in_pins[j].x);
                float dy = fabsf(in_pins[i].y - in_pins[j].y);
                if ((dx + dy) <= min_px_dist) {
                    overlap = true;
                    break;
                }
            }
        }
        if (!overlap) {
            out_keep[i] = true;
            kept++;
        }
    }
    return kept;
}

void sc_format_avg_speed(
    double avg_mph,
    bool metric_dist,
    bool no_entry_avg,
    char *out_buf,
    size_t buf_sz)
{
    double disp;
    long val;

    if (out_buf == NULL || buf_sz == 0u) {
        return;
    }
    if (no_entry_avg || !isfinite(avg_mph)) {
        snprintf(out_buf, buf_sz, "--");
        return;
    }

    disp = (avg_mph > 0.0) ? avg_mph : 0.0;
    if (metric_dist) {
        disp *= 1.609344;
    }
    if (disp >= (double)LONG_MAX) {
        val = LONG_MAX;
    } else {
        val = (long)floor(disp);
        if (val < 0L) {
            val = 0L;
        }
    }
    snprintf(out_buf, buf_sz, "%ld", val);
}

void sc_format_remaining_loc(
    uint32_t remaining_m,
    bool metric_dist,
    bool use_en_gb,
    char *out_val,
    size_t val_sz,
    char *out_title,
    size_t title_sz)
{
    double dist_unit;

    if (metric_dist) {
        dist_unit = (double)remaining_m / 1000.0;
        if (out_title != NULL && title_sz > 0u) {
            snprintf(out_title, title_sz, "%s",
                     use_en_gb ? "Remaining Kilometres" : "Remaining Kilometers");
        }
    } else {
        dist_unit = (double)remaining_m / 1609.344;
        if (out_title != NULL && title_sz > 0u) {
            snprintf(out_title, title_sz, "Remaining Miles");
        }
    }

    if (out_val == NULL || val_sz == 0u) {
        return;
    }

    if (dist_unit >= 10.0) {
        long whole = (dist_unit >= (double)LONG_MAX) ? LONG_MAX : (long)floor(dist_unit);
        snprintf(out_val, val_sz, "%ld", whole);
    } else {
        long tenths = (long)floor(dist_unit * 10.0 + 0.5);
        if (tenths >= 100L) {
            snprintf(out_val, val_sz, "10");
        } else {
            snprintf(out_val, val_sz, "%ld.%ld", tenths / 10L, tenths % 10L);
        }
    }
}

void sc_format_remaining(
    uint32_t remaining_m,
    bool metric_dist,
    char *out_val,
    size_t val_sz,
    char *out_title,
    size_t title_sz)
{
    sc_format_remaining_loc(remaining_m, metric_dist, false, out_val, val_sz, out_title, title_sz);
}

void sc_format_limit(
    uint8_t limit_mph,
    bool is_variable,
    char *out_buf,
    size_t buf_sz)
{
    if (out_buf == NULL || buf_sz == 0u) {
        return;
    }
    if (limit_mph == 0u) {
        snprintf(out_buf, buf_sz, "%s", is_variable ? "VAR" : "--");
    } else {
        snprintf(out_buf, buf_sz, "%u", (unsigned)limit_mph);
    }
}
