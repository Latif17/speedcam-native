#define _POSIX_C_SOURCE 200809L

#include "tcdb_reader.h"
#include "sha256.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define EARTH_RADIUS_M 6371000.0

static void set_err(TcdbError *out_err, TcdbError err)
{
    if (out_err != NULL) {
        *out_err = err;
    }
}

const char *tcdb_error_str(TcdbError err)
{
    switch (err) {
    case TCDB_OK: return "ok";
    case TCDB_ERR_INVALID_ARG: return "invalid argument";
    case TCDB_ERR_IO: return "i/o error";
    case TCDB_ERR_TRUNCATED: return "file truncated";
    case TCDB_ERR_BAD_MAGIC: return "bad magic";
    case TCDB_ERR_BAD_VERSION: return "unsupported version";
    case TCDB_ERR_BAD_HEADER_SIZE: return "bad header_size";
    case TCDB_ERR_BAD_ENDIAN: return "bad endian_magic";
    case TCDB_ERR_BAD_GRID: return "invalid grid geometry";
    case TCDB_ERR_ALIGNMENT: return "section offset unaligned";
    case TCDB_ERR_OVERFLOW: return "integer overflow in header counts/offsets";
    case TCDB_ERR_BOUNDS: return "section out of file bounds";
    case TCDB_ERR_BAD_SHA256: return "payload sha256 mismatch";
    case TCDB_ERR_NON_MONOTONIC_CSR: return "non-monotonic CSR grid index";
    case TCDB_ERR_BAD_CAM_LINK: return "invalid next_cam_idx link";
    case TCDB_ERR_BAD_ZONE_REF: return "invalid zone reference";
    case TCDB_ERR_BAD_ZONE_PATH: return "invalid zone_path bounds or non-monotonic cum_dist_m";
    case TCDB_ERR_BAD_CAM_TYPE: return "invalid cam_type";
    case TCDB_ERR_BAD_STRPOOL: return "invalid strpool offset";
    case TCDB_ERR_OOM: return "out of memory";
    default: return "unknown error";
    }
}

double tcdb_distance_m(double lat1_deg, double lon1_deg, double lat2_deg, double lon2_deg)
{
    double deg_to_rad = M_PI / 180.0;
    double lat1 = lat1_deg * deg_to_rad;
    double lat2 = lat2_deg * deg_to_rad;
    double dlat = (lat2_deg - lat1_deg) * deg_to_rad;
    double dlon = (lon2_deg - lon1_deg) * deg_to_rad;
    double mean_lat = 0.5 * (lat1 + lat2);
    double x = dlon * cos(mean_lat);
    double y = dlat;
    return EARTH_RADIUS_M * sqrt(x * x + y * y);
}

static bool mul_u64_overflow(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a == 0u || b == 0u) {
        *out = 0u;
        return false;
    }
    if (a > UINT64_MAX / b) {
        return true;
    }
    *out = a * b;
    return false;
}

static bool check_section_range(uint32_t off, uint64_t byte_len, size_t file_size, bool require_align4, TcdbError *err)
{
    uint64_t end_off;

    if (require_align4 && ((off & 3u) != 0u)) {
        *err = TCDB_ERR_ALIGNMENT;
        return false;
    }
    if ((uint64_t)off < TCDB_HEADER_SIZE) {
        *err = TCDB_ERR_BOUNDS;
        return false;
    }
    if (byte_len > (uint64_t)UINT32_MAX - (uint64_t)off) {
        *err = TCDB_ERR_OVERFLOW;
        return false;
    }
    end_off = (uint64_t)off + byte_len;
    if (end_off > (uint64_t)file_size) {
        *err = TCDB_ERR_BOUNDS;
        return false;
    }
    return true;
}

static int ct_memcmp_32(const uint8_t a[32], const uint8_t b[32])
{
    uint8_t diff = 0u;
    size_t i;
    for (i = 0; i < 32u; ++i) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return (int)diff;
}

