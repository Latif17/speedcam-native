#ifndef SPEEDCAM_PB_WIRE_H
#define SPEEDCAM_PB_WIRE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SC_PB_MAX_ROAD_OBJECTS 128u
#define SC_PB_MAX_ALT_ROUTES     8u
#define SC_PB_MAX_DEPTH          8u
#define SC_PB_MAX_HIGH_FIELDS   16u

typedef struct {
    int32_t object_type;       /* RoadObject field 1 */
    int32_t object_category;   /* RoadObject field 6 (3 = SAFETY_CAMERA) */
    double  lat_deg;           /* field 2 -> LocationCoordinate field 1 (fixed64) */
    double  lon_deg;           /* field 2 -> LocationCoordinate field 2 (fixed64) */
    int32_t segment_index;     /* RoadObject field 3 */
    double  offset_m;          /* RoadObject field 7 (fixed64) */
    int32_t alert_seg_index;   /* field 8 -> RoadObjectAlert field 1 */
    double  alert_offset_m;    /* field 8 -> RoadObjectAlert field 2 (fixed64) */
    int32_t speed_limit;       /* field 5 -> RoadObjectMetadata field 1 */
    bool    has_coord;
    bool    has_speed_limit;
    bool    has_camera_id;     /* field 5 -> field 2 non-empty (value never copied) */
    bool    from_shadow;       /* true if sourced from field 22 or MPP field 3 */
} ScPbRoadObject;

typedef struct {
    bool     has_status;
    bool     has_primary_route;
    uint32_t primary_field18_total;
    uint32_t primary_field22_total;
    uint32_t primary_avg_speed_cam_count; /* Route.f6 -> valhalla TripDirections.f21 */
    uint32_t alt_route_count;
    uint32_t alt_field18_counts[SC_PB_MAX_ALT_ROUTES];
    uint32_t alt_field22_counts[SC_PB_MAX_ALT_ROUTES];
    uint64_t resp_fields_mask;
    uint64_t primary_route_fields_mask;
    uint32_t primary_route_high_count;
    uint32_t primary_route_high_fields[SC_PB_MAX_HIGH_FIELDS];
    uint8_t  primary_route_high_wtypes[SC_PB_MAX_HIGH_FIELDS];
    size_t   object_count;                /* capped at SC_PB_MAX_ROAD_OBJECTS */
    ScPbRoadObject objects[SC_PB_MAX_ROAD_OBJECTS];
} ScPbScanResult;

/* Zero-allocation bounded wire scanner for navigationservice.Response.
 * Returns 0 on success, -1 on invalid args or malformed protobuf wire input. */
int sc_pb_scan_nav_response(const uint8_t *buf, size_t len, ScPbScanResult *out);

/* Zero-allocation bounded wire scanner for navigationservice.ProbablePathResponse.
 * Returns 0 on success, -1 on invalid args or malformed protobuf wire input. */
int sc_pb_scan_probable_path_response(const uint8_t *buf, size_t len, ScPbScanResult *out);

/* Zero-allocation bounded top-level wire scanner for serialized RouteRequest bytes.
 * Never copies or inspects string/binary payloads; records fields_mask (<64) and f46 state. */
int sc_pb_scan_route_request(
    const uint8_t *buf,
    size_t len,
    uint64_t *out_fields_mask,
    bool *out_has_f46,
    uint64_t *out_f46_val);

#ifdef __cplusplus
}
#endif

#endif /* SPEEDCAM_PB_WIRE_H */
