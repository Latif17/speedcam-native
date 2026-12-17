#ifndef SPEEDCAM_TCDB_READER_H
#define SPEEDCAM_TCDB_READER_H

#include "tcdb.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TCDB_OK = 0,
    TCDB_ERR_INVALID_ARG = -1,
    TCDB_ERR_IO = -2,
    TCDB_ERR_TRUNCATED = -3,
    TCDB_ERR_BAD_MAGIC = -4,
    TCDB_ERR_BAD_VERSION = -5,
    TCDB_ERR_BAD_HEADER_SIZE = -6,
    TCDB_ERR_BAD_ENDIAN = -7,
    TCDB_ERR_BAD_GRID = -8,
    TCDB_ERR_ALIGNMENT = -9,
    TCDB_ERR_OVERFLOW = -10,
    TCDB_ERR_BOUNDS = -11,
    TCDB_ERR_BAD_SHA256 = -12,
    TCDB_ERR_NON_MONOTONIC_CSR = -13,
    TCDB_ERR_BAD_CAM_LINK = -14,
    TCDB_ERR_BAD_ZONE_REF = -15,
    TCDB_ERR_BAD_ZONE_PATH = -16,
    TCDB_ERR_BAD_CAM_TYPE = -17,
    TCDB_ERR_BAD_STRPOOL = -18,
    TCDB_ERR_OOM = -19
} TcdbError;

typedef struct {
    TcdbHeader header;
    const uint8_t *base;
    size_t file_size;
    bool is_mmap;

    const uint32_t *grid;
    const TcdbCamRecord *cams;
    const TcdbZoneRecord *zones;
    const TcdbZonePathNode *zone_paths;
    const char *strpool;
} TcdbDb;

typedef struct {
    uint32_t cam_idx;
    double dist_m;
} TcdbCamHit;

const char *tcdb_error_str(TcdbError err);

/* Opens a .tcdb file via mmap(PROT_READ, MAP_PRIVATE) and immediately closes
 * the file descriptor so zero persistent FDs are held. Validates full header,
 * bounds, alignment, SHA-256 payload digest, CSR monotonicity, and record links. */
TcdbDb *tcdb_open_file(const char *path);
TcdbDb *tcdb_open_file_ex(const char *path, TcdbError *out_err);

/* Binds and validates an in-memory .tcdb buffer (does not copy `buf`; caller
 * must keep `buf` alive until `tcdb_close`). */
TcdbDb *tcdb_open_memory(const void *buf, size_t len);
TcdbDb *tcdb_open_memory_ex(const void *buf, size_t len, TcdbError *out_err);

void tcdb_close(TcdbDb *db);

/* Safe string lookup into strpool (returns "" if offset invalid). */
const char *tcdb_zone_name(const TcdbDb *db, const TcdbZoneRecord *zone);

/* O(1) spatial query over 3x3 (or larger if radius_m exceeds cell size) CSR cells.
 * Writes up to `max_out` matches into `out_hits` (if non-NULL). Returns total
 * matched count (may exceed `max_out` if truncated). Zero heap allocations. */
size_t tcdb_query_radius(
    const TcdbDb *db,
    double lat_deg,
    double lon_deg,
    double radius_m,
    TcdbCamHit *out_hits,
    size_t max_out);

/* Fast equirectangular distance in meters (accurate to <0.5% over <=20 km). */
double tcdb_distance_m(double lat1_deg, double lon1_deg, double lat2_deg, double lon2_deg);

#ifdef __cplusplus
}
#endif

#endif /* SPEEDCAM_TCDB_READER_H */