static TcdbError validate_and_bind(TcdbDb *db, const uint8_t *base, size_t len)
{
    TcdbHeader hdr;
    uint64_t grid_cells;
    uint64_t grid_offsets_count;
    uint64_t grid_bytes;
    uint64_t cams_bytes;
    uint64_t zones_bytes;
    uint64_t zpaths_bytes;
    uint64_t strpool_bytes;
    uint8_t digest[32];
    TcdbError err = TCDB_OK;
    uint64_t i;

    if (len < TCDB_HEADER_SIZE) {
        return TCDB_ERR_TRUNCATED;
    }

    memcpy(&hdr, base, sizeof(hdr));

    if (hdr.magic[0] != TCDB_MAGIC_0 ||
        hdr.magic[1] != TCDB_MAGIC_1 ||
        hdr.magic[2] != TCDB_MAGIC_2 ||
        hdr.magic[3] != TCDB_MAGIC_3) {
        return TCDB_ERR_BAD_MAGIC;
    }
    if (hdr.format_version != TCDB_FORMAT_VERSION) {
        return TCDB_ERR_BAD_VERSION;
    }
    if (hdr.header_size != TCDB_HEADER_SIZE) {
        return TCDB_ERR_BAD_HEADER_SIZE;
    }
    if (hdr.endian_magic != TCDB_ENDIAN_MAGIC) {
        return TCDB_ERR_BAD_ENDIAN;
    }
    if (hdr.grid_rows == 0u || hdr.grid_cols == 0u || hdr.cell_size_e6 <= 0) {
        return TCDB_ERR_BAD_GRID;
    }

    if (mul_u64_overflow((uint64_t)hdr.grid_rows, (uint64_t)hdr.grid_cols, &grid_cells)) {
        return TCDB_ERR_OVERFLOW;
    }
    if (grid_cells >= UINT64_MAX) {
        return TCDB_ERR_OVERFLOW;
    }
    grid_offsets_count = grid_cells + 1u;
    if (mul_u64_overflow(grid_offsets_count, (uint64_t)sizeof(uint32_t), &grid_bytes)) {
        return TCDB_ERR_OVERFLOW;
    }
    if (mul_u64_overflow((uint64_t)hdr.cam_count, (uint64_t)sizeof(TcdbCamRecord), &cams_bytes) ||
        mul_u64_overflow((uint64_t)hdr.zone_count, (uint64_t)sizeof(TcdbZoneRecord), &zones_bytes) ||
        mul_u64_overflow((uint64_t)hdr.zone_path_count, (uint64_t)sizeof(TcdbZonePathNode), &zpaths_bytes)) {
        return TCDB_ERR_OVERFLOW;
    }
    strpool_bytes = (uint64_t)hdr.strpool_size;

    if (!check_section_range(hdr.off_grid, grid_bytes, len, true, &err) ||
        !check_section_range(hdr.off_cams, cams_bytes, len, true, &err) ||
        !check_section_range(hdr.off_zones, zones_bytes, len, true, &err) ||
        !check_section_range(hdr.off_zone_paths, zpaths_bytes, len, true, &err) ||
        !check_section_range(hdr.off_strpool, strpool_bytes, len, false, &err)) {
        return err;
    }

    /* Verify SHA-256 over payload [0x80 .. file_size) */
    sc_sha256(base + TCDB_HEADER_SIZE, len - TCDB_HEADER_SIZE, digest);
    if (ct_memcmp_32(digest, hdr.payload_sha256) != 0) {
        return TCDB_ERR_BAD_SHA256;
    }

    db->header = hdr;
    db->base = base;
    db->file_size = len;
    db->grid = (const uint32_t *)(const void *)(base + hdr.off_grid);
    db->cams = (const TcdbCamRecord *)(const void *)(base + hdr.off_cams);
    db->zones = (const TcdbZoneRecord *)(const void *)(base + hdr.off_zones);
    db->zone_paths = (const TcdbZonePathNode *)(const void *)(base + hdr.off_zone_paths);
    db->strpool = (const char *)(base + hdr.off_strpool);

    /* Validate CSR grid monotonicity */
    if (db->grid[0] != 0u) {
        return TCDB_ERR_NON_MONOTONIC_CSR;
    }
    for (i = 0u; i < grid_cells; ++i) {
        if (db->grid[i] > db->grid[i + 1u]) {
            return TCDB_ERR_NON_MONOTONIC_CSR;
        }
    }
    if (db->grid[grid_cells] != hdr.cam_count) {
        return TCDB_ERR_NON_MONOTONIC_CSR;
    }

    /* Validate camera links & zone refs (including cycle detection) */
    for (i = 0u; i < (uint64_t)hdr.cam_count; ++i) {
        const TcdbCamRecord *cam = &db->cams[i];
        if (cam->next_cam_idx != TCDB_NONE_U32) {
            uint32_t slow = (uint32_t)i;
            uint32_t fast = (uint32_t)i;
            if (cam->next_cam_idx >= hdr.cam_count || cam->next_cam_idx == (uint32_t)i) {
                return TCDB_ERR_BAD_CAM_LINK;
            }
            /* Floyd's tortoise-and-hare cycle check in O(1) memory */
            while (fast != TCDB_NONE_U32) {
                uint32_t next1 = db->cams[fast].next_cam_idx;
                if (next1 == TCDB_NONE_U32) {
                    break;
                }
                if (next1 >= hdr.cam_count) {
                    return TCDB_ERR_BAD_CAM_LINK;
                }
                fast = db->cams[next1].next_cam_idx;
                if (fast != TCDB_NONE_U32 && fast >= hdr.cam_count) {
                    return TCDB_ERR_BAD_CAM_LINK;
                }
                slow = db->cams[slow].next_cam_idx;
                if (fast != TCDB_NONE_U32 && slow == fast) {
                    return TCDB_ERR_BAD_CAM_LINK;
                }
            }
        }
        if (cam->zone_idx != TCDB_NONE_U16 && (uint32_t)cam->zone_idx >= hdr.zone_count) {
            return TCDB_ERR_BAD_ZONE_REF;
        }
        if (cam->cam_type > TCDB_CAM_AVERAGE_SPEED_ZONE) {
            return TCDB_ERR_BAD_CAM_TYPE;
        }
    }

    /* Validate zones, gantry chain length/ownership, & zone_paths */
    for (i = 0u; i < (uint64_t)hdr.zone_count; ++i) {
        const TcdbZoneRecord *z = &db->zones[i];
        uint32_t cur;
        uint32_t chain_len = 0u;
        uint16_t k;

        if (z->first_cam_idx != TCDB_NONE_U32 && z->first_cam_idx >= hdr.cam_count) {
            return TCDB_ERR_BAD_ZONE_REF;
        }
        cur = z->first_cam_idx;
        while (cur != TCDB_NONE_U32) {
            if (chain_len >= hdr.cam_count) {
                return TCDB_ERR_BAD_CAM_LINK;
            }
            if (db->cams[cur].zone_idx != (uint16_t)i) {
                return TCDB_ERR_BAD_ZONE_REF;
            }
            chain_len++;
            cur = db->cams[cur].next_cam_idx;
        }
        if (z->gantry_count > 0u && chain_len != (uint32_t)z->gantry_count) {
            return TCDB_ERR_BAD_CAM_LINK;
        }
        if (z->name_offset != TCDB_NONE_U32) {
            if (z->name_offset >= hdr.strpool_size) {
                return TCDB_ERR_BAD_STRPOOL;
            }
            if (memchr(db->strpool + z->name_offset, '\0', hdr.strpool_size - z->name_offset) == NULL) {
                return TCDB_ERR_BAD_STRPOOL;
            }
        }
        if ((uint64_t)z->path_first > (uint64_t)hdr.zone_path_count ||
            (uint64_t)z->path_count > (uint64_t)hdr.zone_path_count - (uint64_t)z->path_first) {
            return TCDB_ERR_BAD_ZONE_PATH;
        }
        for (k = 1u; k < z->path_count; ++k) {
            const TcdbZonePathNode *prev = &db->zone_paths[z->path_first + k - 1u];
            const TcdbZonePathNode *curr = &db->zone_paths[z->path_first + k];
            if (curr->cum_dist_m < prev->cum_dist_m) {
                return TCDB_ERR_BAD_ZONE_PATH;
            }
        }
    }

    return TCDB_OK;
}

