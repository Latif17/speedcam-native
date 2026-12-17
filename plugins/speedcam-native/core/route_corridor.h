#ifndef SPEEDCAM_ROUTE_CORRIDOR_H
#define SPEEDCAM_ROUTE_CORRIDOR_H

#include "tcdb_reader.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SC_ROUTE_MAX_SEGMENTS          8u
#define SC_ROUTE_SEG_MAX_PTS           4096u
#define SC_ROUTE_MAX_PTS               8192u
#define SC_ROUTE_LOOKAHEAD_M           50000.0
#define SC_ROUTE_SNAP_LATERAL_M        20.0
#define SC_ROUTE_SNAP_BIDIR_LATERAL_M  14.0
#define SC_ROUTE_SNAP_SLIP_LATERAL_M   10.0
#define SC_ROUTE_VEHICLE_LOCK_M        60.0
#define SC_ROUTE_SNAP_BEARING_DEG      40.0
#define SC_ROUTE_SNAP_SLIP_BEARING_DEG 20.0
#define SC_ROUTE_ZONE_DEPART_LATERAL_M 40.0
#define SC_ROUTE_MAX_VISITED_CELLS     256u

typedef struct {
    int32_t lat_e6;
    int32_t lon_e6;
} ScRouteCoordE6;

typedef struct {
    ScRouteCoordE6 pts[SC_ROUTE_MAX_PTS];
    float cum_m[SC_ROUTE_MAX_PTS];
    size_t count;
    uint32_t generation;
} ScRoutePolyline;

typedef struct {
    ScRouteCoordE6 seg_pts[SC_ROUTE_MAX_SEGMENTS][SC_ROUTE_SEG_MAX_PTS];
    size_t seg_count[SC_ROUTE_MAX_SEGMENTS];
    ScRoutePolyline merged;
} ScRouteSegBuffer;

typedef struct {
    bool valid;
    size_t seg_idx;
    double s_m;
    double lateral_m;
    double tangent_deg;
} ScRouteProj;

void sc_route_buf_init(ScRouteSegBuffer *buf);
void sc_route_buf_clear(ScRouteSegBuffer *buf);
void sc_route_buf_set_segment(
    ScRouteSegBuffer *buf,
    int trip_seg,
    const ScRouteCoordE6 *pts,
    size_t count);

void sc_route_project_vehicle(
    const ScRoutePolyline *route,
    double lat_deg,
    double lon_deg,
    double heading_deg,
    bool has_heading,
    size_t hint_seg,
    ScRouteProj *out);

size_t sc_route_query_forward_cams(
    const TcdbDb *db,
    const ScRoutePolyline *route,
    size_t start_seg,
    double vehicle_s_m,
    double lookahead_m,
    uint32_t *out_cam_idxs,
    size_t max_out);

bool sc_route_snap_camera(
    const ScRoutePolyline *route,
    const ScRouteProj *veh_proj,
    double lookahead_m,
    const TcdbCamRecord *cam,
    double *out_route_dist_m,
    double *out_lateral_m);

double sc_route_compute_zone_cutoff_m(
    const TcdbDb *db,
    const TcdbZoneRecord *zone,
    uint16_t path_cursor,
    double s_now_m,
    const ScRoutePolyline *route,
    const ScRouteProj *veh_proj);

#ifdef __cplusplus
}
#endif

#endif /* SPEEDCAM_ROUTE_CORRIDOR_H */
