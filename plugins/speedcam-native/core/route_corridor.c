#include "route_corridor.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define RC_DEG_TO_RAD (M_PI / 180.0)
#define RC_EARTH_R_M  6371000.0
#define RC_CELL_HASH_SLOTS 512u

static double rc_clamp(double v, double lo, double hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static double rc_norm_deg(double deg)
{
    double r = fmod(deg, 360.0);
    if (r < 0.0) {
        r += 360.0;
    }
    return r;
}

static double rc_angle_diff_deg(double a, double b)
{
    double d = fabs(rc_norm_deg(a) - rc_norm_deg(b));
    if (d > 180.0) {
        d = 360.0 - d;
    }
    return d;
}

static void rc_latlon_delta_m(
    double lat1,
    double lon1,
    double lat2,
    double lon2,
    double *east_m,
    double *north_m)
{
    double mean_lat = 0.5 * (lat1 + lat2) * RC_DEG_TO_RAD;
    *east_m = (lon2 - lon1) * RC_DEG_TO_RAD * cos(mean_lat) * RC_EARTH_R_M;
    *north_m = (lat2 - lat1) * RC_DEG_TO_RAD * RC_EARTH_R_M;
}

static bool rc_seg_geom(
    const ScRoutePolyline *route,
    size_t seg_idx,
    double lat_deg,
    double lon_deg,
    double *out_lat_d,
    double *out_s_m,
    double *out_tangent_deg)
{
    const ScRouteCoordE6 *a;
    const ScRouteCoordE6 *b;
    double alat, alon, blat, blon;
    double abx, aby, apx, apy, len2, t;
    double qx, qy, seg_len;

    if (route == NULL || seg_idx + 1u >= route->count) {
        return false;
    }

    a = &route->pts[seg_idx];
    b = &route->pts[seg_idx + 1u];
    alat = (double)a->lat_e6 * 1e-6;
    alon = (double)a->lon_e6 * 1e-6;
    blat = (double)b->lat_e6 * 1e-6;
    blon = (double)b->lon_e6 * 1e-6;

    rc_latlon_delta_m(alat, alon, blat, blon, &abx, &aby);
    len2 = abx * abx + aby * aby;
    if (len2 <= 1e-6) {
        return false;
    }

    rc_latlon_delta_m(alat, alon, lat_deg, lon_deg, &apx, &apy);
    t = rc_clamp((apx * abx + apy * aby) / len2, 0.0, 1.0);
    qx = t * abx;
    qy = t * aby;
    seg_len = (double)route->cum_m[seg_idx + 1u] - (double)route->cum_m[seg_idx];
    if (seg_len < 0.0) {
        seg_len = 0.0;
    }

    *out_lat_d = hypot(apx - qx, apy - qy);
    *out_s_m = (double)route->cum_m[seg_idx] + t * seg_len;
    *out_tangent_deg = rc_norm_deg(atan2(abx, aby) * (180.0 / M_PI));
    return true;
}

static bool rc_cam_is_bidir(const TcdbCamRecord *cam)
{
    return (cam->flags & TCDB_FLAG_BIDIRECTIONAL) != 0u ||
           cam->bearing_deg == TCDB_BEARING_BIDIR ||
           cam->bearing_tol_deg >= 180u;
}

static bool rc_cam_matches_tangent(const TcdbCamRecord *cam, double tangent_deg)
{
    bool is_slip;
    double tol;

    if (cam == NULL) {
        return false;
    }
    is_slip = ((cam->flags & TCDB_FLAG_SLIP_ROAD) != 0u);
    if (cam->bearing_deg == TCDB_BEARING_BIDIR || cam->bearing_tol_deg >= 180u) {
        return true;
    }
    tol = is_slip ? SC_ROUTE_SNAP_SLIP_BEARING_DEG : SC_ROUTE_SNAP_BEARING_DEG;
    if ((cam->flags & TCDB_FLAG_BIDIRECTIONAL) != 0u) {
        double fwd = (double)cam->bearing_deg;
        double rev = rc_norm_deg(fwd + 180.0);
        return rc_angle_diff_deg(tangent_deg, fwd) <= SC_ROUTE_SNAP_BEARING_DEG ||
               rc_angle_diff_deg(tangent_deg, rev) <= SC_ROUTE_SNAP_BEARING_DEG;
    }
    return rc_angle_diff_deg(tangent_deg, (double)cam->bearing_deg) <= tol;
}

static void rc_rebuild_merged(ScRouteSegBuffer *buf)
{
    size_t s;
    size_t total_unique = 0u;
    bool has_last = false;
    ScRouteCoordE6 last_pt = {0, 0};
    size_t out_n = 0u;
    size_t i;

    buf->merged.count = 0u;
    for (s = 0u; s < SC_ROUTE_MAX_SEGMENTS; ++s) {
        size_t cnt = buf->seg_count[s];
        if (cnt < 2u) {
            continue;
        }
        for (i = 0u; i < cnt; ++i) {
            ScRouteCoordE6 pt = buf->seg_pts[s][i];
            if (has_last && pt.lat_e6 == last_pt.lat_e6 && pt.lon_e6 == last_pt.lon_e6) {
                continue;
            }
            last_pt = pt;
            has_last = true;
            total_unique++;
        }
    }

    if (total_unique < 2u) {
        buf->merged.generation++;
        return;
    }

    if (total_unique <= SC_ROUTE_MAX_PTS) {
        has_last = false;
        for (s = 0u; s < SC_ROUTE_MAX_SEGMENTS; ++s) {
            size_t cnt = buf->seg_count[s];
            if (cnt < 2u) {
                continue;
            }
            for (i = 0u; i < cnt; ++i) {
                ScRouteCoordE6 pt = buf->seg_pts[s][i];
                if (has_last && pt.lat_e6 == last_pt.lat_e6 && pt.lon_e6 == last_pt.lon_e6) {
                    continue;
                }
                buf->merged.pts[out_n++] = pt;
                last_pt = pt;
                has_last = true;
            }
        }
    } else {
        /* Evenly decimate virtual flattened stream in O(N) without heap allocation. */
        size_t walk_seg = 0u;
        size_t walk_i = 0u;
        size_t walk_u_idx = 0u;
        bool walk_has_last = false;
        ScRouteCoordE6 walk_last = {0, 0};
        ScRouteCoordE6 walk_cur = {0, 0};
        bool walk_have_cur = false;
        size_t k;

        for (k = 0u; k < SC_ROUTE_MAX_PTS; ++k) {
            size_t target_idx = (k == SC_ROUTE_MAX_PTS - 1u)
                ? (total_unique - 1u)
                : (size_t)(((uint64_t)k * (uint64_t)(total_unique - 1u)) /
                           (uint64_t)(SC_ROUTE_MAX_PTS - 1u));

            while (!walk_have_cur || walk_u_idx < target_idx) {
                bool stepped = false;
                while (walk_seg < SC_ROUTE_MAX_SEGMENTS) {
                    size_t cnt = buf->seg_count[walk_seg];
                    if (cnt >= 2u && walk_i < cnt) {
                        ScRouteCoordE6 pt = buf->seg_pts[walk_seg][walk_i++];
                        if (walk_has_last &&
                            pt.lat_e6 == walk_last.lat_e6 &&
                            pt.lon_e6 == walk_last.lon_e6) {
                            continue;
                        }
                        if (!walk_have_cur) {
                            walk_have_cur = true;
                            walk_u_idx = 0u;
                        } else {
                            walk_u_idx++;
                        }
                        walk_cur = pt;
                        walk_last = pt;
                        walk_has_last = true;
                        stepped = true;
                        break;
                    }
                    walk_seg++;
                    walk_i = 0u;
                }
                if (!stepped) {
                    break;
                }
            }

            if (walk_have_cur &&
                (out_n == 0u ||
                 buf->merged.pts[out_n - 1u].lat_e6 != walk_cur.lat_e6 ||
                 buf->merged.pts[out_n - 1u].lon_e6 != walk_cur.lon_e6)) {
                buf->merged.pts[out_n++] = walk_cur;
            }
        }
    }

    if (out_n < 2u) {
        buf->merged.count = 0u;
        buf->merged.generation++;
        return;
    }

    buf->merged.count = out_n;
    buf->merged.cum_m[0] = 0.0f;
    for (i = 1u; i < out_n; ++i) {
        double d = tcdb_distance_m(
            (double)buf->merged.pts[i - 1u].lat_e6 * 1e-6,
            (double)buf->merged.pts[i - 1u].lon_e6 * 1e-6,
            (double)buf->merged.pts[i].lat_e6 * 1e-6,
            (double)buf->merged.pts[i].lon_e6 * 1e-6);
        buf->merged.cum_m[i] = buf->merged.cum_m[i - 1u] + (float)d;
    }
    buf->merged.generation++;
}

void sc_route_buf_init(ScRouteSegBuffer *buf)
{
    if (buf == NULL) {
        return;
    }
    memset(buf, 0, sizeof(*buf));
}

void sc_route_buf_clear(ScRouteSegBuffer *buf)
{
    uint32_t next_gen;
    if (buf == NULL) {
        return;
    }
    next_gen = buf->merged.generation + 1u;
    memset(buf, 0, sizeof(*buf));
    buf->merged.generation = next_gen;
}

void sc_route_buf_set_segment(
    ScRouteSegBuffer *buf,
    int trip_seg,
    const ScRouteCoordE6 *pts,
    size_t count)
{
    size_t out_n = 0u;
    size_t i;

    if (buf == NULL || trip_seg < 0 || (size_t)trip_seg >= SC_ROUTE_MAX_SEGMENTS) {
        return;
    }

    if (pts == NULL || count < 2u) {
        buf->seg_count[trip_seg] = 0u;
        rc_rebuild_merged(buf);
        return;
    }

    if (count <= SC_ROUTE_SEG_MAX_PTS) {
        for (i = 0u; i < count; ++i) {
            if (out_n == 0u ||
                buf->seg_pts[trip_seg][out_n - 1u].lat_e6 != pts[i].lat_e6 ||
                buf->seg_pts[trip_seg][out_n - 1u].lon_e6 != pts[i].lon_e6) {
                buf->seg_pts[trip_seg][out_n++] = pts[i];
            }
        }
    } else {
        for (i = 0u; i < SC_ROUTE_SEG_MAX_PTS; ++i) {
            size_t src_idx = (i == SC_ROUTE_SEG_MAX_PTS - 1u)
                ? (count - 1u)
                : (size_t)(((uint64_t)i * (uint64_t)(count - 1u)) /
                           (uint64_t)(SC_ROUTE_SEG_MAX_PTS - 1u));
            ScRouteCoordE6 pt = pts[src_idx];
            if (out_n == 0u ||
                buf->seg_pts[trip_seg][out_n - 1u].lat_e6 != pt.lat_e6 ||
                buf->seg_pts[trip_seg][out_n - 1u].lon_e6 != pt.lon_e6) {
                buf->seg_pts[trip_seg][out_n++] = pt;
            }
        }
    }

    if (out_n < 2u) {
        out_n = 0u;
    }
    buf->seg_count[trip_seg] = out_n;
    rc_rebuild_merged(buf);
}

static bool rc_scan_vehicle_range(
    const ScRoutePolyline *route,
    double lat_deg,
    double lon_deg,
    double heading_deg,
    bool has_heading,
    size_t s0,
    size_t s1,
    ScRouteProj *out)
{
    bool found_any = false;
    bool found_aligned = false;
    ScRouteProj best_any;
    ScRouteProj best_aligned;
    size_t s;

    memset(&best_any, 0, sizeof(best_any));
    memset(&best_aligned, 0, sizeof(best_aligned));

    for (s = s0; s <= s1; ++s) {
        double lat_d = 0.0;
        double s_m = 0.0;
        double tangent_deg = 0.0;
        if (!rc_seg_geom(route, s, lat_deg, lon_deg, &lat_d, &s_m, &tangent_deg)) {
            continue;
        }
        if (!found_any || lat_d < best_any.lateral_m) {
            found_any = true;
            best_any.valid = true;
            best_any.seg_idx = s;
            best_any.s_m = s_m;
            best_any.lateral_m = lat_d;
            best_any.tangent_deg = tangent_deg;
        }
        if (has_heading && rc_angle_diff_deg(heading_deg, tangent_deg) <= 90.0) {
            if (!found_aligned || lat_d < best_aligned.lateral_m) {
                found_aligned = true;
                best_aligned.valid = true;
                best_aligned.seg_idx = s;
                best_aligned.s_m = s_m;
                best_aligned.lateral_m = lat_d;
                best_aligned.tangent_deg = tangent_deg;
            }
        }
    }

    if (has_heading && found_aligned && best_aligned.lateral_m <= SC_ROUTE_VEHICLE_LOCK_M) {
        *out = best_aligned;
        return true;
    }
    if (found_any) {
        *out = best_any;
        return true;
    }
    return false;
}

void sc_route_project_vehicle(
    const ScRoutePolyline *route,
    double lat_deg,
    double lon_deg,
    double heading_deg,
    bool has_heading,
    size_t hint_seg,
    ScRouteProj *out)
{
    size_t max_seg;
    size_t local_s0;
    size_t local_s1;
    ScRouteProj best;
    bool have_best = false;

    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (route == NULL || route->count < 2u || !isfinite(lat_deg) || !isfinite(lon_deg)) {
        return;
    }

    max_seg = route->count - 2u;
    if (hint_seg > max_seg) {
        hint_seg = 0u;
    }
    local_s0 = (hint_seg >= 8u) ? (hint_seg - 8u) : 0u;
    local_s1 = (hint_seg + 24u <= max_seg) ? (hint_seg + 24u) : max_seg;

    have_best = rc_scan_vehicle_range(
        route, lat_deg, lon_deg, heading_deg, has_heading, local_s0, local_s1, &best);

    if (!have_best || best.lateral_m > SC_ROUTE_SNAP_LATERAL_M) {
        ScRouteProj full_best;
        if (rc_scan_vehicle_range(
                route, lat_deg, lon_deg, heading_deg, has_heading, 0u, max_seg, &full_best)) {
            if (!have_best || full_best.lateral_m < best.lateral_m) {
                best = full_best;
                have_best = true;
            }
        }
    }

    if (have_best && best.lateral_m <= SC_ROUTE_VEHICLE_LOCK_M) {
        *out = best;
        out->valid = true;
    }
}

static bool rc_cell_hash_insert(uint32_t *slots, uint32_t cell_id)
{
    uint32_t key = cell_id + 1u;
    uint32_t h = (cell_id * 2654435761u) & (RC_CELL_HASH_SLOTS - 1u);
    size_t probe;

    for (probe = 0u; probe < RC_CELL_HASH_SLOTS; ++probe) {
        uint32_t idx = (h + (uint32_t)probe) & (RC_CELL_HASH_SLOTS - 1u);
        uint32_t cur = slots[idx];
        if (cur == 0u) {
            slots[idx] = key;
            return true;
        }
        if (cur == key) {
            return false;
        }
    }
    return false;
}

size_t sc_route_query_forward_cams(
    const TcdbDb *db,
    const ScRoutePolyline *route,
    size_t start_seg,
    double vehicle_s_m,
    double lookahead_m,
    uint32_t *out_cam_idxs,
    size_t max_out)
{
    const TcdbHeader *h;
    uint32_t slots[RC_CELL_HASH_SLOTS];
    size_t visited_cells = 0u;
    size_t out_n = 0u;
    size_t s;
    double end_s_m;
    double cell_deg;
    double cell_lat_m;

    if (db == NULL || route == NULL || route->count < 2u ||
        out_cam_idxs == NULL || max_out == 0u ||
        start_seg >= route->count - 1u || !isfinite(vehicle_s_m) ||
        !isfinite(lookahead_m) || lookahead_m <= 0.0) {
        return 0u;
    }

    h = &db->header;
    if (h->cam_count == 0u || h->grid_rows == 0u || h->grid_cols == 0u || h->cell_size_e6 <= 0) {
        return 0u;
    }

    memset(slots, 0, sizeof(slots));
    end_s_m = vehicle_s_m + lookahead_m;
    cell_deg = (double)h->cell_size_e6 * 1e-6;
    cell_lat_m = cell_deg * 111194.9;

    for (s = start_seg; s + 1u < route->count; ++s) {
        double s_a = (double)route->cum_m[s];
        double s_b = (double)route->cum_m[s + 1u];
        const ScRouteCoordE6 *pa = &route->pts[s];
        const ScRouteCoordE6 *pb = &route->pts[s + 1u];
        double t0 = 0.0;
        double t1 = 1.0;
        double dlat_e6;
        double dlon_e6;
        double half_cell;
        size_t n_steps;
        size_t step_i;

        if (s > start_seg && s_a > end_s_m) {
            break;
        }
        if (s_b > s_a + 1e-3) {
            if (vehicle_s_m > s_a) {
                t0 = rc_clamp((vehicle_s_m - s_a) / (s_b - s_a), 0.0, 1.0);
            }
            if (end_s_m < s_b) {
                t1 = rc_clamp((end_s_m - s_a) / (s_b - s_a), 0.0, 1.0);
            }
        }
        if (t1 < t0) {
            t1 = t0;
        }

        dlat_e6 = fabs((double)(pb->lat_e6 - pa->lat_e6)) * (t1 - t0);
        dlon_e6 = fabs((double)(pb->lon_e6 - pa->lon_e6)) * (t1 - t0);
        half_cell = 0.5 * (double)h->cell_size_e6;
        if (half_cell < 1.0) {
            half_cell = 1.0;
        }
        n_steps = (size_t)ceil(fmax(dlat_e6, dlon_e6) / half_cell);
        if (n_steps < 1u) {
            n_steps = 1u;
        }

        for (step_i = 0u; step_i <= n_steps; ++step_i) {
            double frac = t0 + (t1 - t0) * ((double)step_i / (double)n_steps);
            double slat_e6 = (double)pa->lat_e6 + frac * (double)(pb->lat_e6 - pa->lat_e6);
            double slon_e6 = (double)pa->lon_e6 + frac * (double)(pb->lon_e6 - pa->lon_e6);
            double cos_lat = fmax(0.1, cos((slat_e6 * 1e-6) * RC_DEG_TO_RAD));
            double cell_lon_m = cell_lat_m * cos_lat;
            double frow = (slat_e6 - (double)h->lat_min_e6) / (double)h->cell_size_e6;
            double fcol = (slon_e6 - (double)h->lon_min_e6) / (double)h->cell_size_e6;
            double marg_r = 50.0 / cell_lat_m;
            double marg_c = 50.0 / cell_lon_m;
            double rr0 = floor(frow - marg_r);
            double rr1 = floor(frow + marg_r);
            double cc0 = floor(fcol - marg_c);
            double cc1 = floor(fcol + marg_c);
            int64_t r0, r1, c0, c1, r, c;

            if (rr1 < 0.0 || rr0 >= (double)h->grid_rows ||
                cc1 < 0.0 || cc0 >= (double)h->grid_cols) {
                continue;
            }
            r0 = (rr0 < 0.0) ? 0 : (int64_t)rr0;
            r1 = (rr1 >= (double)h->grid_rows) ? ((int64_t)h->grid_rows - 1) : (int64_t)rr1;
            c0 = (cc0 < 0.0) ? 0 : (int64_t)cc0;
            c1 = (cc1 >= (double)h->grid_cols) ? ((int64_t)h->grid_cols - 1) : (int64_t)cc1;

            for (r = r0; r <= r1; ++r) {
                for (c = c0; c <= c1; ++c) {
                    uint32_t cell_id = (uint32_t)((uint64_t)r * (uint64_t)h->grid_cols + (uint64_t)c);
                    uint32_t begin, end, idx;
                    if (visited_cells >= SC_ROUTE_MAX_VISITED_CELLS) {
                        return out_n;
                    }
                    if (!rc_cell_hash_insert(slots, cell_id)) {
                        continue;
                    }
                    visited_cells++;

                    begin = db->grid[cell_id];
                    end = db->grid[cell_id + 1u];
                    for (idx = begin; idx < end; ++idx) {
                        if (out_n < max_out) {
                            out_cam_idxs[out_n++] = idx;
                        } else {
                            return out_n;
                        }
                    }
                }
            }
        }
    }

    return out_n;
}

bool sc_route_snap_camera(
    const ScRoutePolyline *route,
    const ScRouteProj *veh_proj,
    double lookahead_m,
    const TcdbCamRecord *cam,
    double *out_route_dist_m,
    double *out_lateral_m)
{
    double cam_lat;
    double cam_lon;
    double end_s_m;
    size_t s;
    bool found = false;
    double best_s_m = 0.0;
    double best_lat_m = 1e18;
    double max_lat_m;

    if (route == NULL || veh_proj == NULL || !veh_proj->valid || cam == NULL ||
        route->count < 2u || !isfinite(lookahead_m) || lookahead_m <= 0.0) {
        return false;
    }

    if ((cam->flags & TCDB_FLAG_SLIP_ROAD) != 0u) {
        max_lat_m = SC_ROUTE_SNAP_SLIP_LATERAL_M;
    } else if (rc_cam_is_bidir(cam)) {
        max_lat_m = SC_ROUTE_SNAP_BIDIR_LATERAL_M;
    } else {
        max_lat_m = SC_ROUTE_SNAP_LATERAL_M;
    }

    cam_lat = (double)cam->lat_e6 * 1e-6;
    cam_lon = (double)cam->lon_e6 * 1e-6;
    end_s_m = veh_proj->s_m + lookahead_m;

    for (s = veh_proj->seg_idx; s + 1u < route->count; ++s) {
        double lat_d = 0.0;
        double s_m = 0.0;
        double tangent_deg = 0.0;

        if (s > veh_proj->seg_idx && (double)route->cum_m[s] > end_s_m) {
            break;
        }
        if (!rc_seg_geom(route, s, cam_lat, cam_lon, &lat_d, &s_m, &tangent_deg)) {
            continue;
        }
        if (s_m <= veh_proj->s_m || s_m > end_s_m) {
            continue;
        }
        if (lat_d > max_lat_m) {
            continue;
        }
        if (!rc_cam_matches_tangent(cam, tangent_deg)) {
            continue;
        }
        if (!found) {
            found = true;
            best_s_m = s_m;
            best_lat_m = lat_d;
        } else if (fabs(s_m - best_s_m) <= 60.0) {
            /* Refine best lateral snap within the same forward encounter cluster. */
            if (lat_d < best_lat_m) {
                best_s_m = s_m;
                best_lat_m = lat_d;
            }
        }
    }

    if (!found) {
        return false;
    }
    if (out_route_dist_m != NULL) {
        *out_route_dist_m = best_s_m - veh_proj->s_m;
    }
    if (out_lateral_m != NULL) {
        *out_lateral_m = best_lat_m;
    }
    return true;
}

double sc_route_compute_zone_cutoff_m(
    const TcdbDb *db,
    const TcdbZoneRecord *zone,
    uint16_t path_cursor,
    double s_now_m,
    const ScRoutePolyline *route,
    const ScRouteProj *veh_proj)
{
    uint16_t i;
    double total_len;
    double last_matched_s;
    bool all_matched = true;
    size_t scan_start;

    if (zone == NULL) {
        return 0.0;
    }
    total_len = (double)zone->total_length_m;
    if (db == NULL || route == NULL || veh_proj == NULL || !veh_proj->valid ||
        route->count < 2u || zone->path_count < 2u) {
        return total_len;
    }

    last_matched_s = (s_now_m > 0.0) ? s_now_m : 0.0;
    if (path_cursor >= zone->path_count) {
        path_cursor = 0u;
    }
    scan_start = (veh_proj->seg_idx > 0u) ? (veh_proj->seg_idx - 1u) : 0u;

    for (i = path_cursor; i < zone->path_count; ++i) {
        const TcdbZonePathNode *node = &db->zone_paths[zone->path_first + i];
        double node_s = (double)node->cum_dist_m;
        double nlat = (double)node->lat_e6 * 1e-6;
        double nlon = (double)node->lon_e6 * 1e-6;
        bool node_matched = false;
        size_t s;

        if (node_s <= s_now_m) {
            continue;
        }

        for (s = scan_start; s + 1u < route->count; ++s) {
            double lat_d = 0.0;
            double r_s = 0.0;
            double tangent_deg = 0.0;
            if (!rc_seg_geom(route, s, nlat, nlon, &lat_d, &r_s, &tangent_deg)) {
                continue;
            }
            if (r_s + 50.0 < veh_proj->s_m) {
                continue;
            }
            if (lat_d <= SC_ROUTE_ZONE_DEPART_LATERAL_M &&
                (node->bearing_deg >= 360u ||
                 rc_angle_diff_deg(tangent_deg, (double)node->bearing_deg) <= SC_ROUTE_SNAP_BEARING_DEG)) {
                node_matched = true;
                break;
            }
        }

        if (node_matched) {
            if (node_s > last_matched_s) {
                last_matched_s = node_s;
            }
        } else {
            all_matched = false;
            break;
        }
    }

    if (all_matched) {
        return total_len;
    }
    if (last_matched_s < total_len - 50.0) {
        return (last_matched_s >= s_now_m) ? last_matched_s : s_now_m;
    }
    return total_len;
}
