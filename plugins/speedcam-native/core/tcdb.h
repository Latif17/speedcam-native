#ifndef SPEEDCAM_TCDB_H
#define SPEEDCAM_TCDB_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__cplusplus)
#define TCDB_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#elif defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L)
#define TCDB_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#else
#define TCDB_STATIC_ASSERT(cond, msg) \
    typedef char tcdb_static_assert_##msg[(cond) ? 1 : -1]
#endif

#define TCDB_MAGIC_0 'T'
#define TCDB_MAGIC_1 'C'
#define TCDB_MAGIC_2 'D'
#define TCDB_MAGIC_3 'B'
#define TCDB_FORMAT_VERSION 2u
#define TCDB_HEADER_SIZE 128u
#define TCDB_ENDIAN_MAGIC 0x1234u
#define TCDB_NONE_U32 0xFFFFFFFFu
#define TCDB_NONE_U16 0xFFFFu
#define TCDB_BEARING_BIDIR 65535u

typedef enum {
    TCDB_CAM_UNKNOWN = 0,
    TCDB_CAM_FIXED = 1,
    TCDB_CAM_RED_LIGHT = 2,
    TCDB_CAM_RED_LIGHT_SPEED = 3,
    TCDB_CAM_AVERAGE_SPEED_ENTRY = 4,
    TCDB_CAM_AVERAGE_SPEED_CHECKPOINT = 5,
    TCDB_CAM_AVERAGE_SPEED_EXIT = 6,
    TCDB_CAM_VARIABLE = 7,
    TCDB_CAM_MOBILE_SPEED = 8,
    TCDB_CAM_MOBILE_ZONE_BEGIN = 9,
    TCDB_CAM_MOBILE_ZONE_END = 10,
    TCDB_CAM_DANGER_ZONE = 11,
    TCDB_CAM_DANGER_ZONE_BEGIN = 12,
    TCDB_CAM_DANGER_ZONE_END = 13,
    TCDB_CAM_AVERAGE_SPEED_ZONE = 14
} TcdbCamType;

typedef enum {
    TCDB_FLAG_DUAL_CARRIAGEWAY = 0x0001u,
    TCDB_FLAG_BIDIRECTIONAL = 0x0002u,
    TCDB_FLAG_SLIP_ROAD = 0x0004u,
    TCDB_FLAG_VARIABLE_LIMIT = 0x0008u,
    TCDB_FLAG_OVERRIDE_APPLIED = 0x0010u,
    TCDB_FLAG_HIGH_CONFIDENCE = 0x0020u,
    TCDB_FLAG_SPEED_INHERITED_FROM_WAY = 0x0040u,
    TCDB_FLAG_UNVERIFIED = 0x0080u
} TcdbCamFlags;

typedef enum {
    TCDB_AUTH_UNKNOWN = 0,
    TCDB_AUTH_TFL = 1,
    TCDB_AUTH_ESSEX = 2,
    TCDB_AUTH_NATIONAL_HIGHWAYS = 3,
    TCDB_AUTH_MET_POLICE = 4,
    TCDB_AUTH_OTHER_UK = 5
} TcdbAuthorityId;

typedef struct {
    char magic[4];                 /* 0x00: "TCDB" */
    uint16_t format_version;       /* 0x04: 2 */
    uint16_t header_size;          /* 0x06: 128 */
    uint64_t build_timestamp_utc;  /* 0x08 */
    uint16_t endian_magic;         /* 0x10: 0x1234 */
    uint16_t grid_rows;            /* 0x12 */
    uint16_t grid_cols;            /* 0x14 */
    uint16_t reserved0;            /* 0x16 */
    uint32_t cam_count;            /* 0x18 */
    uint32_t zone_count;           /* 0x1C */
    uint32_t zone_path_count;      /* 0x20 */
    uint32_t strpool_size;         /* 0x24 */
    int32_t lat_min_e6;            /* 0x28 */
    int32_t lon_min_e6;            /* 0x2C */
    int32_t cell_size_e6;          /* 0x30 */
    uint32_t flags;                /* 0x34 */
    uint32_t off_grid;             /* 0x38 */
    uint32_t off_cams;             /* 0x3C */
    uint32_t off_zones;            /* 0x40 */
    uint32_t off_zone_paths;       /* 0x44 */
    uint32_t off_strpool;          /* 0x48 */
    uint8_t reserved[20];          /* 0x4C..0x5F */
    uint8_t payload_sha256[32];    /* 0x60..0x7F */
} TcdbHeader;