TcdbDb *tcdb_open_memory_ex(const void *buf, size_t len, TcdbError *out_err)
{
    TcdbDb *db;
    TcdbError err;

    if (buf == NULL) {
        set_err(out_err, TCDB_ERR_INVALID_ARG);
        return NULL;
    }
    if ((((uintptr_t)buf) & 3u) != 0u) {
        set_err(out_err, TCDB_ERR_ALIGNMENT);
        return NULL;
    }

    db = (TcdbDb *)calloc(1u, sizeof(TcdbDb));
    if (db == NULL) {
        set_err(out_err, TCDB_ERR_OOM);
        return NULL;
    }

    db->is_mmap = false;
    err = validate_and_bind(db, (const uint8_t *)buf, len);
    if (err != TCDB_OK) {
        free(db);
        set_err(out_err, err);
        return NULL;
    }

    set_err(out_err, TCDB_OK);
    return db;
}

TcdbDb *tcdb_open_memory(const void *buf, size_t len)
{
    return tcdb_open_memory_ex(buf, len, NULL);
}

TcdbDb *tcdb_open_file_ex(const char *path, TcdbError *out_err)
{
    int fd;
    struct stat st;
    void *mapped;
    TcdbDb *db;
    TcdbError err;

    if (path == NULL) {
        set_err(out_err, TCDB_ERR_INVALID_ARG);
        return NULL;
    }

    fd = open(path, O_RDONLY);
    if (fd < 0) {
        set_err(out_err, TCDB_ERR_IO);
        return NULL;
    }

    if (fstat(fd, &st) != 0 || st.st_size < 0) {
        close(fd);
        set_err(out_err, TCDB_ERR_IO);
        return NULL;
    }

    if ((uint64_t)st.st_size < TCDB_HEADER_SIZE) {
        close(fd);
        set_err(out_err, TCDB_ERR_TRUNCATED);
        return NULL;
    }
    if ((uint64_t)st.st_size > (uint64_t)SIZE_MAX ||
        (uint64_t)st.st_size > (uint64_t)UINT32_MAX) {
        close(fd);
        set_err(out_err, TCDB_ERR_OVERFLOW);
        return NULL;
    }

    mapped = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    /* Immediately close FD so zero persistent FDs are held on MCU1 */
    close(fd);

    if (mapped == MAP_FAILED) {
        set_err(out_err, TCDB_ERR_IO);
        return NULL;
    }

    db = (TcdbDb *)calloc(1u, sizeof(TcdbDb));
    if (db == NULL) {
        munmap(mapped, (size_t)st.st_size);
        set_err(out_err, TCDB_ERR_OOM);
        return NULL;
    }

    db->is_mmap = true;
    err = validate_and_bind(db, (const uint8_t *)mapped, (size_t)st.st_size);
    if (err != TCDB_OK) {
        munmap(mapped, (size_t)st.st_size);
        free(db);
        set_err(out_err, err);
        return NULL;
    }

    set_err(out_err, TCDB_OK);
    return db;
}