typedef struct {
    int32_t lat_e6;                /* 0x00 */
    int32_t lon_e6;                /* 0x04 */
    uint32_t road_ref_hash;        /* 0x08 */
    uint32_t next_cam_idx;         /* 0x0C */
    uint16_t bearing_deg;          /* 0x10 */
    uint16_t flags;                /* 0x12 */
    uint16_t zone_idx;             /* 0x14 */
    uint16_t link_dist_m;          /* 0x16 */
    uint8_t cam_type;              /* 0x18 */
    uint8_t speed_limit_mph;       /* 0x19 */
    uint8_t bearing_tol_deg;       /* 0x1A */
    uint8_t gantry_seq;            /* 0x1B */
    uint8_t confidence;            /* 0x1C */
    uint8_t authority_id;          /* 0x1D */
    uint16_t reserved;             /* 0x1E */
} TcdbCamRecord;

typedef struct {
    uint32_t zone_id;              /* 0x00 */
    uint32_t total_length_m;       /* 0x04 */
    uint32_t first_cam_idx;        /* 0x08 */
    uint32_t name_offset;          /* 0x0C */
    uint16_t gantry_count;         /* 0x10 */
    uint8_t zone_limit_mph;        /* 0x12 */
    uint8_t authority_id;          /* 0x13 */
    uint8_t flags;                 /* 0x14 */
    uint8_t reserved0;             /* 0x15 */
    uint16_t path_count;           /* 0x16 */
    uint32_t path_first;           /* 0x18 */
    uint32_t reserved1;            /* 0x1C */
} TcdbZoneRecord;

typedef struct {
    int32_t lat_e6;                /* 0x00 */
    int32_t lon_e6;                /* 0x04 */
    uint32_t cum_dist_m;           /* 0x08 */
    uint16_t bearing_deg;          /* 0x0C */
    uint8_t speed_limit_mph;       /* 0x0E */
    uint8_t flags;                 /* 0x0F */
} TcdbZonePathNode;

TCDB_STATIC_ASSERT(sizeof(TcdbHeader) == 128u, "TcdbHeader must be 128 bytes");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, magic) == 0x00u, "header.magic offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, format_version) == 0x04u, "header.format_version offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, header_size) == 0x06u, "header.header_size offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, build_timestamp_utc) == 0x08u, "header.build_timestamp_utc offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, endian_magic) == 0x10u, "header.endian_magic offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, grid_rows) == 0x12u, "header.grid_rows offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, grid_cols) == 0x14u, "header.grid_cols offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, reserved0) == 0x16u, "header.reserved0 offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, cam_count) == 0x18u, "header.cam_count offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, zone_count) == 0x1Cu, "header.zone_count offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, zone_path_count) == 0x20u, "header.zone_path_count offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, strpool_size) == 0x24u, "header.strpool_size offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, lat_min_e6) == 0x28u, "header.lat_min_e6 offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, lon_min_e6) == 0x2Cu, "header.lon_min_e6 offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, cell_size_e6) == 0x30u, "header.cell_size_e6 offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, flags) == 0x34u, "header.flags offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, off_grid) == 0x38u, "header.off_grid offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, off_cams) == 0x3Cu, "header.off_cams offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, off_zones) == 0x40u, "header.off_zones offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, off_zone_paths) == 0x44u, "header.off_zone_paths offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, off_strpool) == 0x48u, "header.off_strpool offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, reserved) == 0x4Cu, "header.reserved offset");
TCDB_STATIC_ASSERT(offsetof(TcdbHeader, payload_sha256) == 0x60u, "header.payload_sha256 offset");

TCDB_STATIC_ASSERT(sizeof(TcdbCamRecord) == 32u, "TcdbCamRecord must be 32 bytes");
TCDB_STATIC_ASSERT(offsetof(TcdbCamRecord, lat_e6) == 0x00u, "cam.lat_e6 offset");
TCDB_STATIC_ASSERT(offsetof(TcdbCamRecord, lon_e6) == 0x04u, "cam.lon_e6 offset");
TCDB_STATIC_ASSERT(offsetof(TcdbCamRecord, road_ref_hash) == 0x08u, "cam.road_ref_hash offset");
TCDB_STATIC_ASSERT(offsetof(TcdbCamRecord, next_cam_idx) == 0x0Cu, "cam.next_cam_idx offset");
TCDB_STATIC_ASSERT(offsetof(TcdbCamRecord, bearing_deg) == 0x10u, "cam.bearing_deg offset");
TCDB_STATIC_ASSERT(offsetof(TcdbCamRecord, flags) == 0x12u, "cam.flags offset");
TCDB_STATIC_ASSERT(offsetof(TcdbCamRecord, zone_idx) == 0x14u, "cam.zone_idx offset");
TCDB_STATIC_ASSERT(offsetof(TcdbCamRecord, link_dist_m) == 0x16u, "cam.link_dist_m offset");
TCDB_STATIC_ASSERT(offsetof(TcdbCamRecord, cam_type) == 0x18u, "cam.cam_type offset");
TCDB_STATIC_ASSERT(offsetof(TcdbCamRecord, speed_limit_mph) == 0x19u, "cam.speed_limit_mph offset");
TCDB_STATIC_ASSERT(offsetof(TcdbCamRecord, bearing_tol_deg) == 0x1Au, "cam.bearing_tol_deg offset");
TCDB_STATIC_ASSERT(offsetof(TcdbCamRecord, gantry_seq) == 0x1Bu, "cam.gantry_seq offset");
TCDB_STATIC_ASSERT(offsetof(TcdbCamRecord, confidence) == 0x1Cu, "cam.confidence offset");
TCDB_STATIC_ASSERT(offsetof(TcdbCamRecord, authority_id) == 0x1Du, "cam.authority_id offset");
TCDB_STATIC_ASSERT(offsetof(TcdbCamRecord, reserved) == 0x1Eu, "cam.reserved offset");

TCDB_STATIC_ASSERT(sizeof(TcdbZoneRecord) == 32u, "TcdbZoneRecord must be 32 bytes");
TCDB_STATIC_ASSERT(offsetof(TcdbZoneRecord, zone_id) == 0x00u, "zone.zone_id offset");
TCDB_STATIC_ASSERT(offsetof(TcdbZoneRecord, total_length_m) == 0x04u, "zone.total_length_m offset");
TCDB_STATIC_ASSERT(offsetof(TcdbZoneRecord, first_cam_idx) == 0x08u, "zone.first_cam_idx offset");
TCDB_STATIC_ASSERT(offsetof(TcdbZoneRecord, name_offset) == 0x0Cu, "zone.name_offset offset");
TCDB_STATIC_ASSERT(offsetof(TcdbZoneRecord, gantry_count) == 0x10u, "zone.gantry_count offset");
TCDB_STATIC_ASSERT(offsetof(TcdbZoneRecord, zone_limit_mph) == 0x12u, "zone.zone_limit_mph offset");
TCDB_STATIC_ASSERT(offsetof(TcdbZoneRecord, authority_id) == 0x13u, "zone.authority_id offset");
TCDB_STATIC_ASSERT(offsetof(TcdbZoneRecord, flags) == 0x14u, "zone.flags offset");
TCDB_STATIC_ASSERT(offsetof(TcdbZoneRecord, reserved0) == 0x15u, "zone.reserved0 offset");
TCDB_STATIC_ASSERT(offsetof(TcdbZoneRecord, path_count) == 0x16u, "zone.path_count offset");
TCDB_STATIC_ASSERT(offsetof(TcdbZoneRecord, path_first) == 0x18u, "zone.path_first offset");
TCDB_STATIC_ASSERT(offsetof(TcdbZoneRecord, reserved1) == 0x1Cu, "zone.reserved1 offset");

TCDB_STATIC_ASSERT(sizeof(TcdbZonePathNode) == 16u, "TcdbZonePathNode must be 16 bytes");
TCDB_STATIC_ASSERT(offsetof(TcdbZonePathNode, lat_e6) == 0x00u, "znode.lat_e6 offset");
TCDB_STATIC_ASSERT(offsetof(TcdbZonePathNode, lon_e6) == 0x04u, "znode.lon_e6 offset");
TCDB_STATIC_ASSERT(offsetof(TcdbZonePathNode, cum_dist_m) == 0x08u, "znode.cum_dist_m offset");
TCDB_STATIC_ASSERT(offsetof(TcdbZonePathNode, bearing_deg) == 0x0Cu, "znode.bearing_deg offset");
TCDB_STATIC_ASSERT(offsetof(TcdbZonePathNode, speed_limit_mph) == 0x0Eu, "znode.speed_limit_mph offset");
TCDB_STATIC_ASSERT(offsetof(TcdbZonePathNode, flags) == 0x0Fu, "znode.flags offset");

#ifdef __cplusplus
}
#endif

#endif /* SPEEDCAM_TCDB_H */