TcdbDb *tcdb_open_file(const char *path)
{
    return tcdb_open_file_ex(path, NULL);
}

void tcdb_close(TcdbDb *db)
{
    if (db == NULL) {
        return;
    }
    if (db->is_mmap && db->base != NULL && db->file_size > 0u) {
        /* Safe cast away const for munmap of our own mmap region */
        munmap((void *)(uintptr_t)db->base, db->file_size);
    }
    free(db);
}

const char *tcdb_zone_name(const TcdbDb *db, const TcdbZoneRecord *zone)
{
    if (db == NULL || zone == NULL) {
        return "";
    }
    if (zone->name_offset == TCDB_NONE_U32 || zone->name_offset >= db->header.strpool_size) {
        return "";
    }
    return db->strpool + zone->name_offset;
}

size_t tcdb_query_radius(
    const TcdbDb *db,
    double lat_deg,
    double lon_deg,
    double radius_m,
    TcdbCamHit *out_hits,
    size_t max_out)
{
    const TcdbHeader *h;
    double lat_e6;
    double lon_e6;
    double cell_deg;
    double cell_lat_m;
    double cell_lon_m;
    int64_t center_row;
    int64_t center_col;
    int64_t d_row;
    int64_t d_col;
    int64_t r0, r1, c0, c1, r, c;
    size_t found = 0u;

    if (db == NULL || !isfinite(lat_deg) || !isfinite(lon_deg) ||
        !isfinite(radius_m) || radius_m < 0.0 || db->header.cam_count == 0u) {
        return 0u;
    }

    h = &db->header;
    lat_e6 = lat_deg * 1e6;
    lon_e6 = lon_deg * 1e6;
    cell_deg = (double)h->cell_size_e6 * 1e-6;
    cell_lat_m = cell_deg * 111194.9;
    double cos_lat = cos(lat_deg * (M_PI / 180.0));
    if (cos_lat < 0.1) {
        cos_lat = 0.1;
    }
    cell_lon_m = cell_lat_m * cos_lat;

    {
        double raw_row = floor((lat_e6 - (double)h->lat_min_e6) / (double)h->cell_size_e6);
        double raw_col = floor((lon_e6 - (double)h->lon_min_e6) / (double)h->cell_size_e6);
        double raw_drow = ceil(radius_m / cell_lat_m);
        double raw_dcol = ceil(radius_m / cell_lon_m);

        if (raw_drow > (double)h->grid_rows) raw_drow = (double)h->grid_rows;
        if (raw_dcol > (double)h->grid_cols) raw_dcol = (double)h->grid_cols;
        d_row = (int64_t)raw_drow;
        d_col = (int64_t)raw_dcol;
        if (d_row < 1) d_row = 1;
        if (d_col < 1) d_col = 1;

        if (raw_row + (double)d_row < 0.0 || raw_row - (double)d_row >= (double)h->grid_rows ||
            raw_col + (double)d_col < 0.0 || raw_col - (double)d_col >= (double)h->grid_cols) {
            return 0u;
        }
        center_row = (raw_row < -(double)h->grid_rows)
                       ? -(int64_t)h->grid_rows
                       : ((raw_row > 2.0 * (double)h->grid_rows) ? (int64_t)(2u * h->grid_rows) : (int64_t)raw_row);
        center_col = (raw_col < -(double)h->grid_cols)
                       ? -(int64_t)h->grid_cols
                       : ((raw_col > 2.0 * (double)h->grid_cols) ? (int64_t)(2u * h->grid_cols) : (int64_t)raw_col);
    }

    r0 = center_row - d_row;
    r1 = center_row + d_row;
    c0 = center_col - d_col;
    c1 = center_col + d_col;

    if (r1 < 0 || r0 >= (int64_t)h->grid_rows || c1 < 0 || c0 >= (int64_t)h->grid_cols) {
        return 0u;
    }
    if (r0 < 0) r0 = 0;
    if (r1 >= (int64_t)h->grid_rows) r1 = (int64_t)h->grid_rows - 1;
    if (c0 < 0) c0 = 0;
    if (c1 >= (int64_t)h->grid_cols) c1 = (int64_t)h->grid_cols - 1;

    for (r = r0; r <= r1; ++r) {
        for (c = c0; c <= c1; ++c) {
            uint64_t cell_id = (uint64_t)r * (uint64_t)h->grid_cols + (uint64_t)c;
            uint32_t begin = db->grid[cell_id];
            uint32_t end = db->grid[cell_id + 1u];
            uint32_t idx;

            for (idx = begin; idx < end; ++idx) {
                const TcdbCamRecord *cam = &db->cams[idx];
                double d = tcdb_distance_m(
                    lat_deg,
                    lon_deg,
                    (double)cam->lat_e6 * 1e-6,
                    (double)cam->lon_e6 * 1e-6);
                if (d <= radius_m) {
                    if (out_hits != NULL && found < max_out) {
                        out_hits[found].cam_idx = idx;
                        out_hits[found].dist_m = d;
                    }
                    found++;
                }
            }
        }
    }

    return found;
}
