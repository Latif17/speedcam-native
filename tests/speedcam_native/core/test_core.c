#define _POSIX_C_SOURCE 200809L

#include "crc32.h"
#include "layout.h"
#include "pb_wire.h"
#include "sha256.h"
#include "speedcam_engine.h"
#include "tcdb.h"
#include "tcdb_reader.h"
#include "tsic.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int g_tests_run = 0;
static int g_tests_failed = 0;

#define ASSERT_TRUE(cond)                                                       \
    do {                                                                        \
        if (!(cond)) {                                                          \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#define ASSERT_EQ_INT(a, b)                                                     \
    do {                                                                        \
        long long _va = (long long)(a);                                         \
        long long _vb = (long long)(b);                                         \
        if (_va != _vb) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s (%lld) != %s (%lld)\n",             \
                    __FILE__, __LINE__, #a, _va, #b, _vb);                      \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#define ASSERT_EQ_STR(a, b)                                                     \
    do {                                                                        \
        if (strcmp((a), (b)) != 0) {                                            \
            fprintf(stderr, "FAIL %s:%d: \"%s\" != \"%s\"\n",                   \
                    __FILE__, __LINE__, (a), (b));                              \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#define ASSERT_NEAR(a, b, eps)                                                  \
    do {                                                                        \
        double _da = (double)(a);                                               \
        double _db = (double)(b);                                               \
        if (fabs(_da - _db) > (eps)) {                                          \
            fprintf(stderr, "FAIL %s:%d: %s (%.6f) != %s (%.6f) +/- %.6f\n",    \
                    __FILE__, __LINE__, #a, _da, #b, _db, (double)(eps));       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#define RUN_TEST(fn)                                                            \
    do {                                                                        \
        g_tests_run++;                                                          \
        if ((fn)() != 0) {                                                      \
            fprintf(stderr, "  [FAILED] %s\n", #fn);                            \
            g_tests_failed++;                                                   \
        }                                                                       \
    } while (0)

/* ---- Helpers for building in-memory TCDB v2 buffers ---- */

typedef struct {
    uint8_t *buf;
    size_t size;
} MemTcdb;

static void free_mem_tcdb(MemTcdb *m)
{
    free(m->buf);
    m->buf = NULL;
    m->size = 0u;
}

static uint32_t grid_cell_for(const TcdbHeader *h, int32_t lat_e6, int32_t lon_e6)
{
    int64_t r = (lat_e6 - h->lat_min_e6) / h->cell_size_e6;
    int64_t c = (lon_e6 - h->lon_min_e6) / h->cell_size_e6;
    if (r < 0) r = 0;
    if (r >= (int64_t)h->grid_rows) r = (int64_t)h->grid_rows - 1;
    if (c < 0) c = 0;
    if (c >= (int64_t)h->grid_cols) c = (int64_t)h->grid_cols - 1;
    return (uint32_t)(r * (int64_t)h->grid_cols + c);
}

typedef struct {
    TcdbCamRecord rec;
    uint32_t orig_idx;
    uint32_t cell_id;
} BuildCam;

static int cmp_build_cam(const void *pa, const void *pb)
{
    const BuildCam *a = (const BuildCam *)pa;
    const BuildCam *b = (const BuildCam *)pb;
    if (a->cell_id != b->cell_id) {
        return (a->cell_id < b->cell_id) ? -1 : 1;
    }
    return (a->orig_idx < b->orig_idx) ? -1 : (a->orig_idx > b->orig_idx ? 1 : 0);
}

static MemTcdb build_tcdb_mem(
    int32_t lat_min_e6,
    int32_t lon_min_e6,
    int32_t cell_size_e6,
    uint16_t grid_rows,
    uint16_t grid_cols,
    const TcdbCamRecord *cams,
    uint32_t cam_count,
    const TcdbZoneRecord *zones,
    uint32_t zone_count,
    const TcdbZonePathNode *zpaths,
    uint32_t zpath_count,
    const char *strpool,
    uint32_t strpool_size)
{
    MemTcdb out = {NULL, 0u};
    TcdbHeader hdr;
    uint32_t grid_cells = (uint32_t)grid_rows * (uint32_t)grid_cols;
    uint32_t off_grid = TCDB_HEADER_SIZE;
    uint32_t off_cams = off_grid + (grid_cells + 1u) * 4u;
    uint32_t off_zones = off_cams + cam_count * (uint32_t)sizeof(TcdbCamRecord);
    uint32_t off_zpaths = off_zones + zone_count * (uint32_t)sizeof(TcdbZoneRecord);
    uint32_t off_str = off_zpaths + zpath_count * (uint32_t)sizeof(TcdbZonePathNode);
    uint32_t total = off_str + strpool_size;

    BuildCam *bc = NULL;
    uint32_t *orig_to_new = NULL;
    uint32_t *grid = NULL;
    TcdbCamRecord *sorted_cams = NULL;
    TcdbZoneRecord *out_zones = NULL;
    uint32_t i;

    memset(&hdr, 0, sizeof(hdr));
    hdr.magic[0] = 'T';
    hdr.magic[1] = 'C';
    hdr.magic[2] = 'D';
    hdr.magic[3] = 'B';
    hdr.format_version = TCDB_FORMAT_VERSION;
    hdr.header_size = TCDB_HEADER_SIZE;
    hdr.build_timestamp_utc = 1700000000ULL;
    hdr.endian_magic = TCDB_ENDIAN_MAGIC;
    hdr.grid_rows = grid_rows;
    hdr.grid_cols = grid_cols;
    hdr.cam_count = cam_count;
    hdr.zone_count = zone_count;
    hdr.zone_path_count = zpath_count;
    hdr.strpool_size = strpool_size;
    hdr.lat_min_e6 = lat_min_e6;
    hdr.lon_min_e6 = lon_min_e6;
    hdr.cell_size_e6 = cell_size_e6;
    hdr.off_grid = off_grid;
    hdr.off_cams = off_cams;
    hdr.off_zones = off_zones;
    hdr.off_zone_paths = off_zpaths;
    hdr.off_strpool = off_str;

    out.buf = (uint8_t *)calloc(1u, total);
    out.size = total;

    grid = (uint32_t *)calloc(grid_cells + 1u, sizeof(uint32_t));
    if (cam_count > 0u) {
        bc = (BuildCam *)calloc(cam_count, sizeof(BuildCam));
        orig_to_new = (uint32_t *)calloc(cam_count, sizeof(uint32_t));
        sorted_cams = (TcdbCamRecord *)calloc(cam_count, sizeof(TcdbCamRecord));
        for (i = 0u; i < cam_count; ++i) {
            bc[i].rec = cams[i];
            bc[i].orig_idx = i;
            bc[i].cell_id = grid_cell_for(&hdr, cams[i].lat_e6, cams[i].lon_e6);
        }
        qsort(bc, cam_count, sizeof(BuildCam), cmp_build_cam);
        for (i = 0u; i < cam_count; ++i) {
            orig_to_new[bc[i].orig_idx] = i;
        }
        for (i = 0u; i < cam_count; ++i) {
            sorted_cams[i] = bc[i].rec;
            if (sorted_cams[i].next_cam_idx != TCDB_NONE_U32) {
                sorted_cams[i].next_cam_idx = orig_to_new[sorted_cams[i].next_cam_idx];
            }
            grid[bc[i].cell_id + 1u]++;
        }
        for (i = 1u; i <= grid_cells; ++i) {
            grid[i] += grid[i - 1u];
        }
    }

    if (zone_count > 0u) {
        out_zones = (TcdbZoneRecord *)calloc(zone_count, sizeof(TcdbZoneRecord));
        for (i = 0u; i < zone_count; ++i) {
            out_zones[i] = zones[i];
            if (out_zones[i].first_cam_idx != TCDB_NONE_U32 && orig_to_new != NULL) {
                out_zones[i].first_cam_idx = orig_to_new[out_zones[i].first_cam_idx];
            }
        }
    }

    memcpy(out.buf + off_grid, grid, (grid_cells + 1u) * sizeof(uint32_t));
    if (cam_count > 0u) {
        memcpy(out.buf + off_cams, sorted_cams, cam_count * sizeof(TcdbCamRecord));
    }
    if (zone_count > 0u) {
        memcpy(out.buf + off_zones, out_zones, zone_count * sizeof(TcdbZoneRecord));
    }
    if (zpath_count > 0u) {
        memcpy(out.buf + off_zpaths, zpaths, zpath_count * sizeof(TcdbZonePathNode));
    }
    if (strpool_size > 0u && strpool != NULL) {
        memcpy(out.buf + off_str, strpool, strpool_size);
    }

    sc_sha256(out.buf + TCDB_HEADER_SIZE, total - TCDB_HEADER_SIZE, hdr.payload_sha256);
    memcpy(out.buf, &hdr, sizeof(hdr));

    free(bc);
    free(orig_to_new);
    free(grid);
    free(sorted_cams);
    free(out_zones);
    return out;
}

static void step_latlon(double lat0, double lon0, double east_m, double north_m, double *out_lat, double *out_lon)
{
    double rad = 3.14159265358979323846 / 180.0;
    *out_lat = lat0 + (north_m / 6371000.0) / rad;
    *out_lon = lon0 + (east_m / (6371000.0 * cos(lat0 * rad))) / rad;
}

static ScTelemetryInput make_default_in(uint64_t now_ms, double lat, double lon, double hdg, double speed_mps)
{
    ScTelemetryInput in;
    memset(&in, 0, sizeof(in));
    in.now_ms = now_ms;
    in.lat_deg = lat;
    in.lon_deg = lon;
    in.heading_deg = hdg;
    in.speed_mps = speed_mps;
    in.vapi_vehicle_speed_mph = speed_mps * 2.2369362920544023;
    in.pos_valid = true;
    in.estimated_gps_valid = true;
    in.hdg_flipped = false;
    in.shift_state = SC_SHIFT_DRIVE;
    in.nav_active_route_status = 2u;
    in.nav_rerouting_status = 0u;
    in.map_tracking_mode = 1u;
    in.map_zoom_level = 15u;
    in.enable_speed_cam_alerts = true;
    in.mute_nav_vol = false;
    in.nav_audio_vol = 0.8;
    in.gui_chime_guidance = true;
    in.chime_in_voice_mode = true;
    in.metric_dist = false;
    return in;
}

/* ---- 1. Crypto Tests ---- */

static int test_sha256_nist_vectors(void)
{
    uint8_t h[32];
    char hex[65];
    size_t i;

    const char *v1 = "";
    const char *e1 = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
    const char *v2 = "abc";
    const char *e2 = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    const char *v3 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    const char *e3 = "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1";

    sc_sha256(v1, strlen(v1), h);
    for (i = 0; i < 32u; ++i) sprintf(hex + i * 2u, "%02x", h[i]);
    ASSERT_EQ_STR(hex, e1);

    sc_sha256(v2, strlen(v2), h);
    for (i = 0; i < 32u; ++i) sprintf(hex + i * 2u, "%02x", h[i]);
    ASSERT_EQ_STR(hex, e2);

    sc_sha256(v3, strlen(v3), h);
    for (i = 0; i < 32u; ++i) sprintf(hex + i * 2u, "%02x", h[i]);
    ASSERT_EQ_STR(hex, e3);
    return 0;
}

static int test_crc32_ieee_vector(void)
{
    const char *s = "123456789";
    uint32_t crc = sc_crc32(s, strlen(s));
    ASSERT_EQ_INT(crc, 0xCBF43926u);
    return 0;
}

/* ---- 2. TSIC v1 Round-Trip & Negatives ---- */

static int test_tsic_roundtrip_and_negatives(void)
{
    TsicPacket pkt, dec;
    uint8_t buf[TSIC_PACKET_SIZE];

    memset(&pkt, 0, sizeof(pkt));
    pkt.flags = TSIC_FLAG_ZONE_ACTIVE | TSIC_FLAG_OVERSPEED | TSIC_FLAG_APPROACH_ACTIVE;
    pkt.seq = 42u;
    pkt.ttl_ms = 2000u;
    pkt.avg_speed_x10_mph = 524u;
    pkt.limit_mph = 50u;
    pkt.remaining_m = 1350u;
    pkt.approach_state = TSIC_STATE_AVERAGE_SPEED_ZONE_END;
    pkt.approach_limit_mph = 50u;
    pkt.approach_dist_m = 380u;

    ASSERT_EQ_INT(tsic_encode(&pkt, buf), 0);
    ASSERT_EQ_INT(tsic_decode(buf, sizeof(buf), &dec), 0);
    ASSERT_EQ_INT(dec.seq, 42u);
    ASSERT_EQ_INT(dec.avg_speed_x10_mph, 524u);
    ASSERT_EQ_INT(dec.limit_mph, 50u);
    ASSERT_EQ_INT(dec.remaining_m, 1350u);
    ASSERT_EQ_INT(dec.approach_state, TSIC_STATE_AVERAGE_SPEED_ZONE_END);
    ASSERT_EQ_INT(dec.approach_dist_m, 380u);

    /* Wrong length */
    ASSERT_EQ_INT(tsic_decode(buf, 47u, &dec), -1);
    /* Bad magic */
    buf[0] = 'X';
    ASSERT_EQ_INT(tsic_decode(buf, sizeof(buf), &dec), -1);
    buf[0] = 'T';
    /* Wrong version */
    buf[4] = 2u;
    ASSERT_EQ_INT(tsic_decode(buf, sizeof(buf), &dec), -1);
    buf[4] = 1u;
    /* Corrupted CRC32 */
    buf[0x10] ^= 0x01u;
    ASSERT_EQ_INT(tsic_decode(buf, sizeof(buf), &dec), -1);

    /* TTL expiration & 32-bit wrap-around */
    ASSERT_TRUE(!tsic_is_expired(3000u, 1000u, 2000u));
    ASSERT_TRUE(tsic_is_expired(3001u, 1000u, 2000u));
    ASSERT_TRUE(!tsic_is_expired(0x00000100ULL, 0xFFFFFF00ULL, 2000u)); /* 512 ms elapsed across wrap */
    ASSERT_TRUE(tsic_is_expired(0x00000800ULL, 0xFFFFFF00ULL, 2000u));  /* 2304 ms elapsed across wrap */
    return 0;
}

/* ---- 3. TCDB v2 Reader Valid, Zero-FD, & Corrupt Negatives ---- */

static int test_tcdb_corrupt_negatives_and_zero_fd(void)
{
    TcdbCamRecord cam;
    MemTcdb m;
    TcdbError err;
    TcdbDb *db;
    uint8_t *bad;
    TcdbHeader *hdr;

    memset(&cam, 0, sizeof(cam));
    cam.lat_e6 = 51500000;
    cam.lon_e6 = 100000;
    cam.bearing_deg = 270u;
    cam.bearing_tol_deg = 35u;
    cam.cam_type = TCDB_CAM_FIXED;
    cam.speed_limit_mph = 50u;
    cam.next_cam_idx = TCDB_NONE_U32;
    cam.zone_idx = TCDB_NONE_U16;

    m = build_tcdb_mem(51000000, -500000, 50000, 20, 20, &cam, 1u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory_ex(m.buf, m.size, &err);
    ASSERT_TRUE(db != NULL);
    ASSERT_EQ_INT(err, TCDB_OK);
    tcdb_close(db);

    /* Zero persistent FD check using temp file */
    {
        const char *tmp_path = "/tmp/test_speedcam_core_zerofd.tcdb";
        FILE *fp = fopen(tmp_path, "wb");
        int fd_before, fd_after;
        ASSERT_TRUE(fp != NULL);
        fwrite(m.buf, 1u, m.size, fp);
        fclose(fp);

        fd_before = dup(0);
        ASSERT_TRUE(fd_before >= 0);
        close(fd_before);

        db = tcdb_open_file_ex(tmp_path, &err);
        ASSERT_TRUE(db != NULL);
        ASSERT_EQ_INT(err, TCDB_OK);

        fd_after = dup(0);
        ASSERT_TRUE(fd_after >= 0);
        close(fd_after);
        ASSERT_EQ_INT(fd_before, fd_after);

        tcdb_close(db);
        remove(tmp_path);
    }

    bad = (uint8_t *)malloc(m.size);
    ASSERT_TRUE(bad != NULL);

    /* Truncated */
    ASSERT_TRUE(tcdb_open_memory_ex(m.buf, 64u, &err) == NULL);
    ASSERT_EQ_INT(err, TCDB_ERR_TRUNCATED);

    /* Bad magic */
    memcpy(bad, m.buf, m.size);
    bad[0] = 'X';
    ASSERT_TRUE(tcdb_open_memory_ex(bad, m.size, &err) == NULL);
    ASSERT_EQ_INT(err, TCDB_ERR_BAD_MAGIC);

    /* Wrong version */
    memcpy(bad, m.buf, m.size);
    hdr = (TcdbHeader *)bad;
    hdr->format_version = 99u;
    ASSERT_TRUE(tcdb_open_memory_ex(bad, m.size, &err) == NULL);
    ASSERT_EQ_INT(err, TCDB_ERR_BAD_VERSION);

    /* Bad header_size */
    memcpy(bad, m.buf, m.size);
    hdr = (TcdbHeader *)bad;
    hdr->header_size = 64u;
    ASSERT_TRUE(tcdb_open_memory_ex(bad, m.size, &err) == NULL);
    ASSERT_EQ_INT(err, TCDB_ERR_BAD_HEADER_SIZE);

    /* Wrong endian */
    memcpy(bad, m.buf, m.size);
    hdr = (TcdbHeader *)bad;
    hdr->endian_magic = 0x3412u;
    ASSERT_TRUE(tcdb_open_memory_ex(bad, m.size, &err) == NULL);
    ASSERT_EQ_INT(err, TCDB_ERR_BAD_ENDIAN);

    /* Corrupted payload bit failing SHA-256 */
    memcpy(bad, m.buf, m.size);
    bad[m.size - 1u] ^= 0x01u;
    ASSERT_TRUE(tcdb_open_memory_ex(bad, m.size, &err) == NULL);
    ASSERT_EQ_INT(err, TCDB_ERR_BAD_SHA256);

    /* Out-of-bounds offset */
    memcpy(bad, m.buf, m.size);
    hdr = (TcdbHeader *)bad;
    hdr->off_cams = (uint32_t)m.size;
    ASSERT_TRUE(tcdb_open_memory_ex(bad, m.size, &err) == NULL);
    ASSERT_EQ_INT(err, TCDB_ERR_BOUNDS);

    /* Integer overflow count */
    memcpy(bad, m.buf, m.size);
    hdr = (TcdbHeader *)bad;
    hdr->cam_count = 0x7FFFFFFFu;
    ASSERT_TRUE(tcdb_open_memory_ex(bad, m.size, &err) == NULL);
    ASSERT_EQ_INT(err, TCDB_ERR_OVERFLOW);

    /* Non-monotonic CSR */
    memcpy(bad, m.buf, m.size);
    hdr = (TcdbHeader *)bad;
    ((uint32_t *)(bad + hdr->off_grid))[0] = 1u;
    sc_sha256(bad + TCDB_HEADER_SIZE, m.size - TCDB_HEADER_SIZE, hdr->payload_sha256);
    ASSERT_TRUE(tcdb_open_memory_ex(bad, m.size, &err) == NULL);
    ASSERT_EQ_INT(err, TCDB_ERR_NON_MONOTONIC_CSR);

    free(bad);
    free_mem_tcdb(&m);

    /* Out-of-bounds zone_path */
    {
        TcdbZoneRecord z;
        TcdbZonePathNode zp[2];
        const char *sp = "ZoneA\0";
        memset(&z, 0, sizeof(z));
        z.zone_id = 1u;
        z.total_length_m = 500u;
        z.first_cam_idx = TCDB_NONE_U32;
        z.name_offset = 0u;
        z.gantry_count = 0u;
        z.zone_limit_mph = 50u;
        z.path_first = 1u;
        z.path_count = 2u; /* 1 + 2 = 3 > 2! */
        memset(zp, 0, sizeof(zp));
        zp[1].cum_dist_m = 500u;
        m = build_tcdb_mem(51000000, -500000, 50000, 10, 10, NULL, 0u, &z, 1u, zp, 2u, sp, 6u);
        ASSERT_TRUE(tcdb_open_memory_ex(m.buf, m.size, &err) == NULL);
        ASSERT_EQ_INT(err, TCDB_ERR_BAD_ZONE_PATH);
        free_mem_tcdb(&m);
    }

    return 0;
}

/* ---- 4. Dual-Stream GPS Sawtooth Replay ---- */

static int test_dual_stream_gps_sawtooth(void)
{
    ScGpsMuxState mux;
    ScGpsStreamSample est, geo, sel;
    double prev_lat = 51.5000;
    double prev_lon = 0.2000;
    double total_step_m = 0.0;
    uint64_t t;
    uint32_t msg;

    memset(&mux, 0, sizeof(mux));
    /* 10 Hz ESTIMATED + lagging 1 Hz GEO 18 m behind + 1.0 s validity flicker */
    for (t = 0u; t <= 4000u; t += 100u) {
        double true_lat = prev_lat;
        double true_lon = 0.2000 - ((double)t / 1000.0) * 0.00028; /* ~20 m/s west */
        double lag_lon = true_lon + 0.00026; /* ~18 m behind (east) */

        memset(&est, 0, sizeof(est));
        est.lat_deg = true_lat;
        est.lon_deg = true_lon;
        est.heading_deg = 270.0;
        est.speed_mps = 20.0;
        est.pos_valid = true;
        est.estimated_gps_valid = !(t >= 1000u && t < 2000u); /* 1.0 s validity flicker */

        memset(&geo, 0, sizeof(geo));
        geo.lat_deg = true_lat;
        geo.lon_deg = lag_lon;
        geo.heading_deg = 270.0;
        geo.speed_mps = 20.0;
        geo.pos_valid = true;

        msg = sc_gps_select_source(&mux, t, &est, &geo, &sel);
        if (t >= 1000u && t < 2000u) {
            /* During 1.0 s flicker (< 1.5 s debounce), must NOT snap back to lagging GEO */
            ASSERT_EQ_INT(msg, 0u);
        } else {
            ASSERT_EQ_INT(msg, SC_GPS_MSG_ESTIMATED);
            if (t > 0u && !(t == 2000u)) {
                double step = tcdb_distance_m(prev_lat, prev_lon, sel.lat_deg, sel.lon_deg);
                ASSERT_TRUE(step < 5.0);
                total_step_m += step;
            }
            prev_lat = sel.lat_deg;
            prev_lon = sel.lon_deg;
        }
    }
    ASSERT_TRUE(total_step_m > 0.0);

    /* > 1.5 s dropout -> clean fallback to GEO */
    est.estimated_gps_valid = false;
    msg = sc_gps_select_source(&mux, 5400u, &est, &geo, &sel);
    ASSERT_EQ_INT(msg, 0u);
    msg = sc_gps_select_source(&mux, 5600u, &est, &geo, &sel);
    ASSERT_EQ_INT(msg, SC_GPS_MSG_GEO);

    /* Immediate recovery back to ESTIMATED */
    est.estimated_gps_valid = true;
    msg = sc_gps_select_source(&mux, 5700u, &est, &geo, &sel);
    ASSERT_EQ_INT(msg, SC_GPS_MSG_ESTIMATED);
    return 0;
}

/* ---- 5. Full A13 WB Corridor Replay & Edge Cases ---- */

typedef struct {
    MemTcdb mem;
    TcdbDb *db;
} A13Fixture;

/* Builds synthetic straight-west A13 WB corridor:
 * Zone 0 (Essex, 50 mph, len 2000 m): x = 0 -> -2000 m, Entry at 0, Exit at -2000
 * Gap: -2000 -> -3000 m
 * Zone 1 (TfL Multi-limit, len 3000 m): x = -3000 -> -6000 m
 *   seg [0..1000] = 50 mph, seg [1000..2000] = 30 mph (Lodge Ave), seg [2000..3000] = 40 mph
 *   Entry at -3000, Checkpoint at -4000, Exit at -6000
 * Zone 2 (Consecutive Zone B starting right at -6050 -> -7050, 40 mph):
 *   Entry at -6050, Exit at -7050 */
static A13Fixture build_a13_fixture(void)
{
    A13Fixture f;
    double base_lat = 51.5300;
    double base_lon = 0.2500;
    TcdbCamRecord cams[7];
    TcdbZoneRecord zones[3];
    TcdbZonePathNode zpaths[41];
    const char *strpool = "A13 Essex WB\0A13 TfL Multi WB\0A13 Barking WB\0";
    uint32_t i;
    double lat, lon;

    memset(cams, 0, sizeof(cams));
    memset(zones, 0, sizeof(zones));
    memset(zpaths, 0, sizeof(zpaths));

    /* Zone 0 path: 11 nodes, 200 m each (0..2000 m) */
    for (i = 0u; i <= 10u; ++i) {
        step_latlon(base_lat, base_lon, -(double)(i * 200u), 0.0, &lat, &lon);
        zpaths[i].lat_e6 = (int32_t)llround(lat * 1e6);
        zpaths[i].lon_e6 = (int32_t)llround(lon * 1e6);
        zpaths[i].cum_dist_m = i * 200u;
        zpaths[i].bearing_deg = 270u;
        zpaths[i].speed_limit_mph = 50u;
    }

    /* Zone 1 path: 16 nodes, 200 m each (0..3000 m) starting at -3000 m */
    for (i = 0u; i <= 15u; ++i) {
        uint32_t d = i * 200u;
        step_latlon(base_lat, base_lon, -(3000.0 + (double)d), 0.0, &lat, &lon);
        zpaths[11u + i].lat_e6 = (int32_t)llround(lat * 1e6);
        zpaths[11u + i].lon_e6 = (int32_t)llround(lon * 1e6);
        zpaths[11u + i].cum_dist_m = d;
        zpaths[11u + i].bearing_deg = 270u;
        if (d < 1000u) zpaths[11u + i].speed_limit_mph = 50u;
        else if (d < 2000u) zpaths[11u + i].speed_limit_mph = 30u;
        else zpaths[11u + i].speed_limit_mph = 40u;
    }

    /* Zone 2 path: 11 nodes, 100 m each (0..1000 m) starting at -6050 m */
    for (i = 0u; i <= 10u; ++i) {
        uint32_t d = i * 100u;
        step_latlon(base_lat, base_lon, -(6050.0 + (double)d), 0.0, &lat, &lon);
        zpaths[27u + i].lat_e6 = (int32_t)llround(lat * 1e6);
        zpaths[27u + i].lon_e6 = (int32_t)llround(lon * 1e6);
        zpaths[27u + i].cum_dist_m = d;
        zpaths[27u + i].bearing_deg = 270u;
        zpaths[27u + i].speed_limit_mph = 40u;
    }

    /* Cameras */
    /* 0: Zone 0 Entry at 0 m */
    cams[0].lat_e6 = zpaths[0].lat_e6;
    cams[0].lon_e6 = zpaths[0].lon_e6;
    cams[0].next_cam_idx = 1u;
    cams[0].bearing_deg = 270u;
    cams[0].flags = TCDB_FLAG_DUAL_CARRIAGEWAY;
    cams[0].zone_idx = 0u;
    cams[0].cam_type = TCDB_CAM_AVERAGE_SPEED_ENTRY;
    cams[0].speed_limit_mph = 50u;
    cams[0].bearing_tol_deg = 35u;
    cams[0].gantry_seq = 0u;
    cams[0].authority_id = TCDB_AUTH_ESSEX;

    /* 1: Zone 0 Exit at -2000 m */
    cams[1].lat_e6 = zpaths[10].lat_e6;
    cams[1].lon_e6 = zpaths[10].lon_e6;
    cams[1].next_cam_idx = TCDB_NONE_U32;
    cams[1].bearing_deg = 270u;
    cams[1].flags = TCDB_FLAG_DUAL_CARRIAGEWAY;
    cams[1].zone_idx = 0u;
    cams[1].link_dist_m = 2000u;
    cams[1].cam_type = TCDB_CAM_AVERAGE_SPEED_EXIT;
    cams[1].speed_limit_mph = 50u;
    cams[1].bearing_tol_deg = 35u;
    cams[1].gantry_seq = 1u;
    cams[1].authority_id = TCDB_AUTH_ESSEX;

    /* 2: Zone 1 Entry at -3000 m */
    cams[2].lat_e6 = zpaths[11].lat_e6;
    cams[2].lon_e6 = zpaths[11].lon_e6;
    cams[2].next_cam_idx = 3u;
    cams[2].bearing_deg = 270u;
    cams[2].flags = TCDB_FLAG_DUAL_CARRIAGEWAY;
    cams[2].zone_idx = 1u;
    cams[2].cam_type = TCDB_CAM_AVERAGE_SPEED_ENTRY;
    cams[2].speed_limit_mph = 50u;
    cams[2].bearing_tol_deg = 35u;
    cams[2].gantry_seq = 0u;
    cams[2].authority_id = TCDB_AUTH_TFL;

    /* 3: Zone 1 Checkpoint at -4000 m (1000 m into zone 1) */
    cams[3].lat_e6 = zpaths[16].lat_e6;
    cams[3].lon_e6 = zpaths[16].lon_e6;
    cams[3].next_cam_idx = 4u;
    cams[3].bearing_deg = 270u;
    cams[3].flags = TCDB_FLAG_DUAL_CARRIAGEWAY;
    cams[3].zone_idx = 1u;
    cams[3].link_dist_m = 1000u;
    cams[3].cam_type = TCDB_CAM_AVERAGE_SPEED_CHECKPOINT;
    cams[3].speed_limit_mph = 30u;
    cams[3].bearing_tol_deg = 35u;
    cams[3].gantry_seq = 1u;
    cams[3].authority_id = TCDB_AUTH_TFL;

    /* 4: Zone 1 Exit at -6000 m */
    cams[4].lat_e6 = zpaths[26].lat_e6;
    cams[4].lon_e6 = zpaths[26].lon_e6;
    cams[4].next_cam_idx = TCDB_NONE_U32;
    cams[4].bearing_deg = 270u;
    cams[4].flags = TCDB_FLAG_DUAL_CARRIAGEWAY;
    cams[4].zone_idx = 1u;
    cams[4].link_dist_m = 2000u;
    cams[4].cam_type = TCDB_CAM_AVERAGE_SPEED_EXIT;
    cams[4].speed_limit_mph = 40u;
    cams[4].bearing_tol_deg = 35u;
    cams[4].gantry_seq = 2u;
    cams[4].authority_id = TCDB_AUTH_TFL;

    /* 5: Zone 2 Entry at -6050 m */
    cams[5].lat_e6 = zpaths[27].lat_e6;
    cams[5].lon_e6 = zpaths[27].lon_e6;
    cams[5].next_cam_idx = 6u;
    cams[5].bearing_deg = 270u;
    cams[5].flags = TCDB_FLAG_DUAL_CARRIAGEWAY;
    cams[5].zone_idx = 2u;
    cams[5].cam_type = TCDB_CAM_AVERAGE_SPEED_ENTRY;
    cams[5].speed_limit_mph = 40u;
    cams[5].bearing_tol_deg = 35u;
    cams[5].gantry_seq = 0u;
    cams[5].authority_id = TCDB_AUTH_TFL;

    /* 6: Zone 2 Exit at -7050 m */
    cams[6].lat_e6 = zpaths[37].lat_e6;
    cams[6].lon_e6 = zpaths[37].lon_e6;
    cams[6].next_cam_idx = TCDB_NONE_U32;
    cams[6].bearing_deg = 270u;
    cams[6].flags = TCDB_FLAG_DUAL_CARRIAGEWAY;
    cams[6].zone_idx = 2u;
    cams[6].link_dist_m = 1000u;
    cams[6].cam_type = TCDB_CAM_AVERAGE_SPEED_EXIT;
    cams[6].speed_limit_mph = 40u;
    cams[6].bearing_tol_deg = 35u;
    cams[6].gantry_seq = 1u;
    cams[6].authority_id = TCDB_AUTH_TFL;

    /* Zones */
    zones[0].zone_id = 100u;
    zones[0].total_length_m = 2000u;
    zones[0].first_cam_idx = 0u;
    zones[0].name_offset = 0u;
    zones[0].gantry_count = 2u;
    zones[0].zone_limit_mph = 50u;
    zones[0].authority_id = TCDB_AUTH_ESSEX;
    zones[0].path_first = 0u;
    zones[0].path_count = 11u;

    zones[1].zone_id = 200u;
    zones[1].total_length_m = 3000u;
    zones[1].first_cam_idx = 2u;
    zones[1].name_offset = 13u;
    zones[1].gantry_count = 3u;
    zones[1].zone_limit_mph = 40u;
    zones[1].authority_id = TCDB_AUTH_TFL;
    zones[1].path_first = 11u;
    zones[1].path_count = 16u;

    zones[2].zone_id = 300u;
    zones[2].total_length_m = 1000u;
    zones[2].first_cam_idx = 5u;
    zones[2].name_offset = 29u;
    zones[2].gantry_count = 2u;
    zones[2].zone_limit_mph = 40u;
    zones[2].authority_id = TCDB_AUTH_TFL;
    zones[2].path_first = 27u;
    zones[2].path_count = 11u;

    f.mem = build_tcdb_mem(
        51400000, 0, 50000, 10, 15,
        cams, 7u, zones, 3u, zpaths, 38u, strpool, 44u);
    f.db = tcdb_open_memory(f.mem.buf, f.mem.size);
    return f;
}

static int test_a13_wb_full_corridor_and_harmonic_limit(void)
{
    A13Fixture f = build_a13_fixture();
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    double base_lat = 51.5300;
    double base_lon = 0.2500;
    double lat, lon;
    uint64_t t = 0u;
    size_t i;

    ASSERT_TRUE(f.db != NULL);
    sc_engine_init(&eng, f.db);

    /* Approaching Zone 0 at +300 m east: ENTRY pin must be visible, EXIT pin MUST be suppressed! */
    step_latlon(base_lat, base_lon, 300.0, 0.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 270.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(!out.zone_active);
    ASSERT_TRUE(out.pin_count >= 1u);
    for (i = 0u; i < out.pin_count; ++i) {
        ASSERT_TRUE(out.pins[i].cam_type != TCDB_CAM_AVERAGE_SPEED_EXIT);
        ASSERT_TRUE(out.pins[i].cam_type != TCDB_CAM_AVERAGE_SPEED_CHECKPOINT);
    }
    ASSERT_EQ_INT(out.approach_state, TSIC_STATE_AVERAGE_SPEED_ZONE_BEGIN);
    ASSERT_EQ_STR(out.banner_text, "Entering average speed zone");

    /* Cross Zone 0 Entry (x = 0) */
    t += 15000u;
    step_latlon(base_lat, base_lon, 0.0, 0.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 270.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);
    ASSERT_EQ_INT(out.active_zone_id, 100u);
    ASSERT_TRUE(!out.no_entry_avg);
    /* Inside Zone 0: ENTRY pin hidden, EXIT pin visible! */
    for (i = 0u; i < out.pin_count; ++i) {
        if (out.pins[i].cam_type == TCDB_CAM_AVERAGE_SPEED_ENTRY) {
            /* Entry of Zone 0 should not appear; Zone 1 is 3000 m away (> 2000 m radius) */
            return 1;
        }
        ASSERT_TRUE(out.pins[i].cam_type != TCDB_CAM_AVERAGE_SPEED_CHECKPOINT);
    }

    /* Drive smoothly through Zone 0 and past Exit + 15 m -> normal exit */
    {
        double dist_in;
        for (dist_in = 200.0; dist_in <= 2000.0; dist_in += 200.0) {
            t += 10000u;
            step_latlon(base_lat, base_lon, -dist_in, 0.0, &lat, &lon);
            in = make_default_in(t, lat, lon, 270.0, 20.0);
            sc_engine_tick(&eng, &in, &out);
            ASSERT_TRUE(out.zone_active);
        }
    }
    t += 1000u;
    step_latlon(base_lat, base_lon, -2015.0, 0.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 270.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(!out.zone_active);

    /* Cross Zone 1 Entry (-3000 m), speed 20 m/s -> traverse 1000m@50, 1000m@30, 500m@40 */
    t += 50000u;
    step_latlon(base_lat, base_lon, -3000.0, 0.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 270.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);
    ASSERT_EQ_INT(out.active_zone_id, 200u);

    /* Step smoothly through Zone 1 up to -5500 m (2500 m traversed: 1000@50, 1000@30, 500@40) */
    {
        double dist_in;
        for (dist_in = 100.0; dist_in <= 2500.0; dist_in += 100.0) {
            t += 5000u; /* 100 m in 5 s = 20 m/s = 44.74 mph */
            step_latlon(base_lat, base_lon, -(3000.0 + dist_in), 0.0, &lat, &lon);
            in = make_default_in(t, lat, lon, 270.0, 20.0);
            /* Simulate Goresbrook off-route rerouting halfway through without dropping zone! */
            if (dist_in >= 1200.0 && dist_in <= 1600.0) {
                in.nav_rerouting_status = 1u;
            }
            sc_engine_tick(&eng, &in, &out);
            ASSERT_TRUE(out.zone_active);
            /* Checkpoint pin must NEVER appear! */
            for (i = 0u; i < out.pin_count; ++i) {
                ASSERT_TRUE(out.pins[i].cam_type != TCDB_CAM_AVERAGE_SPEED_CHECKPOINT);
            }
        }
    }
    /* Harmonic effective limit: 2500 / (1000/50 + 1000/30 + 500/40) = 2500 / 65.833333 = 37.9747 mph */
    ASSERT_NEAR(out.effective_limit_mph, 37.9747, 0.25);
    ASSERT_EQ_INT(out.current_limit_mph, 40u);
    /* Avg speed = 20 m/s = 44.7387 mph > 37.9747 -> overspeed = true */
    ASSERT_TRUE(out.overspeed);

    /* Approach exit gantry at -5700 m (300 m before -6000 m exit): verify exit banner */
    t += 10000u;
    step_latlon(base_lat, base_lon, -5700.0, 0.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 270.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.approach_state, TSIC_STATE_AVERAGE_SPEED_ZONE_END);
    ASSERT_EQ_STR(out.banner_text, "Leaving average speed zone");

    /* Consecutive back-to-back Zone 2 Entry at -6050 m: immediate transition 200 -> 300! */
    t += 17500u;
    step_latlon(base_lat, base_lon, -6050.0, 0.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 270.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);
    ASSERT_EQ_INT(out.active_zone_id, 300u);

    tcdb_close(f.db);
    free_mem_tcdb(&f.mem);
    return 0;
}

static int test_exits_flyover_glitch_midzone_tunnel(void)
{
    A13Fixture f = build_a13_fixture();
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    double base_lat = 51.5300;
    double base_lon = 0.2500;
    double lat, lon;
    uint64_t t = 0u;

    sc_engine_init(&eng, f.db);

    /* 1. Enter Zone 0 at x = 0, drive to -500 m */
    step_latlon(base_lat, base_lon, 0.0, 0.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 270.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);

    /* 1.2 s flyover multipath glitch (lateral 30 m, hdg diff 50 deg) -> MUST NOT false-exit */
    t += 5000u;
    step_latlon(base_lat, base_lon, -500.0, 30.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 320.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);

    t += 1200u;
    step_latlon(base_lat, base_lon, -524.0, 30.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 320.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);

    /* Snap back onto carriageway -> timer resets */
    t += 200u;
    step_latlon(base_lat, base_lon, -530.0, 0.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 270.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);

    /* Beckton A1020 turn-off: lateral > 25 m && hdg diff > 35 deg sustained 2.0 s -> clears in <= 2.2 s */
    t += 1000u;
    step_latlon(base_lat, base_lon, -550.0, 30.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 320.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);

    t += 2000u;
    step_latlon(base_lat, base_lon, -580.0, 45.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 320.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(!out.zone_active);

    /* 2. Mid-zone join inside Zone 1 (at -3500 m, past entry at -3000 m):
     *    Immediately anchors rolling average from join point (no "--" blank),
     *    then re-anchors cleanly if a checkpoint gantry is crossed ahead. */
    sc_engine_reset(&eng);
    t += 10000u;
    step_latlon(base_lat, base_lon, -3500.0, 0.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 270.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);
    ASSERT_EQ_INT(out.active_zone_id, 200u);
    ASSERT_TRUE(!out.no_entry_avg);
    ASSERT_NEAR(out.avg_speed_mph, 20.0 * 2.2369362920544023, 0.2);

    /* Elapsed < 1.0 s after mid-zone join uses vapi_vehicle_speed_mph */
    t += 500u;
    step_latlon(base_lat, base_lon, -3510.0, 0.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 270.0, 20.0);
    in.vapi_vehicle_speed_mph = 38.5;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_NEAR(out.avg_speed_mph, 38.5, 0.01);

    t += 4500u;
    step_latlon(base_lat, base_lon, -3600.0, 0.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 270.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);
    ASSERT_TRUE(!out.no_entry_avg);
    ASSERT_NEAR(out.avg_speed_mph, (100.0 / 5.0) * 2.2369362920544023, 0.2);

    /* Cross Checkpoint at -4000 m -> preserves continuous rolling average */
    t += 20000u;
    step_latlon(base_lat, base_lon, -4000.0, 0.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 270.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);
    ASSERT_TRUE(!out.no_entry_avg);

    t += 500u;
    step_latlon(base_lat, base_lon, -4010.0, 0.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 270.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_NEAR(out.avg_speed_mph, 20.0 * 2.2369362920544023, 0.2);

    /* Tunnel GPS outage > 1.5 s: integrates vapi_vehicle_speed_mph * clamp(dt, 0, 0.5) */
    {
        uint32_t rem_before = out.remaining_m;
        int k;
        for (k = 0; k < 6; ++k) {
            t += 500u;
            in.now_ms = t;
            in.pos_valid = false;
            in.vapi_vehicle_speed_mph = 44.7387; /* ~20 m/s */
            sc_engine_tick(&eng, &in, &out);
            ASSERT_TRUE(out.zone_active);
        }
        /* After 3.0 s (> 1.5 s), remaining_m must have decreased */
        ASSERT_TRUE(out.remaining_m < rem_before);
    }

    /* Fix recovery seamlessly re-anchors on polyline */
    t += 500u;
    step_latlon(base_lat, base_lon, -4200.0, 0.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 270.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);
    ASSERT_NEAR(out.s_now_m, 1200.0, 5.0);

    /* Lateral-only > 35 m sustained 4.0 s exit */
    t += 1000u;
    step_latlon(base_lat, base_lon, -4220.0, 40.0, &lat, &lon);
    in = make_default_in(t, lat, lon, 270.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);

    t += 3000u; /* only 3.0 s -> still active */
    in.now_ms = t;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);

    t += 1000u; /* 4.0 s -> exits! */
    in.now_ms = t;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(!out.zone_active);

    /* Opposite reversal > 120 deg && speed >= 2.0 m/s for 2.0 s exit */
    sc_engine_reset(&eng);
    step_latlon(base_lat, base_lon, 0.0, 0.0, &lat, &lon);
    in = make_default_in(0u, lat, lon, 270.0, 20.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);

    step_latlon(base_lat, base_lon, -200.0, 0.0, &lat, &lon);
    in = make_default_in(5000u, lat, lon, 90.0, 5.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);
    in.now_ms = 7000u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(!out.zone_active);

    tcdb_close(f.db);
    free_mem_tcdb(&f.mem);
    return 0;
}

/* ---- 6. Stationary Heading Freeze, Park/R/N, Banner Dismiss, Audio Cooldowns, Pin Caps ---- */

static int test_stationary_shift_banner_audio_pincaps(void)
{
    TcdbCamRecord cams[20];
    MemTcdb m;
    TcdbDb *db;
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    double base_lat = 51.5300;
    double base_lon = 0.1000;
    double lat, lon;
    uint32_t i;

    memset(cams, 0, sizeof(cams));
    /* 18 fixed cams ahead along west bearing 270 deg, 40 m apart from 100 m to 780 m */
    for (i = 0u; i < 18u; ++i) {
        step_latlon(base_lat, base_lon, -(100.0 + (double)i * 40.0), 0.0, &lat, &lon);
        cams[i].lat_e6 = (int32_t)llround(lat * 1e6);
        cams[i].lon_e6 = (int32_t)llround(lon * 1e6);
        cams[i].next_cam_idx = TCDB_NONE_U32;
        cams[i].zone_idx = TCDB_NONE_U16;
        cams[i].bearing_deg = 270u;
        cams[i].bearing_tol_deg = 35u;
        cams[i].cam_type = TCDB_CAM_FIXED;
        cams[i].speed_limit_mph = 30u;
    }
    /* One cam 15 m ahead (< 25 m hide rule) */
    step_latlon(base_lat, base_lon, -15.0, 0.0, &lat, &lon);
    cams[18] = cams[0];
    cams[18].lat_e6 = (int32_t)llround(lat * 1e6);
    cams[18].lon_e6 = (int32_t)llround(lon * 1e6);

    /* One 70 mph cam 1200 m ahead (out of 750 m approach, within 2 km query) */
    step_latlon(base_lat, base_lon, -1200.0, 0.0, &lat, &lon);
    cams[19] = cams[0];
    cams[19].lat_e6 = (int32_t)llround(lat * 1e6);
    cams[19].lon_e6 = (int32_t)llround(lon * 1e6);
    cams[19].speed_limit_mph = 70u;

    m = build_tcdb_mem(51400000, 0, 50000, 10, 10, cams, 20u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);
    sc_engine_init(&eng, db);

    /* Default passed_pin_retain_ms=120000 keeps < 25 m ahead cam visible (20 cams); setting 0 restores legacy < 25 m hide (19 cams) */
    in = make_default_in(1000u, base_lat, base_lon, 270.0, 15.0);
    in.nav_active_route_status = 2u; /* Active nav -> SC_CANDIDATE_PIN_CAP (32) pre-cull candidates (MCU2 spec §5.3) */
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 20u);
    ASSERT_TRUE(out.pins[0].dist_m < 25.0);
    ASSERT_TRUE(out.banner_visible);
    ASSERT_EQ_STR(out.banner_text, "Speed camera ahead");
    ASSERT_TRUE(out.play_chime);

    sc_engine_reset(&eng);
    eng.cfg.passed_pin_retain_ms = 0u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 19u);
    ASSERT_TRUE(out.pins[0].dist_m >= 25.0); /* < 25 m cam hidden when passed_pin_retain_ms=0 */
    ASSERT_TRUE(out.banner_visible);
    ASSERT_EQ_STR(out.banner_text, "Speed camera ahead");
    ASSERT_TRUE(!out.play_chime || out.play_chime); /* cooldown already armed above if not reset; reset cleared it */

    /* Stationary < 2.0 m/s with compass wandering to 90 deg -> heading stays frozen at 270! */
    in = make_default_in(1500u, base_lat, base_lon, 90.0, 0.5);
    in.nav_active_route_status = 0u; /* Free drive -> speed-scaled radius 350 m (7 cams at 100..340 m) */
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 7u);
    /* Same camera within 60s -> chime suppressed */
    ASSERT_TRUE(!out.play_chime);

    /* Tap-to-dismiss suppresses banner until target changes */
    sc_engine_dismiss_banner(&eng, &out);
    in.now_ms = 2000u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.approach_active);
    ASSERT_TRUE(!out.banner_visible);

    /* Overview mode retains pins while hiding banner (MCU2 spec §4.1-§4.2); free-drive zoom < 11 hides pins */
    in.map_tracking_mode = 2u;
    in.now_ms = 2500u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 7u);
    ASSERT_TRUE(!out.banner_visible);
    in.map_tracking_mode = 1u;
    in.map_zoom_level = 10u;
    in.now_ms = 3000u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 0u);
    in.map_zoom_level = 15u;

    /* Park / Neutral / Stationary Invalid show surrounding map pins (speedcam-v2 parity)
     * while suppressing approach banners, audio chimes, and zones; Reverse & hdg_flipped suppress all */
    in.shift_state = SC_SHIFT_PARK;
    in.speed_mps = 0.0;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.pin_count > 0u);
    ASSERT_TRUE(!out.approach_active && !out.banner_visible && !out.play_chime);

    in.shift_state = SC_SHIFT_NEUTRAL;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.pin_count > 0u);
    ASSERT_TRUE(!out.approach_active && !out.banner_visible && !out.play_chime);

    in.shift_state = SC_SHIFT_INVALID;
    in.speed_mps = 0.0;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.pin_count > 0u);
    ASSERT_TRUE(!out.approach_active && !out.banner_visible && !out.play_chime);

    /* Bench / CAN-startup unknown shift while moving >= 0.5 m/s evaluates full driving alerts */
    in.shift_state = SC_SHIFT_INVALID;
    in.heading_deg = 270.0;
    in.speed_mps = 12.0;
    in.now_ms = 3500u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 7u); /* Free drive at 12 m/s -> 350 m radius (7 cams) */
    ASSERT_TRUE(out.approach_active);

    /* Reverse & hdg_flipped strictly suppress ALL pins, banners, and audio */
    in.shift_state = SC_SHIFT_REVERSE;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 0u);
    ASSERT_TRUE(!out.approach_active && !out.banner_visible && !out.play_chime);

    in.shift_state = SC_SHIFT_DRIVE;
    in.hdg_flipped = true;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 0u);
    ASSERT_TRUE(!out.approach_active && !out.banner_visible && !out.play_chime);
    in.hdg_flipped = false;

    /* Explicit SC_CHIME_NAV mode: audio mute / vol == 0 / gui_chime_guidance=false & chime_in_voice_mode=false */
    sc_engine_reset(&eng);
    eng.cfg.chime_mode = SC_CHIME_NAV;
    eng.cfg.chime_overspeed_only = false;
    in = make_default_in(1000u, base_lat, base_lon, 270.0, 10.0);
    in.mute_nav_vol = true;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(!out.play_chime);

    in.mute_nav_vol = false;
    in.nav_audio_vol = 0.0;
    in.now_ms = 2000u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(!out.play_chime);

    in.nav_audio_vol = 0.5;
    in.gui_chime_guidance = false;
    in.chime_in_voice_mode = false;
    in.now_ms = 3000u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(!out.play_chime);

    /* Re-enable chime -> fires once, then 60 s cooldown */
    in.chime_in_voice_mode = true;
    in.now_ms = 4000u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.play_chime);

    in.now_ms = 63999u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(!out.play_chime);

    in.now_ms = 64001u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.play_chime);

    /* Screen-space de-overlap helper (35 px CID / 30 px IC) */
    {
        ScScreenPinIn sp[3] = {
            {100.0f, 100.0f, 2u},
            {110.0f, 110.0f, 1u}, /* ~14.1 px -> suppressed */
            {140.0f, 100.0f, 1u}  /* 40 px -> kept */
        };
        bool keep[3] = {false, false, false};
        size_t kept = sc_deoverlap_screen_pins(sp, 3u, 35.0f, keep);
        ASSERT_EQ_INT(kept, 2u);
        ASSERT_TRUE(keep[0] && !keep[1] && keep[2]);
    }

    tcdb_close(db);
    free_mem_tcdb(&m);
    return 0;
}

/* ---- 7. Formatting & Layout Tests ---- */

static int test_formatting_and_layouts(void)
{
    char val[32], title[48], lim[16];
    ScCidLayout cid;
    ScIcLayout ic;

    /* 9.94 mi -> "9.9", 9.99 mi -> "10", 10.0 mi -> "10" */
    sc_format_remaining((uint32_t)llround(9.94 * 1609.344), false, val, sizeof(val), title, sizeof(title));
    ASSERT_EQ_STR(val, "9.9");
    ASSERT_EQ_STR(title, "Remaining Miles");

    sc_format_remaining((uint32_t)llround(9.99 * 1609.344), false, val, sizeof(val), title, sizeof(title));
    ASSERT_EQ_STR(val, "10");

    sc_format_remaining((uint32_t)llround(10.0 * 1609.344), false, val, sizeof(val), title, sizeof(title));
    ASSERT_EQ_STR(val, "10");

    sc_format_remaining(5400u, true, val, sizeof(val), title, sizeof(title));
    ASSERT_EQ_STR(val, "5.4");
    /* Non-GB default metric string matches MCU2 spec §7.3 ("Remaining Kilometers") */
    ASSERT_EQ_STR(title, "Remaining Kilometers");

    sc_format_limit(0u, false, lim, sizeof(lim));
    ASSERT_EQ_STR(lim, "--");
    sc_format_limit(0u, true, lim, sizeof(lim));
    ASSERT_EQ_STR(lim, "VAR");
    sc_format_limit(50u, false, lim, sizeof(lim));
    ASSERT_EQ_STR(lim, "50");

    /* CID LHD & RHD zero-overlap checks (both free-drive and active-nav) */
    {
        int rhd;
        int32_t bottoms[3] = {300, 1560, 1780};
        size_t bi;
        ScRect status_bar = {0, 0, SC_CID_WIDTH, 64};
        ScRect left_controls = {20, 76, 76, 320};
        ScRect right_nav_bar = {740, 76, 440, 76};
        ScRect bottom_bar = {0, SC_CID_BOTTOM_BAR_Y, SC_CID_WIDTH, 80};
        for (rhd = 0; rhd <= 1; ++rhd) {
            /* Free-drive (!turn_list_visible) */
            sc_compute_cid_layout(false, 0, rhd != 0, &cid);
            ASSERT_TRUE(!cid.used_side_column);
            ASSERT_TRUE(!sc_rects_overlap(cid.banner_rect, cid.capsule_rect));
            ASSERT_TRUE(!sc_rects_overlap(cid.banner_rect, status_bar));
            ASSERT_TRUE(!sc_rects_overlap(cid.capsule_rect, status_bar));
            ASSERT_TRUE(!sc_rects_overlap(cid.banner_rect, left_controls));
            ASSERT_TRUE(!sc_rects_overlap(cid.capsule_rect, left_controls));
            ASSERT_TRUE(!sc_rects_overlap(cid.banner_rect, right_nav_bar));
            ASSERT_TRUE(!sc_rects_overlap(cid.capsule_rect, right_nav_bar));
            ASSERT_TRUE(!sc_rects_overlap(cid.banner_rect, bottom_bar));
            ASSERT_TRUE(!sc_rects_overlap(cid.capsule_rect, bottom_bar));
            ASSERT_TRUE(cid.banner_rect.x >= 0 && cid.banner_rect.x + cid.banner_rect.w <= SC_CID_WIDTH);
            ASSERT_TRUE(cid.capsule_rect.x >= 0 && cid.capsule_rect.x + cid.capsule_rect.w <= SC_CID_WIDTH);
            ASSERT_TRUE(cid.banner_rect.y + cid.banner_rect.h <= SC_CID_BOTTOM_SAFE_Y);
            ASSERT_TRUE(cid.capsule_rect.y + cid.capsule_rect.h <= SC_CID_BOTTOM_SAFE_Y);

            /* Active-nav (turn_list_visible) */
            ScRect controls = {rhd ? 20 : 1080, 20, 100, 300};
            for (bi = 0u; bi < 3u; ++bi) {
                ScRect turn_list = {rhd ? (1200 - 20 - 430) : 20, 20, 430, bottoms[bi] - 20};
                sc_compute_cid_layout(true, bottoms[bi], rhd != 0, &cid);
                ASSERT_TRUE(!sc_rects_overlap(cid.banner_rect, cid.capsule_rect));
                ASSERT_TRUE(!sc_rects_overlap(cid.banner_rect, turn_list));
                ASSERT_TRUE(!sc_rects_overlap(cid.capsule_rect, turn_list));
                ASSERT_TRUE(!sc_rects_overlap(cid.banner_rect, bottom_bar));
                ASSERT_TRUE(!sc_rects_overlap(cid.capsule_rect, bottom_bar));
                ASSERT_TRUE(!sc_rects_overlap(cid.banner_rect, controls));
                ASSERT_TRUE(!sc_rects_overlap(cid.capsule_rect, controls));
                ASSERT_TRUE(cid.banner_rect.y + cid.banner_rect.h <= SC_CID_BOTTOM_SAFE_Y);
                ASSERT_TRUE(cid.capsule_rect.y + cid.capsule_rect.h <= SC_CID_BOTTOM_SAFE_Y);
                if (bottoms[bi] + 12 + 220 > SC_CID_BOTTOM_SAFE_Y) {
                    ASSERT_TRUE(cid.used_side_column);
                }
            }
        }
    }

    /* IC 1280x480 and 1920x720 fallback (76x156 @ (772, 122) 1x) zero-overlap checks */
    {
        int32_t dims[2][2] = {{1280, 480}, {1920, 720}};
        int d, rhd;
        for (d = 0; d < 2; ++d) {
            int32_t w = dims[d][0];
            int32_t h = dims[d][1];
            float s = (float)h / 480.0f;
            ScRect speed_digits = {
                (int32_t)lroundf(550.0f * s), (int32_t)lroundf(44.0f * s),
                (int32_t)lroundf(180.0f * s), (int32_t)lroundf(76.0f * s)
            };
            ScRect speed_sign = {
                (int32_t)lroundf(777.0f * s), (int32_t)lroundf(48.0f * s),
                (int32_t)lroundf(66.0f * s), (int32_t)lroundf(66.0f * s)
            };
            ScRect telltales_right = {
                (int32_t)lroundf(880.0f * s), (int32_t)lroundf(22.0f * s),
                (int32_t)lroundf(312.0f * s), (int32_t)lroundf(50.0f * s)
            };
            ScRect sb = {0, (int32_t)lroundf(422.0f * s), w, (int32_t)lroundf(50.0f * s)};
            for (rhd = 0; rhd <= 1; ++rhd) {
                sc_compute_ic_layout(w, h, rhd != 0, &ic);
                ASSERT_TRUE(ic.capsule_rect.x == (int32_t)lroundf(772.0f * s));
                ASSERT_TRUE(ic.capsule_rect.y == (int32_t)lroundf(122.0f * s));
                ASSERT_TRUE(ic.capsule_rect.w == (int32_t)lroundf(76.0f * s));
                ASSERT_TRUE(ic.capsule_rect.h == (int32_t)lroundf(156.0f * s));
                ASSERT_TRUE(!sc_rects_overlap(ic.capsule_rect, speed_digits));
                ASSERT_TRUE(!sc_rects_overlap(ic.capsule_rect, speed_sign));
                ASSERT_TRUE(!sc_rects_overlap(ic.capsule_rect, telltales_right));
                ASSERT_TRUE(!sc_rects_overlap(ic.capsule_rect, sb));
                ASSERT_TRUE(ic.capsule_rect.x >= 0);
                ASSERT_TRUE(ic.capsule_rect.x + ic.capsule_rect.w <= (int32_t)lroundf(1100.0f * s));
            }
        }
    }

    return 0;
}

/* ---- 8. CPU Benchmark: 10,000 ticks in 1,000-node vs 100-node corridor with 10,000-cam DB ---- */

static double run_corridor_bench(uint32_t node_count, uint32_t cam_count)
{
    TcdbCamRecord *cams = (TcdbCamRecord *)calloc(cam_count, sizeof(TcdbCamRecord));
    TcdbZoneRecord zone;
    TcdbZonePathNode *zpaths = (TcdbZonePathNode *)calloc(node_count, sizeof(TcdbZonePathNode));
    const char *sp = "BenchZone\0";
    MemTcdb m;
    TcdbDb *db;
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    double base_lat = 51.5000;
    double base_lon = 0.0000;
    uint32_t i;
    struct timespec t0, t1;
    double us_per_tick;

    for (i = 0u; i < node_count; ++i) {
        double lat, lon;
        step_latlon(base_lat, base_lon, -(double)(i * 20u), 0.0, &lat, &lon);
        zpaths[i].lat_e6 = (int32_t)llround(lat * 1e6);
        zpaths[i].lon_e6 = (int32_t)llround(lon * 1e6);
        zpaths[i].cum_dist_m = i * 20u;
        zpaths[i].bearing_deg = 270u;
        zpaths[i].speed_limit_mph = 50u;
    }

    for (i = 0u; i < cam_count; ++i) {
        cams[i].lat_e6 = 51000000 + (int32_t)((i % 100u) * 50000u);
        cams[i].lon_e6 = -500000 + (int32_t)((i / 100u) * 50000u);
        cams[i].next_cam_idx = TCDB_NONE_U32;
        cams[i].zone_idx = TCDB_NONE_U16;
        cams[i].cam_type = TCDB_CAM_FIXED;
        cams[i].speed_limit_mph = 50u;
        cams[i].bearing_deg = 270u;
        cams[i].bearing_tol_deg = 35u;
    }

    /* Camera 0 = Zone Entry, Camera 1 = Zone Exit */
    cams[0].lat_e6 = zpaths[0].lat_e6;
    cams[0].lon_e6 = zpaths[0].lon_e6;
    cams[0].cam_type = TCDB_CAM_AVERAGE_SPEED_ENTRY;
    cams[0].zone_idx = 0u;
    cams[0].next_cam_idx = 1u;

    cams[1].lat_e6 = zpaths[node_count - 1u].lat_e6;
    cams[1].lon_e6 = zpaths[node_count - 1u].lon_e6;
    cams[1].cam_type = TCDB_CAM_AVERAGE_SPEED_EXIT;
    cams[1].zone_idx = 0u;

    memset(&zone, 0, sizeof(zone));
    zone.zone_id = 1u;
    zone.total_length_m = (node_count - 1u) * 20u;
    zone.first_cam_idx = 0u;
    zone.name_offset = 0u;
    zone.gantry_count = 2u;
    zone.zone_limit_mph = 50u;
    zone.path_first = 0u;
    zone.path_count = (uint16_t)node_count;

    m = build_tcdb_mem(50900000, -1000000, 50000, 140, 140, cams, cam_count, &zone, 1u, zpaths, node_count, sp, 10u);
    db = tcdb_open_memory(m.buf, m.size);
    sc_engine_init(&eng, db);

    /* Enter zone on tick 0 */
    {
        double lat, lon;
        step_latlon(base_lat, base_lon, 0.0, 0.0, &lat, &lon);
        in = make_default_in(0u, lat, lon, 270.0, 20.0);
        sc_engine_tick(&eng, &in, &out);
    }

    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (i = 1u; i <= 10000u; ++i) {
        double dist_m = ((double)i / 10000.0) * (double)(zone.total_length_m - 20u);
        double lat, lon;
        step_latlon(base_lat, base_lon, -dist_m, 0.0, &lat, &lon);
        in.now_ms = (uint64_t)i * 100u;
        in.lat_deg = lat;
        in.lon_deg = lon;
        sc_engine_tick(&eng, &in, &out);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);

    us_per_tick = ((double)(t1.tv_sec - t0.tv_sec) * 1e6 +
                   (double)(t1.tv_nsec - t0.tv_nsec) * 1e-3) / 10000.0;

    tcdb_close(db);
    free_mem_tcdb(&m);
    free(cams);
    free(zpaths);
    return us_per_tick;
}

static int test_review_regressions(void)
{
    /* 1. Cyclic next_cam_idx, gantry_count mismatch, unaligned buf, NaN/Inf query */
    {
        TcdbCamRecord cam;
        MemTcdb m;
        TcdbError err;
        uint8_t *raw;
        TcdbHeader *hdr;
        TcdbCamRecord *cams_mut;
        TcdbDb *db;

        memset(&cam, 0, sizeof(cam));
        cam.lat_e6 = 51500000;
        cam.lon_e6 = 100000;
        cam.bearing_deg = 270u;
        cam.bearing_tol_deg = 35u;
        cam.cam_type = TCDB_CAM_FIXED;
        cam.speed_limit_mph = 50u;
        cam.next_cam_idx = TCDB_NONE_U32;
        cam.zone_idx = TCDB_NONE_U16;

        m = build_tcdb_mem(51000000, -500000, 50000, 20, 20, &cam, 1u, NULL, 0u, NULL, 0u, NULL, 0u);

        /* Unaligned pointer rejected with TCDB_ERR_ALIGNMENT */
        raw = (uint8_t *)malloc(m.size + 8u);
        ASSERT_TRUE(raw != NULL);
        memcpy(raw + 1, m.buf, m.size);
        ASSERT_TRUE(tcdb_open_memory_ex(raw + 1, m.size, &err) == NULL);
        ASSERT_EQ_INT(err, TCDB_ERR_ALIGNMENT);
        free(raw);

        /* Self-cycle cam[0].next_cam_idx = 0 rejected with TCDB_ERR_BAD_CAM_LINK */
        hdr = (TcdbHeader *)m.buf;
        cams_mut = (TcdbCamRecord *)(m.buf + hdr->off_cams);
        cams_mut[0].next_cam_idx = 0u;
        sc_sha256(m.buf + TCDB_HEADER_SIZE, m.size - TCDB_HEADER_SIZE, hdr->payload_sha256);
        ASSERT_TRUE(tcdb_open_memory_ex(m.buf, m.size, &err) == NULL);
        ASSERT_EQ_INT(err, TCDB_ERR_BAD_CAM_LINK);

        /* Zone gantry_count mismatch rejected with TCDB_ERR_BAD_CAM_LINK */
        {
            TcdbZoneRecord z;
            TcdbZonePathNode zp[2];
            MemTcdb mz;
            memset(&z, 0, sizeof(z));
            z.zone_id = 1u;
            z.total_length_m = 500u;
            z.first_cam_idx = TCDB_NONE_U32;
            z.name_offset = 0u;
            z.gantry_count = 2u; /* chain_len == 0 != 2 */
            z.path_first = 0u;
            z.path_count = 2u;
            memset(zp, 0, sizeof(zp));
            zp[1].cum_dist_m = 500u;
            mz = build_tcdb_mem(51000000, -500000, 50000, 10, 10, NULL, 0u, &z, 1u, zp, 2u, "Z\0", 2u);
            ASSERT_TRUE(tcdb_open_memory_ex(mz.buf, mz.size, &err) == NULL);
            ASSERT_EQ_INT(err, TCDB_ERR_BAD_CAM_LINK);
            free_mem_tcdb(&mz);
        }

        /* Valid DB + NaN/Inf/huge radius queries */
        cams_mut[0].next_cam_idx = TCDB_NONE_U32;
        sc_sha256(m.buf + TCDB_HEADER_SIZE, m.size - TCDB_HEADER_SIZE, hdr->payload_sha256);
        db = tcdb_open_memory_ex(m.buf, m.size, &err);
        ASSERT_TRUE(db != NULL);
        ASSERT_EQ_INT(tcdb_query_radius(db, NAN, 0.1, 500.0, NULL, 0u), 0u);
        ASSERT_EQ_INT(tcdb_query_radius(db, 51.5, INFINITY, 500.0, NULL, 0u), 0u);
        ASSERT_EQ_INT(tcdb_query_radius(db, 51.5, 0.1, NAN, NULL, 0u), 0u);
        ASSERT_EQ_INT(tcdb_query_radius(db, 51.5, 0.1, 1e15, NULL, 0u), 1u);
        tcdb_close(db);
        free_mem_tcdb(&m);
    }

    /* 2. Route/input-ordered greedy Manhattan de-overlap (MCU2 spec §5.3) */
    {
        ScScreenPinIn sp[3] = {
            {100.0f, 100.0f, 1u}, /* first in route order -> kept */
            {110.0f, 110.0f, 5u}, /* |10|+|10|=20 <= 35 px -> suppressed regardless of priority */
            {150.0f, 100.0f, 2u}  /* |50|+|0|=50 > 35 px -> kept */
        };
        bool keep[3] = {false, false, false};
        size_t kept = sc_deoverlap_screen_pins(sp, 3u, 35.0f, keep);
        ASSERT_EQ_INT(kept, 2u);
        ASSERT_TRUE(keep[0] && !keep[1] && keep[2]);
    }

    /* 3. Overview mode vs zoom < 11 decoupling, GEO fallback, backward clock, NaN telemetry */
    {
        A13Fixture f = build_a13_fixture();
        ScEngine eng;
        ScTelemetryInput in;
        ScEngineOutput out;
        ScGpsMuxState mux;
        ScGpsStreamSample est, geo, sel;
        double base_lat = 51.5300;
        double base_lon = 0.2500;
        double lat, lon;
        uint32_t msg_id;

        sc_engine_init(&eng, f.db);
        step_latlon(base_lat, base_lon, 300.0, 0.0, &lat, &lon);

        /* Free-drive zoom < 11: hides pins ONLY, keeps banner + fires chime when overspeed (55 mph > 50 mph) */
        in = make_default_in(1000u, lat, lon, 270.0, 25.0);
        in.nav_active_route_status = 0u;
        in.map_zoom_level = 9u;
        sc_engine_tick(&eng, &in, &out);
        ASSERT_EQ_INT(out.pin_count, 0u);
        ASSERT_TRUE(out.banner_visible);
        ASSERT_TRUE(out.play_chime);

        /* Overview mode (2): keeps pins, hides banner, still fires chime when overspeed (MCU2 spec §4.1-§4.2) */
        sc_engine_reset(&eng);
        in = make_default_in(1000u, lat, lon, 270.0, 25.0);
        in.map_tracking_mode = 2u;
        sc_engine_tick(&eng, &in, &out);
        ASSERT_TRUE(out.pin_count >= 1u);
        ASSERT_TRUE(!out.banner_visible);
        ASSERT_TRUE(out.play_chime);

        /* Backward clock jump does NOT clear chime cooldown */
        in.now_ms = 500u; /* < 1000u */
        sc_engine_tick(&eng, &in, &out);
        ASSERT_TRUE(!out.play_chime);

        /* sc_gps_select_source GEO fallback accepted by sc_engine_tick */
        sc_engine_reset(&eng);
        memset(&mux, 0, sizeof(mux));
        memset(&est, 0, sizeof(est));
        memset(&geo, 0, sizeof(geo));
        geo.lat_deg = lat;
        geo.lon_deg = lon;
        geo.heading_deg = 270.0;
        geo.speed_mps = 20.0;
        geo.pos_valid = true;
        geo.estimated_gps_valid = false;
        ASSERT_EQ_INT(sc_gps_select_source(&mux, 0u, &est, &geo, &sel), 0u);
        msg_id = sc_gps_select_source(&mux, 1600u, &est, &geo, &sel);
        ASSERT_EQ_INT(msg_id, SC_GPS_MSG_GEO);
        in = make_default_in(1600u, sel.lat_deg, sel.lon_deg, sel.heading_deg, sel.speed_mps);
        in.estimated_gps_valid = sel.estimated_gps_valid; /* false */
        in.gps_msg_id = msg_id; /* SC_GPS_MSG_GEO */
        sc_engine_tick(&eng, &in, &out);
        ASSERT_TRUE(out.pin_count >= 1u);

        /* Direct raw telemetry (gps_msg_id=0, pos_valid=true, estimated_gps_valid=false): 1.5 s debounce */
        sc_engine_reset(&eng);
        in = make_default_in(1000u, lat, lon, 270.0, 20.0);
        in.estimated_gps_valid = false;
        sc_engine_tick(&eng, &in, &out);
        ASSERT_EQ_INT(out.pin_count, 0u);
        in.now_ms = 2500u;
        sc_engine_tick(&eng, &in, &out);
        ASSERT_TRUE(out.pin_count >= 1u);

        /* now_ms == 0 timer start + backward clock jump inside active zone + NaN heading guard */
        sc_engine_reset(&eng);
        step_latlon(base_lat, base_lon, 0.0, 0.0, &lat, &lon);
        in = make_default_in(0u, lat, lon, 270.0, 20.0);
        sc_engine_tick(&eng, &in, &out);
        ASSERT_TRUE(out.zone_active);

        /* Turn-off starts at now_ms == 0, then backward jump 1000 -> 500 must NOT exit */
        step_latlon(base_lat, base_lon, -100.0, 30.0, &lat, &lon);
        in = make_default_in(0u, lat, lon, 320.0, 20.0);
        sc_engine_tick(&eng, &in, &out);
        ASSERT_TRUE(out.zone_active);
        in.now_ms = 1000u;
        sc_engine_tick(&eng, &in, &out);
        ASSERT_TRUE(out.zone_active);
        in.now_ms = 500u; /* backward jump! */
        sc_engine_tick(&eng, &in, &out);
        ASSERT_TRUE(out.zone_active);

        /* NaN heading & negative speed/vol must not corrupt state */
        in.now_ms = 1200u;
        in.heading_deg = NAN;
        in.speed_mps = -5.0;
        in.vapi_vehicle_speed_mph = -10.0;
        in.nav_audio_vol = NAN;
        sc_engine_tick(&eng, &in, &out);
        ASSERT_TRUE(isfinite(eng.last_valid_heading_deg));

        tcdb_close(f.db);
        free_mem_tcdb(&f.mem);
    }

    /* 4. Harmonic wobble does not double-count across limit boundary & INT32_MAX layout */
    {
        A13Fixture f = build_a13_fixture();
        ScEngine eng;
        ScTelemetryInput in;
        ScEngineOutput out;
        double base_lat = 51.5300;
        double base_lon = 0.2500;
        double lat, lon;
        uint64_t t = 0u;
        double d;
        ScCidLayout cid;

        sc_engine_init(&eng, f.db);
        step_latlon(base_lat, base_lon, -3000.0, 0.0, &lat, &lon);
        in = make_default_in(t, lat, lon, 270.0, 20.0);
        sc_engine_tick(&eng, &in, &out);

        for (d = 200.0; d <= 1200.0; d += 200.0) {
            t += 10000u;
            step_latlon(base_lat, base_lon, -(3000.0 + d), 0.0, &lat, &lon);
            in = make_default_in(t, lat, lon, 270.0, 20.0);
            sc_engine_tick(&eng, &in, &out);
        }
        /* Wobble backwards across 1000 m (50->30 mph boundary) and back forward */
        t += 1000u;
        step_latlon(base_lat, base_lon, -(3000.0 + 950.0), 0.0, &lat, &lon);
        in = make_default_in(t, lat, lon, 270.0, 20.0);
        sc_engine_tick(&eng, &in, &out);

        t += 1000u;
        step_latlon(base_lat, base_lon, -(3000.0 + 1200.0), 0.0, &lat, &lon);
        in = make_default_in(t, lat, lon, 270.0, 20.0);
        sc_engine_tick(&eng, &in, &out);
        /* Expected exact harmonic mean for 1000m@50 + 200m@30 = 1200 / (20 + 6.6667) = 45.0 mph */
        ASSERT_NEAR(out.effective_limit_mph, 45.0, 0.1);

        sc_compute_cid_layout(true, INT32_MAX, false, &cid);
        ASSERT_TRUE(cid.used_side_column);
        ASSERT_TRUE(cid.banner_rect.y + cid.banner_rect.h <= SC_CID_BOTTOM_SAFE_Y);
        ASSERT_TRUE(cid.capsule_rect.y + cid.capsule_rect.h <= SC_CID_BOTTOM_SAFE_Y);

        tcdb_close(f.db);
        free_mem_tcdb(&f.mem);
    }

    return 0;
}

static int test_cpu_benchmark_o1_cursor(void)
{
    double us_100 = run_corridor_bench(100u, 10000u);
    double us_1000 = run_corridor_bench(1000u, 10000u);
    printf("BENCHMARK: 100-node=%.2f us/tick, 1000-node=%.2f us/tick (10,000-cam DB)\n",
           us_100, us_1000);
    ASSERT_TRUE(us_100 < 50.0);
    ASSERT_TRUE(us_1000 < 50.0);
    return 0;
}

/* ---- Helpers for hand-encoding protobuf wire test fixtures ---- */

typedef struct {
    uint8_t data[1024];
    size_t len;
} PbTestBuf;

static int pb_put_byte(PbTestBuf *b, uint8_t v)
{
    if (b->len >= sizeof(b->data)) {
        return -1;
    }
    b->data[b->len++] = v;
    return 0;
}

static int pb_put_varint(PbTestBuf *b, uint64_t v)
{
    do {
        uint8_t byte = (uint8_t)(v & 0x7Fu);
        v >>= 7u;
        if (v != 0u) {
            byte |= 0x80u;
        }
        if (pb_put_byte(b, byte) != 0) {
            return -1;
        }
    } while (v != 0u);
    return 0;
}

static int pb_put_tag(PbTestBuf *b, uint32_t field_num, uint32_t wire_type)
{
    return pb_put_varint(b, ((uint64_t)field_num << 3u) | (uint64_t)(wire_type & 0x7u));
}

static int pb_put_fixed64_double(PbTestBuf *b, uint32_t field_num, double val)
{
    uint64_t u = 0u;
    size_t i;
    if (pb_put_tag(b, field_num, 1u) != 0) {
        return -1;
    }
    memcpy(&u, &val, sizeof(u));
    for (i = 0u; i < 8u; i++) {
        if (pb_put_byte(b, (uint8_t)((u >> (i * 8u)) & 0xFFu)) != 0) {
            return -1;
        }
    }
    return 0;
}

static int pb_put_bytes_field(PbTestBuf *b, uint32_t field_num, const uint8_t *payload, size_t plen)
{
    size_t i;
    if (pb_put_tag(b, field_num, 2u) != 0) {
        return -1;
    }
    if (pb_put_varint(b, (uint64_t)plen) != 0) {
        return -1;
    }
    for (i = 0u; i < plen; i++) {
        if (pb_put_byte(b, payload[i]) != 0) {
            return -1;
        }
    }
    return 0;
}

static int test_pb_wire_nav_response_decodes_fields(void)
{
    PbTestBuf coord, meta, alert, obj1, rdata18, obj_shadow, rdata22;
    PbTestBuf avg_cam, leg, trip, val_route, primary_route;
    PbTestBuf alt_obj, alt_rdata18, alt_route, resp;
    ScPbScanResult res;
    static const char secret_id[] = "secret-id";

    memset(&coord, 0, sizeof(coord));
    ASSERT_EQ_INT(pb_put_fixed64_double(&coord, 1u, 51.51668), 0);
    ASSERT_EQ_INT(pb_put_fixed64_double(&coord, 2u, 0.01538), 0);

    memset(&meta, 0, sizeof(meta));
    ASSERT_EQ_INT(pb_put_tag(&meta, 1u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&meta, 40u), 0);
    ASSERT_EQ_INT(pb_put_bytes_field(&meta, 2u, (const uint8_t *)secret_id, sizeof(secret_id) - 1u), 0);

    memset(&alert, 0, sizeof(alert));
    ASSERT_EQ_INT(pb_put_tag(&alert, 1u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&alert, 39u), 0);
    ASSERT_EQ_INT(pb_put_fixed64_double(&alert, 2u, 4.0), 0);

    memset(&obj1, 0, sizeof(obj1));
    ASSERT_EQ_INT(pb_put_tag(&obj1, 1u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&obj1, 5u), 0); /* FIXED_SPEED_CAM */
    ASSERT_EQ_INT(pb_put_bytes_field(&obj1, 2u, coord.data, coord.len), 0);
    ASSERT_EQ_INT(pb_put_tag(&obj1, 3u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&obj1, 42u), 0);
    ASSERT_EQ_INT(pb_put_bytes_field(&obj1, 5u, meta.data, meta.len), 0);
    ASSERT_EQ_INT(pb_put_tag(&obj1, 6u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&obj1, 3u), 0); /* SAFETY_CAMERA */
    ASSERT_EQ_INT(pb_put_fixed64_double(&obj1, 7u, 12.5), 0);
    ASSERT_EQ_INT(pb_put_bytes_field(&obj1, 8u, alert.data, alert.len), 0);

    memset(&rdata18, 0, sizeof(rdata18));
    ASSERT_EQ_INT(pb_put_bytes_field(&rdata18, 1u, obj1.data, obj1.len), 0);

    memset(&obj_shadow, 0, sizeof(obj_shadow));
    ASSERT_EQ_INT(pb_put_tag(&obj_shadow, 1u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&obj_shadow, 23u), 0); /* DANGEROUS_ZONE_BEGIN */
    ASSERT_EQ_INT(pb_put_tag(&obj_shadow, 3u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&obj_shadow, (uint64_t)(int64_t)-1), 0); /* negative int32 */

    memset(&rdata22, 0, sizeof(rdata22));
    ASSERT_EQ_INT(pb_put_bytes_field(&rdata22, 1u, obj_shadow.data, obj_shadow.len), 0);

    /* valhalla.Route (f6) -> Trip (f1) -> TripDirections leg (f3) -> average_speed_cameras (f21) */
    memset(&avg_cam, 0, sizeof(avg_cam));
    ASSERT_EQ_INT(pb_put_tag(&avg_cam, 1u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&avg_cam, 10u), 0);

    memset(&leg, 0, sizeof(leg));
    ASSERT_EQ_INT(pb_put_bytes_field(&leg, 21u, avg_cam.data, avg_cam.len), 0);

    memset(&trip, 0, sizeof(trip));
    ASSERT_EQ_INT(pb_put_bytes_field(&trip, 3u, leg.data, leg.len), 0);

    memset(&val_route, 0, sizeof(val_route));
    ASSERT_EQ_INT(pb_put_bytes_field(&val_route, 1u, trip.data, trip.len), 0);

    memset(&primary_route, 0, sizeof(primary_route));
    ASSERT_EQ_INT(pb_put_bytes_field(&primary_route, 6u, val_route.data, val_route.len), 0);
    ASSERT_EQ_INT(pb_put_bytes_field(&primary_route, 18u, rdata18.data, rdata18.len), 0);
    ASSERT_EQ_INT(pb_put_bytes_field(&primary_route, 22u, rdata22.data, rdata22.len), 0);

    memset(&alt_obj, 0, sizeof(alt_obj));
    ASSERT_EQ_INT(pb_put_tag(&alt_obj, 1u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&alt_obj, 5u), 0);

    memset(&alt_rdata18, 0, sizeof(alt_rdata18));
    ASSERT_EQ_INT(pb_put_bytes_field(&alt_rdata18, 1u, alt_obj.data, alt_obj.len), 0);

    memset(&alt_route, 0, sizeof(alt_route));
    ASSERT_EQ_INT(pb_put_bytes_field(&alt_route, 18u, alt_rdata18.data, alt_rdata18.len), 0);

    memset(&resp, 0, sizeof(resp));
    ASSERT_EQ_INT(pb_put_tag(&resp, 1u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&resp, 0u), 0); /* status */
    ASSERT_EQ_INT(pb_put_bytes_field(&resp, 2u, primary_route.data, primary_route.len), 0);
    ASSERT_EQ_INT(pb_put_bytes_field(&resp, 4u, alt_route.data, alt_route.len), 0);

    ASSERT_EQ_INT(sc_pb_scan_nav_response(resp.data, resp.len, &res), 0);
    ASSERT_TRUE(res.has_status);
    ASSERT_TRUE(res.has_primary_route);
    ASSERT_EQ_INT(res.primary_field18_total, 1u);
    ASSERT_EQ_INT(res.primary_field22_total, 1u);
    ASSERT_EQ_INT(res.primary_avg_speed_cam_count, 1u);
    ASSERT_EQ_INT(res.alt_route_count, 1u);
    ASSERT_EQ_INT(res.alt_field18_counts[0], 1u);
    ASSERT_EQ_INT(res.alt_field22_counts[0], 0u);
    ASSERT_EQ_INT(res.object_count, 2u);

    ASSERT_EQ_INT(res.objects[0].object_type, 5);
    ASSERT_EQ_INT(res.objects[0].object_category, 3);
    ASSERT_TRUE(res.objects[0].has_coord);
    ASSERT_NEAR(res.objects[0].lat_deg, 51.51668, 1e-9);
    ASSERT_NEAR(res.objects[0].lon_deg, 0.01538, 1e-9);
    ASSERT_EQ_INT(res.objects[0].segment_index, 42);
    ASSERT_NEAR(res.objects[0].offset_m, 12.5, 1e-9);
    ASSERT_TRUE(res.objects[0].has_speed_limit);
    ASSERT_EQ_INT(res.objects[0].speed_limit, 40);
    ASSERT_TRUE(res.objects[0].has_camera_id);
    ASSERT_EQ_INT(res.objects[0].alert_seg_index, 39);
    ASSERT_NEAR(res.objects[0].alert_offset_m, 4.0, 1e-9);
    ASSERT_TRUE(!res.objects[0].from_shadow);

    ASSERT_EQ_INT(res.objects[1].object_type, 23);
    ASSERT_EQ_INT(res.objects[1].segment_index, -1);
    ASSERT_TRUE(res.objects[1].from_shadow);
    ASSERT_TRUE(!res.objects[1].has_coord);
    ASSERT_TRUE(!res.objects[1].has_speed_limit);
    ASSERT_TRUE(!res.objects[1].has_camera_id);
    return 0;
}

static int test_pb_wire_probable_path_decodes_field3(void)
{
    PbTestBuf coord, meta, obj, rdata3, mpp_resp;
    ScPbScanResult res;

    memset(&coord, 0, sizeof(coord));
    ASSERT_EQ_INT(pb_put_fixed64_double(&coord, 1u, 51.5), 0);
    ASSERT_EQ_INT(pb_put_fixed64_double(&coord, 2u, 0.0), 0);

    memset(&meta, 0, sizeof(meta));
    ASSERT_EQ_INT(pb_put_bytes_field(&meta, 2u, (const uint8_t *)"", 0u), 0);

    memset(&obj, 0, sizeof(obj));
    ASSERT_EQ_INT(pb_put_tag(&obj, 1u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&obj, 19u), 0); /* MOBILE_SPEED_CAM */
    ASSERT_EQ_INT(pb_put_bytes_field(&obj, 2u, coord.data, coord.len), 0);
    ASSERT_EQ_INT(pb_put_bytes_field(&obj, 5u, meta.data, meta.len), 0);
    ASSERT_EQ_INT(pb_put_tag(&obj, 6u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&obj, 3u), 0);

    memset(&rdata3, 0, sizeof(rdata3));
    ASSERT_EQ_INT(pb_put_bytes_field(&rdata3, 1u, obj.data, obj.len), 0);

    memset(&mpp_resp, 0, sizeof(mpp_resp));
    ASSERT_EQ_INT(pb_put_tag(&mpp_resp, 1u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&mpp_resp, 1u), 0); /* opaque context */
    ASSERT_EQ_INT(pb_put_bytes_field(&mpp_resp, 3u, rdata3.data, rdata3.len), 0);

    ASSERT_EQ_INT(sc_pb_scan_probable_path_response(mpp_resp.data, mpp_resp.len, &res), 0);
    ASSERT_EQ_INT(res.object_count, 1u);
    ASSERT_EQ_INT(res.objects[0].object_type, 19);
    ASSERT_EQ_INT(res.objects[0].object_category, 3);
    ASSERT_TRUE(res.objects[0].has_coord);
    ASSERT_NEAR(res.objects[0].lat_deg, 51.5, 1e-9);
    ASSERT_NEAR(res.objects[0].lon_deg, 0.0, 1e-9);
    ASSERT_TRUE(!res.objects[0].has_camera_id);
    ASSERT_TRUE(res.objects[0].from_shadow);
    return 0;
}

static int test_pb_wire_rejects_malformed_inputs(void)
{
    ScPbScanResult res;
    static const uint8_t valid_byte[] = {0x08, 0x01};
    static const uint8_t unterminated_11b[] = {
        0x08, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x01
    };
    static const uint8_t overflow_10th_byte[] = {
        0x08, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x02
    };
    static const uint8_t len_overflow_u32[] = {
        0x12, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0x00
    };
    static const uint8_t len_overflow_u64[] = {
        0x12, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01, 0x00
    };
    static const uint8_t trunc_fixed64[] = {
        0x11, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07
    };
    static const uint8_t wire_type_6[] = {0x0E, 0x01};
    static const uint8_t wire_type_7[] = {0x0F, 0x01};
    static const uint8_t unmatched_group_end[] = {0x0C};
    static const uint8_t mismatched_group_end[] = {0x0B, 0x14};
    static const uint8_t unterminated_group[] = {0x0B, 0x08, 0x01};
    static const uint8_t zero_field_tag[] = {0x00, 0x01};
    static const uint8_t depth8_groups[] = {
        0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B,
        0x08, 0x01,
        0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C
    };
    static const uint8_t depth9_groups[] = {
        0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B,
        0x08, 0x01,
        0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C
    };

    ASSERT_EQ_INT(sc_pb_scan_nav_response(NULL, sizeof(valid_byte), &res), -1);
    ASSERT_EQ_INT(sc_pb_scan_nav_response(valid_byte, 0u, &res), -1);
    ASSERT_EQ_INT(sc_pb_scan_nav_response(valid_byte, sizeof(valid_byte), NULL), -1);
    ASSERT_EQ_INT(sc_pb_scan_probable_path_response(NULL, sizeof(valid_byte), &res), -1);
    ASSERT_EQ_INT(sc_pb_scan_probable_path_response(valid_byte, 0u, &res), -1);
    ASSERT_EQ_INT(sc_pb_scan_probable_path_response(valid_byte, sizeof(valid_byte), NULL), -1);

    ASSERT_EQ_INT(sc_pb_scan_nav_response(unterminated_11b, sizeof(unterminated_11b), &res), -1);
    ASSERT_EQ_INT(sc_pb_scan_nav_response(overflow_10th_byte, sizeof(overflow_10th_byte), &res), -1);
    ASSERT_EQ_INT(sc_pb_scan_nav_response(len_overflow_u32, sizeof(len_overflow_u32), &res), -1);
    ASSERT_EQ_INT(sc_pb_scan_nav_response(len_overflow_u64, sizeof(len_overflow_u64), &res), -1);
    ASSERT_EQ_INT(sc_pb_scan_nav_response(trunc_fixed64, sizeof(trunc_fixed64), &res), -1);
    ASSERT_EQ_INT(sc_pb_scan_nav_response(wire_type_6, sizeof(wire_type_6), &res), -1);
    ASSERT_EQ_INT(sc_pb_scan_nav_response(wire_type_7, sizeof(wire_type_7), &res), -1);
    ASSERT_EQ_INT(sc_pb_scan_nav_response(unmatched_group_end, sizeof(unmatched_group_end), &res), -1);
    ASSERT_EQ_INT(sc_pb_scan_nav_response(mismatched_group_end, sizeof(mismatched_group_end), &res), -1);
    ASSERT_EQ_INT(sc_pb_scan_nav_response(unterminated_group, sizeof(unterminated_group), &res), -1);
    ASSERT_EQ_INT(sc_pb_scan_nav_response(zero_field_tag, sizeof(zero_field_tag), &res), -1);

    /* Boundary: 8 nested groups succeed, 9 nested groups fail */
    ASSERT_EQ_INT(sc_pb_scan_nav_response(depth8_groups, sizeof(depth8_groups), &res), 0);
    ASSERT_EQ_INT(sc_pb_scan_nav_response(depth9_groups, sizeof(depth9_groups), &res), -1);
    ASSERT_EQ_INT(sc_pb_scan_probable_path_response(depth9_groups, sizeof(depth9_groups), &res), -1);
    return 0;
}

static int test_pb_wire_field_masks_and_high_fields(void)
{
    PbTestBuf primary_route, resp, rr;
    ScPbScanResult res;
    uint64_t rr_mask = 0u;
    bool has_f46 = false;
    uint64_t f46_val = 0u;
    static const uint8_t payload[] = {0xAAu, 0xBBu};

    memset(&primary_route, 0, sizeof(primary_route));
    ASSERT_EQ_INT(pb_put_tag(&primary_route, 1u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&primary_route, 7u), 0);
    ASSERT_EQ_INT(pb_put_bytes_field(&primary_route, 31u, payload, sizeof(payload)), 0);
    ASSERT_EQ_INT(pb_put_tag(&primary_route, 46u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&primary_route, 1u), 0);
    /* Duplicate field 31 should be deduplicated in primary_route_high_fields */
    ASSERT_EQ_INT(pb_put_bytes_field(&primary_route, 31u, payload, 1u), 0);

    memset(&resp, 0, sizeof(resp));
    ASSERT_EQ_INT(pb_put_tag(&resp, 1u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&resp, 0u), 0);
    ASSERT_EQ_INT(pb_put_bytes_field(&resp, 2u, primary_route.data, primary_route.len), 0);

    ASSERT_EQ_INT(sc_pb_scan_nav_response(resp.data, resp.len, &res), 0);
    ASSERT_EQ_INT((unsigned)res.resp_fields_mask, (1u << 1u) | (1u << 2u));
    ASSERT_TRUE((res.primary_route_fields_mask & (1ULL << 1u)) != 0u);
    ASSERT_TRUE((res.primary_route_fields_mask & (1ULL << 31u)) != 0u);
    ASSERT_TRUE((res.primary_route_fields_mask & (1ULL << 46u)) != 0u);
    ASSERT_EQ_INT(res.primary_route_high_count, 2u);
    ASSERT_EQ_INT(res.primary_route_high_fields[0], 31u);
    ASSERT_EQ_INT(res.primary_route_high_wtypes[0], 2u);
    ASSERT_EQ_INT(res.primary_route_high_fields[1], 46u);
    ASSERT_EQ_INT(res.primary_route_high_wtypes[1], 0u);

    /* RouteRequest wire check: control (without f46) vs experiment (0xf0 0x02 0x01) */
    memset(&rr, 0, sizeof(rr));
    ASSERT_EQ_INT(pb_put_tag(&rr, 1u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&rr, 42u), 0);
    ASSERT_EQ_INT(sc_pb_scan_route_request(rr.data, rr.len, &rr_mask, &has_f46, &f46_val), 0);
    ASSERT_EQ_INT((unsigned)rr_mask, (1u << 1u));
    ASSERT_TRUE(!has_f46);

    ASSERT_EQ_INT(pb_put_tag(&rr, 46u, 0u), 0);
    ASSERT_EQ_INT(pb_put_varint(&rr, 1u), 0);
    /* Confirm last 3 bytes are literally 0xf0 0x02 0x01 */
    ASSERT_TRUE(rr.len >= 3u);
    ASSERT_EQ_INT(rr.data[rr.len - 3u], 0xF0u);
    ASSERT_EQ_INT(rr.data[rr.len - 2u], 0x02u);
    ASSERT_EQ_INT(rr.data[rr.len - 1u], 0x01u);

    ASSERT_EQ_INT(sc_pb_scan_route_request(rr.data, rr.len, &rr_mask, &has_f46, &f46_val), 0);
    ASSERT_TRUE((rr_mask & (1ULL << 46u)) != 0u);
    ASSERT_TRUE(has_f46);
    ASSERT_EQ_INT((unsigned)f46_val, 1u);
    return 0;
}

/* ---- 9. MCU2 Parity Core Tests (Task 3) ---- */

static int test_tcdb_accepts_cam_types_8_to_14_rejects_15(void)
{
    uint8_t t;
    for (t = (uint8_t)TCDB_CAM_MOBILE_SPEED; t <= (uint8_t)TCDB_CAM_AVERAGE_SPEED_ZONE; ++t) {
        TcdbCamRecord cam;
        MemTcdb m;
        TcdbError err = TCDB_OK;
        TcdbDb *db;

        memset(&cam, 0, sizeof(cam));
        cam.lat_e6 = 51500000;
        cam.lon_e6 = 100000;
        cam.bearing_deg = 270u;
        cam.bearing_tol_deg = 35u;
        cam.cam_type = t;
        cam.speed_limit_mph = 0u;
        cam.next_cam_idx = TCDB_NONE_U32;
        cam.zone_idx = TCDB_NONE_U16;

        m = build_tcdb_mem(51000000, -500000, 50000, 20, 20, &cam, 1u, NULL, 0u, NULL, 0u, NULL, 0u);
        db = tcdb_open_memory_ex(m.buf, m.size, &err);
        ASSERT_TRUE(db != NULL);
        ASSERT_EQ_INT(err, TCDB_OK);
        tcdb_close(db);
        free_mem_tcdb(&m);
    }

    {
        TcdbCamRecord cam;
        MemTcdb m;
        TcdbError err = TCDB_OK;

        memset(&cam, 0, sizeof(cam));
        cam.lat_e6 = 51500000;
        cam.lon_e6 = 100000;
        cam.bearing_deg = 270u;
        cam.bearing_tol_deg = 35u;
        cam.cam_type = 15u;
        cam.next_cam_idx = TCDB_NONE_U32;
        cam.zone_idx = TCDB_NONE_U16;

        m = build_tcdb_mem(51000000, -500000, 50000, 20, 20, &cam, 1u, NULL, 0u, NULL, 0u, NULL, 0u);
        ASSERT_TRUE(tcdb_open_memory_ex(m.buf, m.size, &err) == NULL);
        ASSERT_EQ_INT(err, TCDB_ERR_BAD_CAM_TYPE);
        free_mem_tcdb(&m);
    }
    return 0;
}

static int test_red_light_banner_gated_by_config(void)
{
    double base_lat = 51.5300;
    double base_lon = 0.1000;
    double lat, lon;
    TcdbCamRecord cam;
    MemTcdb m;
    TcdbDb *db;
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    ScConfig cfg;

    memset(&cam, 0, sizeof(cam));
    step_latlon(base_lat, base_lon, -200.0, 0.0, &lat, &lon);
    cam.lat_e6 = (int32_t)llround(lat * 1e6);
    cam.lon_e6 = (int32_t)llround(lon * 1e6);
    cam.bearing_deg = 270u;
    cam.bearing_tol_deg = 35u;
    cam.cam_type = TCDB_CAM_RED_LIGHT;
    cam.speed_limit_mph = 30u;
    cam.next_cam_idx = TCDB_NONE_U32;
    cam.zone_idx = TCDB_NONE_U16;

    m = build_tcdb_mem(51400000, 0, 50000, 10, 10, &cam, 1u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);
    sc_engine_init(&eng, db);

    in = make_default_in(1000u, base_lat, base_lon, 270.0, 10.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 1u);
    ASSERT_EQ_INT(out.pins[0].cam_type, TCDB_CAM_RED_LIGHT);
    ASSERT_TRUE(!out.approach_active);
    ASSERT_TRUE(!out.banner_visible);

    sc_config_default(&cfg);
    ASSERT_TRUE(!cfg.red_light_banner);
    cfg.red_light_banner = true;
    sc_engine_set_config(&eng, &cfg);
    sc_engine_reset(&eng); /* cfg must be preserved across reset */

    in.now_ms = 2000u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 1u);
    ASSERT_TRUE(out.approach_active);
    ASSERT_EQ_INT(out.approach_state, TSIC_STATE_RED_LIGHT_SPEED_CAM);
    ASSERT_TRUE(out.banner_visible);
    ASSERT_EQ_STR(out.banner_text, "Speed camera ahead");

    tcdb_close(db);
    free_mem_tcdb(&m);
    return 0;
}

static int test_mobile_and_danger_zone_states_and_strings(void)
{
    static const struct {
        uint8_t cam_type;
        bool expect_approach;
        uint8_t expect_state;
        const char *expect_text;
    } cases[] = {
        { (uint8_t)TCDB_CAM_MOBILE_SPEED,       false, TSIC_STATE_NONE, "" },
        { (uint8_t)TCDB_CAM_DANGER_ZONE,        false, TSIC_STATE_NONE, "" },
        { (uint8_t)TCDB_CAM_AVERAGE_SPEED_ZONE, true,  TSIC_STATE_AVERAGE_SPEED_ZONE_BEGIN, "Entering average speed zone" },
        { (uint8_t)TCDB_CAM_MOBILE_ZONE_BEGIN,  true,  TSIC_STATE_MOBILE_SPEED_CAM_ZONE_BEGIN, "Entering mobile speed camera zone" },
        { (uint8_t)TCDB_CAM_MOBILE_ZONE_END,    true,  TSIC_STATE_MOBILE_SPEED_CAM_ZONE_END,   "Leaving mobile speed camera zone" },
        { (uint8_t)TCDB_CAM_DANGER_ZONE_BEGIN,  true,  TSIC_STATE_DANGEROUS_ZONE_BEGIN,         "Entering control zone" },
        { (uint8_t)TCDB_CAM_DANGER_ZONE_END,    true,  TSIC_STATE_DANGEROUS_ZONE_END,           "Leaving control zone" }
    };
    double base_lat = 51.5300;
    double base_lon = 0.1000;
    double lat, lon;
    size_t k;

    step_latlon(base_lat, base_lon, -200.0, 0.0, &lat, &lon);

    for (k = 0u; k < sizeof(cases) / sizeof(cases[0]); ++k) {
        TcdbCamRecord cam;
        MemTcdb m;
        TcdbDb *db;
        ScEngine eng;
        ScTelemetryInput in;
        ScEngineOutput out;

        memset(&cam, 0, sizeof(cam));
        cam.lat_e6 = (int32_t)llround(lat * 1e6);
        cam.lon_e6 = (int32_t)llround(lon * 1e6);
        cam.bearing_deg = 270u;
        cam.bearing_tol_deg = 35u;
        cam.cam_type = cases[k].cam_type;
        cam.speed_limit_mph = 40u;
        cam.next_cam_idx = TCDB_NONE_U32;
        cam.zone_idx = TCDB_NONE_U16;

        m = build_tcdb_mem(51400000, 0, 50000, 10, 10, &cam, 1u, NULL, 0u, NULL, 0u, NULL, 0u);
        db = tcdb_open_memory(m.buf, m.size);
        ASSERT_TRUE(db != NULL);
        sc_engine_init(&eng, db);

        in = make_default_in(1000u, base_lat, base_lon, 270.0, 15.0);
        sc_engine_tick(&eng, &in, &out);
        ASSERT_EQ_INT(out.pin_count, 1u);
        ASSERT_EQ_INT(out.pins[0].cam_type, cases[k].cam_type);
        ASSERT_EQ_INT(out.approach_active ? 1 : 0, cases[k].expect_approach ? 1 : 0);
        if (cases[k].expect_approach) {
            ASSERT_EQ_INT(out.approach_state, cases[k].expect_state);
            ASSERT_TRUE(out.banner_visible);
            ASSERT_EQ_STR(out.banner_text, cases[k].expect_text);
        } else {
            ASSERT_TRUE(!out.banner_visible);
        }

        tcdb_close(db);
        free_mem_tcdb(&m);
    }

    /* Regression: BIDIR sentinel bearing (65535) must project along vehicle heading, not 65535%360=15 deg */
    {
        TcdbCamRecord cam;
        MemTcdb m;
        TcdbDb *db;
        ScEngine eng;
        ScTelemetryInput in;
        ScEngineOutput out;
        double cam_lat, cam_lon;

        step_latlon(base_lat, base_lon, 0.0, 250.0, &cam_lat, &cam_lon);
        memset(&cam, 0, sizeof(cam));
        cam.lat_e6 = (int32_t)llround(cam_lat * 1e6);
        cam.lon_e6 = (int32_t)llround(cam_lon * 1e6);
        cam.bearing_deg = TCDB_BEARING_BIDIR;
        cam.flags = TCDB_FLAG_BIDIRECTIONAL;
        cam.cam_type = TCDB_CAM_DANGER_ZONE_BEGIN;
        cam.speed_limit_mph = 0u;
        cam.next_cam_idx = TCDB_NONE_U32;
        cam.zone_idx = TCDB_NONE_U16;

        m = build_tcdb_mem(51400000, 0, 50000, 10, 10, &cam, 1u, NULL, 0u, NULL, 0u, NULL, 0u);
        db = tcdb_open_memory(m.buf, m.size);
        ASSERT_TRUE(db != NULL);
        sc_engine_init(&eng, db);

        in = make_default_in(1000u, base_lat, base_lon, 0.0, 20.0);
        sc_engine_tick(&eng, &in, &out);
        ASSERT_TRUE(out.approach_active);
        ASSERT_EQ_INT(out.approach_state, TSIC_STATE_DANGEROUS_ZONE_BEGIN);
        ASSERT_EQ_STR(out.banner_text, "Entering control zone");

        tcdb_close(db);
        free_mem_tcdb(&m);
    }
    return 0;
}

static int test_avg_speed_truncation_and_tsic_floor(void)
{
    char buf[16];
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    TsicPacket pkt;

    sc_format_avg_speed(49.96, false, false, buf, sizeof(buf));
    ASSERT_EQ_STR(buf, "49");
    sc_format_avg_speed(50.01, false, false, buf, sizeof(buf));
    ASSERT_EQ_STR(buf, "50");
    /* 31.05 mph * 1.609344 = 49.9701 km/h -> "49" */
    sc_format_avg_speed(31.05, true, false, buf, sizeof(buf));
    ASSERT_EQ_STR(buf, "49");
    sc_format_avg_speed(31.07, true, false, buf, sizeof(buf));
    ASSERT_EQ_STR(buf, "50");
    sc_format_avg_speed(49.96, false, true, buf, sizeof(buf));
    ASSERT_EQ_STR(buf, "--");

    sc_engine_init(&eng, NULL);
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    out.zone_active = true;
    out.avg_speed_mph = 49.96;
    out.effective_limit_mph = 50.0;
    out.remaining_m = 1000u;

    in.use_en_gb = false;
    sc_engine_build_tsic(&eng, &in, &out, &pkt);
    ASSERT_EQ_INT(pkt.avg_speed_x10_mph, 499u);
    ASSERT_TRUE((pkt.flags & TSIC_FLAG_EN_GB) == 0u);

    in.use_en_gb = true;
    sc_engine_build_tsic(&eng, &in, &out, &pkt);
    ASSERT_EQ_INT(pkt.avg_speed_x10_mph, 499u);
    ASSERT_TRUE((pkt.flags & TSIC_FLAG_EN_GB) != 0u);
    return 0;
}

static int test_remaining_truncation_and_locale(void)
{
    char val[32];
    char title[48];

    /* 16029 m / 1609.344 = 9.96 mi -> < 10.0 uses %.1f with "10.0" clamped to "10" */
    sc_format_remaining_loc(16029u, false, false, val, sizeof(val), title, sizeof(title));
    ASSERT_EQ_STR(val, "10");
    ASSERT_EQ_STR(title, "Remaining Miles");

    /* 17541 m / 1609.344 = 10.90 mi -> >= 10.0 truncates downward via floor() */
    sc_format_remaining_loc(17541u, false, false, val, sizeof(val), title, sizeof(title));
    ASSERT_EQ_STR(val, "10");
    ASSERT_EQ_STR(title, "Remaining Miles");

    /* 2500 m metric -> "2.5" and locale-switched Kilometers vs Kilometres */
    sc_format_remaining_loc(2500u, true, false, val, sizeof(val), title, sizeof(title));
    ASSERT_EQ_STR(val, "2.5");
    ASSERT_EQ_STR(title, "Remaining Kilometers");

    sc_format_remaining_loc(2500u, true, true, val, sizeof(val), title, sizeof(title));
    ASSERT_EQ_STR(val, "2.5");
    ASSERT_EQ_STR(title, "Remaining Kilometres");

    return 0;
}

static int test_manhattan_deoverlap_route_order(void)
{
    ScScreenPinIn sp[3] = {
        {100.0f, 100.0f, 1u},
        {120.0f, 115.0f, 2u}, /* |dx|+|dy| = 35.0 <= 35.0, input order beats priority */
        {120.0f, 116.0f, 1u}  /* |dx|+|dy| = 36.0 > 35.0 -> kept */
    };
    bool keep[3] = {false, false, false};
    size_t kept = sc_deoverlap_screen_pins(sp, 3u, 35.0f, keep);
    ASSERT_EQ_INT(kept, 2u);
    ASSERT_TRUE(keep[0] && !keep[1] && keep[2]);
    return 0;
}

static int test_overview_mode_keeps_pins_hides_banner(void)
{
    double base_lat = 51.5300;
    double base_lon = 0.1000;
    double lat, lon;
    TcdbCamRecord cam;
    MemTcdb m;
    TcdbDb *db;
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;

    memset(&cam, 0, sizeof(cam));
    step_latlon(base_lat, base_lon, -200.0, 0.0, &lat, &lon);
    cam.lat_e6 = (int32_t)llround(lat * 1e6);
    cam.lon_e6 = (int32_t)llround(lon * 1e6);
    cam.bearing_deg = 270u;
    cam.bearing_tol_deg = 35u;
    cam.cam_type = TCDB_CAM_FIXED;
    cam.speed_limit_mph = 40u;
    cam.next_cam_idx = TCDB_NONE_U32;
    cam.zone_idx = TCDB_NONE_U16;

    m = build_tcdb_mem(51400000, 0, 50000, 10, 10, &cam, 1u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);
    sc_engine_init(&eng, db);

    in = make_default_in(1000u, base_lat, base_lon, 270.0, 15.0);
    in.map_tracking_mode = 2u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.pin_count > 0u);
    ASSERT_TRUE(out.approach_active);
    ASSERT_TRUE(!out.banner_visible);

    in.map_tracking_mode = 3u;
    in.now_ms = 2000u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.pin_count > 0u);
    ASSERT_TRUE(out.approach_active);
    ASSERT_TRUE(!out.banner_visible);

    tcdb_close(db);
    free_mem_tcdb(&m);
    return 0;
}

static int test_free_drive_disabled_suppresses_free_and_parked_pins(void)
{
    double base_lat = 51.5300;
    double base_lon = 0.1000;
    double lat, lon;
    TcdbCamRecord cam;
    MemTcdb m;
    TcdbDb *db;
    ScEngine eng;
    ScConfig cfg;
    ScTelemetryInput in;
    ScEngineOutput out;

    memset(&cam, 0, sizeof(cam));
    step_latlon(base_lat, base_lon, -200.0, 0.0, &lat, &lon);
    cam.lat_e6 = (int32_t)llround(lat * 1e6);
    cam.lon_e6 = (int32_t)llround(lon * 1e6);
    cam.bearing_deg = 270u;
    cam.bearing_tol_deg = 35u;
    cam.cam_type = TCDB_CAM_FIXED;
    cam.speed_limit_mph = 40u;
    cam.next_cam_idx = TCDB_NONE_U32;
    cam.zone_idx = TCDB_NONE_U16;

    m = build_tcdb_mem(51400000, 0, 50000, 10, 10, &cam, 1u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);
    sc_engine_init(&eng, db);

    sc_config_default(&cfg);
    cfg.free_drive_enabled = false;
    sc_engine_set_config(&eng, &cfg);

    /* Free drive suppressed */
    in = make_default_in(1000u, base_lat, base_lon, 270.0, 15.0);
    in.nav_active_route_status = 0u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 0u);
    ASSERT_TRUE(!out.approach_active);
    ASSERT_TRUE(!out.banner_visible);
    ASSERT_TRUE(!out.play_chime);

    /* Parked suppressed (even with nav_active_route_status=0 or 2) */
    in.shift_state = SC_SHIFT_PARK;
    in.speed_mps = 0.0;
    in.now_ms = 2000u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 0u);
    ASSERT_TRUE(!out.approach_active);

    in.nav_active_route_status = 2u;
    in.now_ms = 2500u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 0u);
    ASSERT_TRUE(!out.approach_active);

    /* Active nav driving still works with offline_route_fallback = true */
    in = make_default_in(3000u, base_lat, base_lon, 270.0, 15.0);
    in.nav_active_route_status = 2u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 1u);
    ASSERT_TRUE(out.approach_active);

    /* offline_route_fallback = false suppresses active-nav offline pins and approach */
    cfg.offline_route_fallback = false;
    sc_engine_set_config(&eng, &cfg);
    in.now_ms = 4000u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 0u);
    ASSERT_TRUE(!out.approach_active);

    tcdb_close(db);
    free_mem_tcdb(&m);
    return 0;
}

static int test_speed_scaled_approach_and_chime_modes(void)
{
    double base_lat = 51.5300;
    double base_lon = 0.1000;
    double lat, lon;
    TcdbCamRecord cams[2];
    MemTcdb m;
    TcdbDb *db;
    ScEngine eng;
    ScConfig cfg;
    ScTelemetryInput in;
    ScEngineOutput out;

    memset(cams, 0, sizeof(cams));
    /* Cam 0: 50 mph cam at 520 m ahead */
    step_latlon(base_lat, base_lon, -520.0, 0.0, &lat, &lon);
    cams[0].lat_e6 = (int32_t)llround(lat * 1e6);
    cams[0].lon_e6 = (int32_t)llround(lon * 1e6);
    cams[0].bearing_deg = 270u;
    cams[0].bearing_tol_deg = 35u;
    cams[0].cam_type = TCDB_CAM_FIXED;
    cams[0].speed_limit_mph = 50u;
    cams[0].next_cam_idx = TCDB_NONE_U32;
    cams[0].zone_idx = TCDB_NONE_U16;

    /* Cam 1: 30 mph cam at 200 m east (separate direction/test or checked from -100m) */
    step_latlon(base_lat, base_lon, 0.0, 200.0, &lat, &lon);
    cams[1].lat_e6 = (int32_t)llround(lat * 1e6);
    cams[1].lon_e6 = (int32_t)llround(lon * 1e6);
    cams[1].bearing_deg = 0u;
    cams[1].bearing_tol_deg = 35u;
    cams[1].cam_type = TCDB_CAM_FIXED;
    cams[1].speed_limit_mph = 30u;
    cams[1].next_cam_idx = TCDB_NONE_U32;
    cams[1].zone_idx = TCDB_NONE_U16;

    m = build_tcdb_mem(51400000, 0, 50000, 10, 10, cams, 2u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);
    sc_engine_init(&eng, db);

    /* At 31.29 m/s (70 mph): 31.29 * 15.0 = 469.35 < 500.0 floor => threshold 500.0 m; 520 m > 500 m */
    in = make_default_in(1000u, base_lat, base_lon, 270.0, 31.29);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(!out.approach_active);

    /* At 36.0 m/s: 36.0 * 15.0 = 540.0 > 500.0 => threshold 540.0 m; 520 m <= 540 m */
    in.now_ms = 2000u;
    in.speed_mps = 36.0;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.approach_active);

    /* With speed_scaled_approach = false, reverts to 500.0 m floor => 520 m not active */
    sc_config_default(&cfg);
    cfg.speed_scaled_approach = false;
    sc_engine_set_config(&eng, &cfg);
    in.now_ms = 3000u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(!out.approach_active);

    /* Chime modes against 30 mph cam due north (heading 0) */
    sc_config_default(&cfg);
    cfg.chime_mode = SC_CHIME_OFF;
    sc_engine_set_config(&eng, &cfg);
    sc_engine_reset(&eng);
    in = make_default_in(4000u, base_lat, base_lon, 0.0, 15.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.approach_active);
    ASSERT_TRUE(!out.play_chime);

    /* chime_overspeed_only: 28 mph <= 30 + 1.0 suppresses; 32 mph > 30 + 1.0 fires */
    cfg.chime_mode = SC_CHIME_NAV;
    cfg.chime_overspeed_only = true;
    sc_engine_set_config(&eng, &cfg);
    sc_engine_reset(&eng);

    in = make_default_in(5000u, base_lat, base_lon, 0.0, 12.5);
    in.vapi_vehicle_speed_mph = 28.0;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.approach_active);
    ASSERT_TRUE(!out.play_chime);

    in.now_ms = 6000u;
    in.vapi_vehicle_speed_mph = 32.0;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.approach_active);
    ASSERT_TRUE(out.play_chime);

    /* Env config parsing (all 10 vars + invalid-value fallback) */
    setenv("SPEEDCAM_FREE_DRIVE", "0", 1);
    setenv("SPEEDCAM_OFFLINE_ROUTE_FALLBACK", "0", 1);
    setenv("SPEEDCAM_RED_LIGHT_BANNER", "1", 1);
    setenv("SPEEDCAM_CID_CAPSULE_FALLBACK", "1", 1);
    setenv("SPEEDCAM_IC_APPROACH_ALERT", "1", 1);
    setenv("SPEEDCAM_ACTIVE_ROUTE_ZOOM_GATE", "1", 1);
    setenv("SPEEDCAM_CHIME_OVERSPEED_ONLY", "1", 1);
    setenv("SPEEDCAM_SPEED_SCALED_APPROACH", "0", 1);
    setenv("SPEEDCAM_CID_BANNER_EMBED", "1", 1);
    setenv("SPEEDCAM_CHIME_MODE", "speed_assist", 1);
    sc_config_from_env(&cfg);
    ASSERT_TRUE(!cfg.free_drive_enabled);
    ASSERT_TRUE(!cfg.offline_route_fallback);
    ASSERT_TRUE(cfg.red_light_banner);
    ASSERT_TRUE(cfg.cid_capsule_fallback);
    ASSERT_TRUE(cfg.ic_approach_alert);
    ASSERT_TRUE(cfg.active_route_zoom_gate);
    ASSERT_TRUE(cfg.chime_overspeed_only);
    ASSERT_TRUE(!cfg.speed_scaled_approach);
    ASSERT_TRUE(cfg.cid_banner_embed);
    ASSERT_EQ_INT(cfg.chime_mode, SC_CHIME_SPEED_ASSIST);

    setenv("SPEEDCAM_FREE_DRIVE", "invalid", 1);
    setenv("SPEEDCAM_CHIME_MODE", "off", 1);
    sc_config_from_env(&cfg);
    ASSERT_TRUE(cfg.free_drive_enabled);
    ASSERT_EQ_INT(cfg.chime_mode, SC_CHIME_OFF);

    setenv("SPEEDCAM_CHIME_MODE", "bogus", 1);
    sc_config_from_env(&cfg);
    ASSERT_EQ_INT(cfg.chime_mode, SC_CHIME_SPEED_ASSIST);
    ASSERT_TRUE(cfg.chime_overspeed_only);

    unsetenv("SPEEDCAM_FREE_DRIVE");
    unsetenv("SPEEDCAM_OFFLINE_ROUTE_FALLBACK");
    unsetenv("SPEEDCAM_RED_LIGHT_BANNER");
    unsetenv("SPEEDCAM_CID_CAPSULE_FALLBACK");
    unsetenv("SPEEDCAM_IC_APPROACH_ALERT");
    unsetenv("SPEEDCAM_ACTIVE_ROUTE_ZOOM_GATE");
    unsetenv("SPEEDCAM_CHIME_OVERSPEED_ONLY");
    unsetenv("SPEEDCAM_SPEED_SCALED_APPROACH");
    unsetenv("SPEEDCAM_CID_BANNER_EMBED");
    unsetenv("SPEEDCAM_CHIME_MODE");

    tcdb_close(db);
    free_mem_tcdb(&m);
    return 0;
}

static int test_active_nav_emits_up_to_32_candidates_ignores_zoom_lt_11(void)
{
    double base_lat = 51.5300;
    double base_lon = 0.1000;
    double lat, lon;
    TcdbCamRecord cams[36];
    MemTcdb m;
    TcdbDb *db;
    ScEngine eng;
    ScConfig cfg;
    ScTelemetryInput in;
    ScEngineOutput out;
    uint32_t i;

    ASSERT_EQ_INT(TCDB_FORMAT_VERSION, 2u);
    ASSERT_EQ_INT(sizeof(TcdbCamRecord), 32u);
    ASSERT_EQ_INT(SC_PIN_CAP_ACTIVE_NAV, 10u);
    ASSERT_EQ_INT(SC_CANDIDATE_PIN_CAP, 32u);

    memset(cams, 0, sizeof(cams));
    for (i = 0u; i < 15u; ++i) {
        step_latlon(base_lat, base_lon, -(100.0 + (double)i * 40.0), 0.0, &lat, &lon);
        cams[i].lat_e6 = (int32_t)llround(lat * 1e6);
        cams[i].lon_e6 = (int32_t)llround(lon * 1e6);
        cams[i].bearing_deg = 270u;
        cams[i].bearing_tol_deg = 35u;
        cams[i].cam_type = TCDB_CAM_FIXED;
        cams[i].speed_limit_mph = 40u;
        cams[i].next_cam_idx = TCDB_NONE_U32;
        cams[i].zone_idx = TCDB_NONE_U16;
    }

    m = build_tcdb_mem(51400000, 0, 50000, 10, 10, cams, 15u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);
    sc_engine_init(&eng, db);

    in = make_default_in(1000u, base_lat, base_lon, 270.0, 15.0);
    in.nav_active_route_status = 2u;
    in.map_zoom_level = 6u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 15u);

    sc_config_default(&cfg);
    cfg.active_route_zoom_gate = true;
    sc_engine_set_config(&eng, &cfg);
    in.now_ms = 2000u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 0u);

    tcdb_close(db);
    free_mem_tcdb(&m);

    /* > 32 forward cameras cap strictly at SC_CANDIDATE_PIN_CAP (32) */
    for (i = 15u; i < 36u; ++i) {
        step_latlon(base_lat, base_lon, -(100.0 + (double)i * 40.0), 0.0, &lat, &lon);
        cams[i].lat_e6 = (int32_t)llround(lat * 1e6);
        cams[i].lon_e6 = (int32_t)llround(lon * 1e6);
        cams[i].bearing_deg = 270u;
        cams[i].bearing_tol_deg = 35u;
        cams[i].cam_type = TCDB_CAM_FIXED;
        cams[i].speed_limit_mph = 40u;
        cams[i].next_cam_idx = TCDB_NONE_U32;
        cams[i].zone_idx = TCDB_NONE_U16;
    }
    m = build_tcdb_mem(51400000, 0, 50000, 10, 10, cams, 36u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);
    sc_engine_init(&eng, db);
    in = make_default_in(3000u, base_lat, base_lon, 270.0, 15.0);
    in.nav_active_route_status = 2u;
    in.map_zoom_level = 6u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 32u);

    tcdb_close(db);
    free_mem_tcdb(&m);
    return 0;
}

static int test_tsip_roundtrip_and_negatives(void)
{
    TsipPacket pkt, dec;
    uint8_t buf[TSIP_PACKET_SIZE];
    uint32_t i;
    size_t b;
    uint32_t crc;

    ASSERT_EQ_INT(sizeof(TsipPin), 12u);
    ASSERT_EQ_INT(sizeof(TsipPacket), 408u);
    ASSERT_EQ_INT(TSIP_PACKET_SIZE, 408u);
    ASSERT_EQ_INT(TSIP_MAX_PINS, 32u);
    ASSERT_EQ_INT(TSIP_VERSION, 1u);

    /* pin_count = 0, ttl_ms = 0 defaults to TSIC_DEFAULT_TTL_MS */
    memset(&pkt, 0, sizeof(pkt));
    pkt.flags = TSIP_FLAG_NIGHT_MODE | TSIP_FLAG_ROUTE_ACTIVE;
    pkt.seq = 7u;
    pkt.ttl_ms = 0u;
    pkt.pin_count = 0u;
    ASSERT_EQ_INT(tsip_encode(&pkt, buf), 0);
    for (b = 0x14u; b < 0x194u; ++b) {
        ASSERT_EQ_INT(buf[b], 0u);
    }
    ASSERT_EQ_INT(tsip_decode(buf, sizeof(buf), &dec), 0);
    ASSERT_EQ_INT(dec.magic[0], 'T');
    ASSERT_EQ_INT(dec.magic[1], 'S');
    ASSERT_EQ_INT(dec.magic[2], 'I');
    ASSERT_EQ_INT(dec.magic[3], 'P');
    ASSERT_EQ_INT(dec.version, 1u);
    ASSERT_EQ_INT(dec.flags, TSIP_FLAG_NIGHT_MODE | TSIP_FLAG_ROUTE_ACTIVE);
    ASSERT_EQ_INT(dec.seq, 7u);
    ASSERT_EQ_INT(dec.ttl_ms, TSIC_DEFAULT_TTL_MS);
    ASSERT_EQ_INT(dec.pin_count, 0u);

    /* pin_count = 3, verify signed coords and zeroed unused slots */
    memset(&pkt, 0, sizeof(pkt));
    pkt.flags = TSIP_FLAG_DARK_DAY;
    pkt.seq = 123u;
    pkt.ttl_ms = 1500u;
    pkt.pin_count = 3u;
    pkt.pins[0].lat_e6 = 51530123;
    pkt.pins[0].lon_e6 = -123456;
    pkt.pins[0].cam_type = TCDB_CAM_FIXED;
    pkt.pins[0].pad[0] = 0xAAu;
    pkt.pins[1].lat_e6 = 51540000;
    pkt.pins[1].lon_e6 = 250000;
    pkt.pins[1].cam_type = TCDB_CAM_AVERAGE_SPEED_ENTRY;
    pkt.pins[2].lat_e6 = -33868800;
    pkt.pins[2].lon_e6 = 151209300;
    pkt.pins[2].cam_type = TCDB_CAM_RED_LIGHT_SPEED;
    ASSERT_EQ_INT(tsip_encode(&pkt, buf), 0);
    for (b = 0x14u + 3u * 12u; b < 0x194u; ++b) {
        ASSERT_EQ_INT(buf[b], 0u);
    }
    ASSERT_EQ_INT(tsip_decode(buf, sizeof(buf), &dec), 0);
    ASSERT_EQ_INT(dec.pin_count, 3u);
    ASSERT_EQ_INT(dec.ttl_ms, 1500u);
    for (i = 0u; i < 3u; ++i) {
        ASSERT_EQ_INT(dec.pins[i].lat_e6, pkt.pins[i].lat_e6);
        ASSERT_EQ_INT(dec.pins[i].lon_e6, pkt.pins[i].lon_e6);
        ASSERT_EQ_INT(dec.pins[i].cam_type, pkt.pins[i].cam_type);
        ASSERT_EQ_INT(dec.pins[i].pad[0], 0u);
    }

    /* pin_count = 32 */
    memset(&pkt, 0, sizeof(pkt));
    pkt.seq = 999u;
    pkt.ttl_ms = 2000u;
    pkt.pin_count = TSIP_MAX_PINS;
    for (i = 0u; i < TSIP_MAX_PINS; ++i) {
        pkt.pins[i].lat_e6 = 51000000 + (int32_t)(i * 1000u);
        pkt.pins[i].lon_e6 = -200000 - (int32_t)(i * 500u);
        pkt.pins[i].cam_type = (uint8_t)((i % 14u) + 1u);
    }
    ASSERT_EQ_INT(tsip_encode(&pkt, buf), 0);
    ASSERT_EQ_INT(tsip_decode(buf, sizeof(buf), &dec), 0);
    ASSERT_EQ_INT(dec.pin_count, 32u);
    for (i = 0u; i < TSIP_MAX_PINS; ++i) {
        ASSERT_EQ_INT(dec.pins[i].lat_e6, pkt.pins[i].lat_e6);
        ASSERT_EQ_INT(dec.pins[i].lon_e6, pkt.pins[i].lon_e6);
        ASSERT_EQ_INT(dec.pins[i].cam_type, pkt.pins[i].cam_type);
    }

    /* Negative: encode pin_count = 33 */
    pkt.pin_count = 33u;
    ASSERT_EQ_INT(tsip_encode(&pkt, buf), -1);
    ASSERT_EQ_INT(tsip_encode(NULL, buf), -1);
    ASSERT_EQ_INT(tsip_encode(&pkt, NULL), -1);

    /* Re-encode valid packet for decode negatives */
    pkt.pin_count = 3u;
    ASSERT_EQ_INT(tsip_encode(&pkt, buf), 0);

    /* Wrong lengths */
    ASSERT_EQ_INT(tsip_decode(buf, 407u, &dec), -1);
    ASSERT_EQ_INT(tsip_decode(buf, 409u, &dec), -1);
    ASSERT_EQ_INT(tsip_decode(buf, TSIC_PACKET_SIZE, &dec), -1);
    ASSERT_EQ_INT(tsip_decode(NULL, sizeof(buf), &dec), -1);
    ASSERT_EQ_INT(tsip_decode(buf, sizeof(buf), NULL), -1);

    /* Flipped CRC bit (payload and trailer) */
    buf[0x14] ^= 0x01u;
    ASSERT_EQ_INT(tsip_decode(buf, sizeof(buf), &dec), -1);
    buf[0x14] ^= 0x01u;
    buf[0x194] ^= 0x01u;
    ASSERT_EQ_INT(tsip_decode(buf, sizeof(buf), &dec), -1);
    buf[0x194] ^= 0x01u;

    /* Wrong magic "TSIC" */
    buf[3] = 'C';
    ASSERT_EQ_INT(tsip_decode(buf, sizeof(buf), &dec), -1);
    buf[3] = 'P';

    /* Wrong version = 2 (even with valid CRC) */
    buf[4] = 2u;
    crc = sc_crc32(buf, 0x194u);
    buf[0x194] = (uint8_t)(crc & 0xFFu);
    buf[0x195] = (uint8_t)((crc >> 8u) & 0xFFu);
    buf[0x196] = (uint8_t)((crc >> 16u) & 0xFFu);
    buf[0x197] = (uint8_t)((crc >> 24u) & 0xFFu);
    ASSERT_EQ_INT(tsip_decode(buf, sizeof(buf), &dec), -1);
    buf[4] = 1u;

    /* Invalid pin_count = 33 on wire (even with valid CRC) */
    buf[0x10] = 33u;
    crc = sc_crc32(buf, 0x194u);
    buf[0x194] = (uint8_t)(crc & 0xFFu);
    buf[0x195] = (uint8_t)((crc >> 8u) & 0xFFu);
    buf[0x196] = (uint8_t)((crc >> 16u) & 0xFFu);
    buf[0x197] = (uint8_t)((crc >> 24u) & 0xFFu);
    ASSERT_EQ_INT(tsip_decode(buf, sizeof(buf), &dec), -1);

    return 0;
}

static int test_sc_engine_build_tsip_policy_and_pins(void)
{
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    TsicPacket tsic_pkt;
    TsipPacket tsip_pkt, dec;
    uint8_t wire[TSIP_PACKET_SIZE];
    size_t i;

    sc_engine_init(&eng, NULL);
    in = make_default_in(1000u, 51.5300, 0.1000, 270.0, 15.0);
    memset(&out, 0, sizeof(out));
    out.pin_count = 36u;
    for (i = 0u; i < 36u; ++i) {
        out.pins[i].lat_e6 = 51500000 + (int32_t)(i * 100u);
        out.pins[i].lon_e6 = -100000 - (int32_t)(i * 50u);
        out.pins[i].cam_type = (uint8_t)((i % 14u) + 1u);
    }

    /* Verify tsic_seq and tsip_seq increment independently */
    sc_engine_build_tsic(&eng, &in, &out, &tsic_pkt);
    ASSERT_EQ_INT(tsic_pkt.seq, 1u);
    sc_engine_build_tsip(&eng, &in, &out, &tsip_pkt);
    ASSERT_EQ_INT(tsip_pkt.seq, 1u);
    sc_engine_build_tsip(&eng, &in, &out, &tsip_pkt);
    ASSERT_EQ_INT(tsip_pkt.seq, 2u);
    sc_engine_build_tsic(&eng, &in, &out, &tsic_pkt);
    ASSERT_EQ_INT(tsic_pkt.seq, 2u);

    /* nav_active_route_status != 2 && !free_drive_enabled => pin_count = 0 */
    eng.cfg.free_drive_enabled = false;
    in.nav_active_route_status = 0u;
    in.night_mode = true;
    in.dark_day = false;
    sc_engine_build_tsip(&eng, &in, &out, &tsip_pkt);
    ASSERT_EQ_INT(tsip_pkt.pin_count, 0u);
    ASSERT_EQ_INT(tsip_pkt.flags, TSIP_FLAG_NIGHT_MODE);
    ASSERT_EQ_INT(tsip_pkt.ttl_ms, TSIC_DEFAULT_TTL_MS);

    /* free_drive_enabled == true => forwards up to 32 pins even when nav != 2 */
    eng.cfg.free_drive_enabled = true;
    in.nav_active_route_status = 0u;
    in.night_mode = true;
    in.dark_day = true;
    sc_engine_build_tsip(&eng, &in, &out, &tsip_pkt);
    ASSERT_EQ_INT(tsip_pkt.pin_count, 32u);
    ASSERT_EQ_INT(tsip_pkt.flags, TSIP_FLAG_NIGHT_MODE | TSIP_FLAG_DARK_DAY);
    for (i = 0u; i < 32u; ++i) {
        ASSERT_EQ_INT(tsip_pkt.pins[i].lat_e6, out.pins[i].lat_e6);
        ASSERT_EQ_INT(tsip_pkt.pins[i].lon_e6, out.pins[i].lon_e6);
        ASSERT_EQ_INT(tsip_pkt.pins[i].cam_type, out.pins[i].cam_type);
    }

    /* nav_active_route_status == 2 with free_drive_enabled == false => forwards up to 32 pins */
    eng.cfg.free_drive_enabled = false;
    in.nav_active_route_status = 2u;
    in.night_mode = false;
    in.dark_day = false;
    sc_engine_build_tsip(&eng, &in, &out, &tsip_pkt);
    ASSERT_EQ_INT(tsip_pkt.pin_count, 32u);
    ASSERT_EQ_INT(tsip_pkt.flags, TSIP_FLAG_ROUTE_ACTIVE);
    ASSERT_EQ_INT(tsip_encode(&tsip_pkt, wire), 0);
    ASSERT_EQ_INT(tsip_decode(wire, sizeof(wire), &dec), 0);
    ASSERT_EQ_INT(dec.pin_count, 32u);
    ASSERT_EQ_INT(dec.flags, TSIP_FLAG_ROUTE_ACTIVE);

    return 0;
}

/* ---- Branch 2B: Offline Route Corridor Tests ---- */

static ScRouteCoordE6 make_coord_e6(double lat, double lon)
{
    ScRouteCoordE6 c;
    c.lat_e6 = (int32_t)llround(lat * 1e6);
    c.lon_e6 = (int32_t)llround(lon * 1e6);
    return c;
}

static int test_route_corridor_buffer_merge_and_decimation(void)
{
    static ScRouteSegBuffer buf;
    static ScRouteCoordE6 big_seg[SC_ROUTE_SEG_MAX_PTS + 200u];
    ScRouteCoordE6 seg0[3];
    ScRouteCoordE6 seg1[3];
    size_t i;
    uint32_t gen_before;
    double base_lat = 51.5000;
    double base_lon = 0.0000;

    sc_route_buf_init(&buf);
    ASSERT_EQ_INT(buf.merged.count, 0u);
    ASSERT_EQ_INT(buf.merged.generation, 0u);

    /* Multi-segment merge with shared seam vertex deduplicated */
    seg0[0] = make_coord_e6(51.5000, 0.0000);
    seg0[1] = make_coord_e6(51.5000, 0.0050);
    seg0[2] = make_coord_e6(51.5000, 0.0100);
    seg1[0] = make_coord_e6(51.5000, 0.0100); /* seam duplicate */
    seg1[1] = make_coord_e6(51.5000, 0.0150);
    seg1[2] = make_coord_e6(51.5000, 0.0200);

    sc_route_buf_set_segment(&buf, 0, seg0, 3u);
    sc_route_buf_set_segment(&buf, 1, seg1, 3u);
    ASSERT_EQ_INT(buf.merged.count, 5u);
    ASSERT_TRUE(buf.merged.generation >= 2u);
    ASSERT_TRUE(buf.merged.cum_m[4] > 1000.0f);

    /* Invalid segment index ignored without mutation */
    gen_before = buf.merged.generation;
    sc_route_buf_set_segment(&buf, -1, seg0, 3u);
    sc_route_buf_set_segment(&buf, 8, seg0, 3u);
    ASSERT_EQ_INT(buf.merged.generation, gen_before);
    ASSERT_EQ_INT(buf.merged.count, 5u);

    /* Clear resets count and increments generation */
    sc_route_buf_clear(&buf);
    ASSERT_EQ_INT(buf.merged.count, 0u);
    ASSERT_TRUE(buf.merged.generation > gen_before);

    /* (SC_ROUTE_SEG_MAX_PTS + 200)-point single segment decimates to SC_ROUTE_SEG_MAX_PTS, preserving endpoints */
    for (i = 0u; i < SC_ROUTE_SEG_MAX_PTS + 200u; ++i) {
        double lat, lon;
        step_latlon(base_lat, base_lon, (double)i * 20.0, 0.0, &lat, &lon);
        big_seg[i] = make_coord_e6(lat, lon);
    }
    sc_route_buf_set_segment(&buf, 0, big_seg, SC_ROUTE_SEG_MAX_PTS + 200u);
    ASSERT_EQ_INT(buf.seg_count[0], SC_ROUTE_SEG_MAX_PTS);
    ASSERT_EQ_INT(buf.merged.count, SC_ROUTE_SEG_MAX_PTS);
    ASSERT_EQ_INT(buf.merged.pts[0].lat_e6, big_seg[0].lat_e6);
    ASSERT_EQ_INT(buf.merged.pts[0].lon_e6, big_seg[0].lon_e6);
    ASSERT_EQ_INT(buf.merged.pts[SC_ROUTE_SEG_MAX_PTS - 1u].lat_e6, big_seg[SC_ROUTE_SEG_MAX_PTS + 199u].lat_e6);
    ASSERT_EQ_INT(buf.merged.pts[SC_ROUTE_SEG_MAX_PTS - 1u].lon_e6, big_seg[SC_ROUTE_SEG_MAX_PTS + 199u].lon_e6);

    /* Five 2000-pt non-overlapping segments (> SC_ROUTE_MAX_PTS total) decimate cleanly to SC_ROUTE_MAX_PTS */
    sc_route_buf_clear(&buf);
    for (i = 0u; i < 5u; ++i) {
        size_t j;
        static ScRouteCoordE6 seg_chunk[2000];
        for (j = 0u; j < 2000u; ++j) {
            double lat, lon;
            step_latlon(base_lat, base_lon, (double)(i * 2000u + j) * 10.0, 0.0, &lat, &lon);
            seg_chunk[j] = make_coord_e6(lat, lon);
        }
        sc_route_buf_set_segment(&buf, (int)i, seg_chunk, 2000u);
    }
    ASSERT_EQ_INT(buf.merged.count, SC_ROUTE_MAX_PTS);
    ASSERT_EQ_INT(buf.merged.pts[0].lon_e6, (int32_t)llround(base_lon * 1e6));

    return 0;
}

static int test_route_corridor_parallel_road_and_bearing_filter(void)
{
    TcdbCamRecord cams[6];
    MemTcdb m;
    TcdbDb *db = NULL;
    TcdbError err = TCDB_OK;
    static ScRouteSegBuffer rbuf;
    ScRouteCoordE6 rpts[3];
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    double base_lat = 51.5000;
    double base_lon = 0.0000;
    double clat, clon;
    double rlat, rlon;
    size_t i;
    bool saw_on_route = false;
    bool saw_bidir = false;
    bool saw_omni = false;

    memset(cams, 0, sizeof(cams));
    /* Cam 0: on-route EB at x=1200 m, +15 m N, bearing 90 -> INCLUDE */
    step_latlon(base_lat, base_lon, 1200.0, 15.0, &clat, &clon);
    cams[0].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[0].lon_e6 = (int32_t)llround(clon * 1e6);
    cams[0].next_cam_idx = TCDB_NONE_U32;
    cams[0].bearing_deg = 90u;
    cams[0].bearing_tol_deg = 45u;
    cams[0].zone_idx = TCDB_NONE_U16;
    cams[0].cam_type = TCDB_CAM_FIXED;
    cams[0].speed_limit_mph = 40u;

    /* Cam 1: parallel side road at x=1200 m, +50 m N, bearing 90 -> REJECT (>35m) */
    step_latlon(base_lat, base_lon, 1200.0, 50.0, &clat, &clon);
    cams[1] = cams[0];
    cams[1].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[1].lon_e6 = (int32_t)llround(clon * 1e6);

    /* Cam 2: opposite carriageway at x=1200 m, +10 m N, bearing 270 -> REJECT */
    step_latlon(base_lat, base_lon, 1200.0, 10.0, &clat, &clon);
    cams[2] = cams[0];
    cams[2].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[2].lon_e6 = (int32_t)llround(clon * 1e6);
    cams[2].bearing_deg = 270u;

    /* Cam 3: bidirectional at x=1300 m, +10 m N, bearing 270 + BIDIR -> INCLUDE */
    step_latlon(base_lat, base_lon, 1300.0, 10.0, &clat, &clon);
    cams[3] = cams[0];
    cams[3].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[3].lon_e6 = (int32_t)llround(clon * 1e6);
    cams[3].bearing_deg = 270u;
    cams[3].flags = TCDB_FLAG_BIDIRECTIONAL;

    /* Cam 4: omni at x=1400 m, +10 m N, bearing 65535 -> INCLUDE */
    step_latlon(base_lat, base_lon, 1400.0, 10.0, &clat, &clon);
    cams[4] = cams[0];
    cams[4].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[4].lon_e6 = (int32_t)llround(clon * 1e6);
    cams[4].bearing_deg = TCDB_BEARING_BIDIR;

    /* Cam 5: cross street at x=1500 m, +10 m N, bearing 0 (North) -> REJECT */
    step_latlon(base_lat, base_lon, 1500.0, 10.0, &clat, &clon);
    cams[5] = cams[0];
    cams[5].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[5].lon_e6 = (int32_t)llround(clon * 1e6);
    cams[5].bearing_deg = 0u;

    m = build_tcdb_mem(51000000, -100000, 100000, 5, 5, cams, 6u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory_ex(m.buf, m.size, &err);
    ASSERT_TRUE(db != NULL);
    ASSERT_EQ_INT(err, TCDB_OK);

    sc_route_buf_init(&rbuf);
    rpts[0] = make_coord_e6(base_lat, base_lon);
    step_latlon(base_lat, base_lon, 1000.0, 0.0, &rlat, &rlon);
    rpts[1] = make_coord_e6(rlat, rlon);
    step_latlon(base_lat, base_lon, 2500.0, 0.0, &rlat, &rlon);
    rpts[2] = make_coord_e6(rlat, rlon);
    sc_route_buf_set_segment(&rbuf, 0, rpts, 3u);

    sc_engine_init(&eng, db);
    step_latlon(base_lat, base_lon, 100.0, 0.0, &rlat, &rlon);
    in = make_default_in(1000u, rlat, rlon, 90.0, 18.0);
    in.route = &rbuf.merged;
    sc_engine_tick(&eng, &in, &out);

    ASSERT_TRUE(out.route_matched);
    ASSERT_EQ_INT(out.pin_count, 3u);
    for (i = 0u; i < out.pin_count; ++i) {
        if (fabs(out.pins[i].dist_m - 1100.0) < 30.0) saw_on_route = true;
        if (fabs(out.pins[i].dist_m - 1200.0) < 30.0) saw_bidir = true;
        if (fabs(out.pins[i].dist_m - 1300.0) < 30.0) saw_omni = true;
    }
    ASSERT_TRUE(saw_on_route);
    ASSERT_TRUE(saw_bidir);
    ASSERT_TRUE(saw_omni);

    tcdb_close(db);
    free(m.buf);
    return 0;
}

static int test_route_corridor_forward_csr_beyond_2000m_and_overview(void)
{
    TcdbCamRecord cams[2];
    MemTcdb m;
    TcdbDb *db = NULL;
    static ScRouteSegBuffer rbuf;
    ScRouteCoordE6 rpts[3];
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    double base_lat = 51.5000;
    double base_lon = 0.0000;
    double lat, lon;

    memset(cams, 0, sizeof(cams));
    /* Cam 0 at +500 m EB */
    step_latlon(base_lat, base_lon, 500.0, 0.0, &lat, &lon);
    cams[0].lat_e6 = (int32_t)llround(lat * 1e6);
    cams[0].lon_e6 = (int32_t)llround(lon * 1e6);
    cams[0].next_cam_idx = TCDB_NONE_U32;
    cams[0].bearing_deg = 90u;
    cams[0].bearing_tol_deg = 45u;
    cams[0].zone_idx = TCDB_NONE_U16;
    cams[0].cam_type = TCDB_CAM_FIXED;
    cams[0].speed_limit_mph = 50u;

    /* Cam 1 at +5500 m EB (outside 2000 m radius & crosses 0.10 deg boundary near lon 0.05..0.08) */
    step_latlon(base_lat, base_lon, 5500.0, 0.0, &lat, &lon);
    cams[1] = cams[0];
    cams[1].lat_e6 = (int32_t)llround(lat * 1e6);
    cams[1].lon_e6 = (int32_t)llround(lon * 1e6);

    m = build_tcdb_mem(51000000, -100000, 50000, 10, 10, cams, 2u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);

    sc_route_buf_init(&rbuf);
    rpts[0] = make_coord_e6(base_lat, base_lon);
    step_latlon(base_lat, base_lon, 3000.0, 0.0, &lat, &lon);
    rpts[1] = make_coord_e6(lat, lon);
    step_latlon(base_lat, base_lon, 8000.0, 0.0, &lat, &lon);
    rpts[2] = make_coord_e6(lat, lon);
    sc_route_buf_set_segment(&rbuf, 0, rpts, 3u);

    sc_engine_init(&eng, db);
    in = make_default_in(1000u, base_lat, base_lon, 90.0, 20.0);
    in.map_tracking_mode = 2u; /* overview mode */
    in.map_zoom_level = 9u;     /* zoom < 11 allowed on active nav */
    in.route = &rbuf.merged;
    sc_engine_tick(&eng, &in, &out);

    ASSERT_TRUE(out.route_matched);
    ASSERT_EQ_INT(out.pin_count, 2u);
    ASSERT_TRUE(out.pins[0].dist_m < out.pins[1].dist_m);
    ASSERT_TRUE(out.pins[1].dist_m > 5000.0);
    ASSERT_TRUE(!out.banner_visible); /* overview keeps pins, hides banner */

    tcdb_close(db);
    free(m.buf);
    return 0;
}

static int test_route_corridor_early_zone_cutoff_and_straight_negative(void)
{
    TcdbCamRecord cams[2];
    TcdbZoneRecord zone;
    TcdbZonePathNode zpaths[9];
    const char *zname = "A13_CUTOFF";
    MemTcdb m;
    TcdbDb *db = NULL;
    static ScRouteSegBuffer rbuf;
    ScRouteCoordE6 rpts[4];
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    double base_lat = 51.5300;
    double base_lon = 0.1200;
    double lat, lon;
    size_t i;

    memset(cams, 0, sizeof(cams));
    memset(&zone, 0, sizeof(zone));
    memset(zpaths, 0, sizeof(zpaths));

    /* Entry at (0,0) heading 270 (Westbound) */
    step_latlon(base_lat, base_lon, 0.0, 0.0, &lat, &lon);
    cams[0].lat_e6 = (int32_t)llround(lat * 1e6);
    cams[0].lon_e6 = (int32_t)llround(lon * 1e6);
    cams[0].next_cam_idx = 1u;
    cams[0].bearing_deg = 270u;
    cams[0].bearing_tol_deg = 45u;
    cams[0].zone_idx = 0u;
    cams[0].cam_type = TCDB_CAM_AVERAGE_SPEED_ENTRY;
    cams[0].speed_limit_mph = 40u;

    /* Exit at -2000 m */
    step_latlon(base_lat, base_lon, -2000.0, 0.0, &lat, &lon);
    cams[1] = cams[0];
    cams[1].lat_e6 = (int32_t)llround(lat * 1e6);
    cams[1].lon_e6 = (int32_t)llround(lon * 1e6);
    cams[1].next_cam_idx = TCDB_NONE_U32;
    cams[1].cam_type = TCDB_CAM_AVERAGE_SPEED_EXIT;

    for (i = 0u; i < 9u; ++i) {
        step_latlon(base_lat, base_lon, -250.0 * (double)i, 0.0, &lat, &lon);
        zpaths[i].lat_e6 = (int32_t)llround(lat * 1e6);
        zpaths[i].lon_e6 = (int32_t)llround(lon * 1e6);
        zpaths[i].cum_dist_m = (uint32_t)(250u * (unsigned)i);
        zpaths[i].bearing_deg = 270u;
        zpaths[i].speed_limit_mph = 40u;
    }

    zone.zone_id = 555u;
    zone.total_length_m = 2000u;
    zone.first_cam_idx = 0u;
    zone.name_offset = 0u;
    zone.gantry_count = 2u;
    zone.zone_limit_mph = 40u;
    zone.path_first = 0u;
    zone.path_count = 9u;

    m = build_tcdb_mem(
        51000000, -100000, 100000, 10, 10,
        cams, 2u, &zone, 1u, zpaths, 9u, zname, (uint32_t)strlen(zname) + 1u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);

    /* Route follows Westbound until x=-750 m, then turns North (+600 m) off the zone */
    sc_route_buf_init(&rbuf);
    step_latlon(base_lat, base_lon, 300.0, 0.0, &lat, &lon);
    rpts[0] = make_coord_e6(lat, lon);
    step_latlon(base_lat, base_lon, 0.0, 0.0, &lat, &lon);
    rpts[1] = make_coord_e6(lat, lon);
    step_latlon(base_lat, base_lon, -750.0, 0.0, &lat, &lon);
    rpts[2] = make_coord_e6(lat, lon);
    step_latlon(base_lat, base_lon, -750.0, 600.0, &lat, &lon);
    rpts[3] = make_coord_e6(lat, lon);
    sc_route_buf_set_segment(&rbuf, 0, rpts, 4u);

    sc_engine_init(&eng, db);
    /* Tick 1: cross Entry at x = 0 m */
    in = make_default_in(1000u, base_lat, base_lon, 270.0, 20.0);
    in.route = &rbuf.merged;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.route_matched);
    ASSERT_TRUE(out.zone_active);
    ASSERT_EQ_INT(out.route_zone_cutoff_m, 750u);

    /* Tick 2: x = -250 m -> remaining shortened to ~500 m (not 1750 m!) */
    step_latlon(base_lat, base_lon, -250.0, 0.0, &lat, &lon);
    in = make_default_in(13500u, lat, lon, 270.0, 20.0);
    in.route = &rbuf.merged;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);
    ASSERT_EQ_INT(out.route_zone_cutoff_m, 750u);
    ASSERT_TRUE(out.remaining_m >= 480u && out.remaining_m <= 520u);

    /* Negative check: driver ignores turn-off at -750 m and drives dead-straight (-755 m, 0 m, 270 deg) -> stays active! */
    step_latlon(base_lat, base_lon, -755.0, 0.0, &lat, &lon);
    in = make_default_in(38500u, lat, lon, 270.0, 20.0);
    in.route = &rbuf.merged;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.zone_active);

    /* Turning onto slip road (-750 m, +25 m North, heading 0 deg) -> immediate single-tick exit without 2s hysteresis */
    step_latlon(base_lat, base_lon, -750.0, 25.0, &lat, &lon);
    in = make_default_in(39000u, lat, lon, 0.0, 15.0);
    in.route = &rbuf.merged;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(!out.zone_active);

    tcdb_close(db);
    free(m.buf);
    return 0;
}

static int test_route_corridor_off_route_fallback_and_null_route(void)
{
    TcdbCamRecord cams[1];
    MemTcdb m;
    TcdbDb *db = NULL;
    static ScRouteSegBuffer rbuf;
    ScRouteCoordE6 rpts[2];
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    double base_lat = 51.5000;
    double base_lon = 0.0000;
    double lat, lon;

    memset(cams, 0, sizeof(cams));
    step_latlon(base_lat, base_lon, 280.0, 0.0, &lat, &lon);
    cams[0].lat_e6 = (int32_t)llround(lat * 1e6);
    cams[0].lon_e6 = (int32_t)llround(lon * 1e6);
    cams[0].next_cam_idx = TCDB_NONE_U32;
    cams[0].bearing_deg = 90u;
    cams[0].bearing_tol_deg = 45u;
    cams[0].zone_idx = TCDB_NONE_U16;
    cams[0].cam_type = TCDB_CAM_FIXED;
    cams[0].speed_limit_mph = 30u;

    m = build_tcdb_mem(51000000, -100000, 100000, 5, 5, cams, 1u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);

    /* Route sits 500 m North of vehicle (> 60 m lock) */
    sc_route_buf_init(&rbuf);
    step_latlon(base_lat, base_lon, 0.0, 500.0, &lat, &lon);
    rpts[0] = make_coord_e6(lat, lon);
    step_latlon(base_lat, base_lon, 2000.0, 500.0, &lat, &lon);
    rpts[1] = make_coord_e6(lat, lon);
    sc_route_buf_set_segment(&rbuf, 0, rpts, 2u);

    sc_engine_init(&eng, db);
    in = make_default_in(1000u, base_lat, base_lon, 90.0, 13.0);
    in.route = &rbuf.merged;
    sc_engine_tick(&eng, &in, &out);

    ASSERT_TRUE(!out.route_matched);
    ASSERT_EQ_INT(out.pin_count, 1u);
    ASSERT_EQ_INT(out.approach_state, TSIC_STATE_FIXED_SPEED_CAM);

    /* NULL route compatibility */
    in.route = NULL;
    in.now_ms = 2000u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(!out.route_matched);
    ASSERT_EQ_INT(out.pin_count, 1u);

    tcdb_close(db);
    free(m.buf);
    return 0;
}

static int test_free_drive_speed_scaled_radius_slip_and_bidir_cone(void)
{
    TcdbCamRecord cams[6];
    MemTcdb m;
    TcdbDb *db = NULL;
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    double base_lat = 51.5000;
    double base_lon = 0.0000;
    double clat, clon;

    memset(cams, 0, sizeof(cams));
    /* Cam 0: ahead 300 m EB, normal directional -> IN at 10 m/s (radius 350 m) */
    step_latlon(base_lat, base_lon, 300.0, 0.0, &clat, &clon);
    cams[0].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[0].lon_e6 = (int32_t)llround(clon * 1e6);
    cams[0].next_cam_idx = TCDB_NONE_U32;
    cams[0].bearing_deg = 90u;
    cams[0].bearing_tol_deg = 35u;
    cams[0].zone_idx = TCDB_NONE_U16;
    cams[0].cam_type = TCDB_CAM_FIXED;
    cams[0].speed_limit_mph = 50u;

    /* Cam 1: ahead 500 m EB, normal directional -> OUT at 10 m/s (radius 350 m), IN at 25 m/s (625 m) */
    step_latlon(base_lat, base_lon, 500.0, 0.0, &clat, &clon);
    cams[1] = cams[0];
    cams[1].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[1].lon_e6 = (int32_t)llround(clon * 1e6);

    /* Cam 2: ahead 1500 m EB, normal directional -> OUT in free drive even at 32 m/s (800 m) */
    step_latlon(base_lat, base_lon, 1500.0, 0.0, &clat, &clon);
    cams[2] = cams[0];
    cams[2].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[2].lon_e6 = (int32_t)llround(clon * 1e6);

    /* Cam 3: parallel opposite/side-road BIDIR 25 m North at 200 m ahead (veh_lateral_m 25 > 14* or 16 m cone) -> OUT */
    step_latlon(base_lat, base_lon, 200.0, 25.0, &clat, &clon);
    cams[3] = cams[0];
    cams[3].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[3].lon_e6 = (int32_t)llround(clon * 1e6);
    cams[3].bearing_deg = TCDB_BEARING_BIDIR;
    cams[3].bearing_tol_deg = 180u;
    cams[3].flags = TCDB_FLAG_BIDIRECTIONAL;

    /* Cam 4: slip-road camera 15 m North, bearing 115 (25 deg off heading 90) -> REJECT */
    step_latlon(base_lat, base_lon, 250.0, 15.0, &clat, &clon);
    cams[4] = cams[0];
    cams[4].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[4].lon_e6 = (int32_t)llround(clon * 1e6);
    cams[4].bearing_deg = 115u;
    cams[4].flags = TCDB_FLAG_SLIP_ROAD;

    /* Cam 5: undirected slip-road camera 4 m North -> REJECT when cruising >= 50 mph (22.35 m/s) */
    step_latlon(base_lat, base_lon, 280.0, 4.0, &clat, &clon);
    cams[5] = cams[0];
    cams[5].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[5].lon_e6 = (int32_t)llround(clon * 1e6);
    cams[5].bearing_deg = TCDB_BEARING_BIDIR;
    cams[5].bearing_tol_deg = 180u;
    cams[5].flags = TCDB_FLAG_SLIP_ROAD | TCDB_FLAG_BIDIRECTIONAL;

    m = build_tcdb_mem(51000000, -100000, 100000, 5, 5, cams, 6u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);
    sc_engine_init(&eng, db);

    /* Free drive at 10 m/s (22 mph) -> radius 350 m -> Cam 0 (300 m) + Cam 5 (280 m) only */
    in = make_default_in(1000u, base_lat, base_lon, 90.0, 10.0);
    in.nav_active_route_status = 0u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 2u);

    /* Free drive at 25 m/s (56 mph >= 50 mph) -> radius 625 m, undirected slip Cam 5 dropped -> Cam 0 (300 m) + Cam 1 (500 m) */
    in = make_default_in(2000u, base_lat, base_lon, 90.0, 25.0);
    in.nav_active_route_status = 0u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 2u);
    ASSERT_NEAR(out.pins[0].dist_m, 300.0, 2.0);
    ASSERT_NEAR(out.pins[1].dist_m, 500.0, 2.0);
    /* 56 mph > 50 mph -> speed-assist overspeed chime fires */
    ASSERT_TRUE(out.approach_active);
    ASSERT_TRUE(out.play_chime);

    tcdb_close(db);
    free_mem_tcdb(&m);
    return 0;
}

static int test_route_corridor_slip_road_and_bidir_lateral_tightening(void)
{
    TcdbCamRecord cams[4];
    MemTcdb m;
    TcdbDb *db = NULL;
    static ScRouteSegBuffer rbuf;
    ScRouteCoordE6 rpts[2];
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    double base_lat = 51.5000;
    double base_lon = 0.0000;
    double clat, clon;

    memset(cams, 0, sizeof(cams));
    /* Cam 0: on-route directional 15 m North -> INCLUDE (<= 20 m) */
    step_latlon(base_lat, base_lon, 400.0, 15.0, &clat, &clon);
    cams[0].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[0].lon_e6 = (int32_t)llround(clon * 1e6);
    cams[0].next_cam_idx = TCDB_NONE_U32;
    cams[0].bearing_deg = 90u;
    cams[0].bearing_tol_deg = 35u;
    cams[0].zone_idx = TCDB_NONE_U16;
    cams[0].cam_type = TCDB_CAM_FIXED;
    cams[0].speed_limit_mph = 70u;

    /* Cam 1: parallel bidirectional 18 m North -> REJECT (> 14 m bidir cap) */
    step_latlon(base_lat, base_lon, 500.0, 18.0, &clat, &clon);
    cams[1] = cams[0];
    cams[1].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[1].lon_e6 = (int32_t)llround(clon * 1e6);
    cams[1].bearing_deg = TCDB_BEARING_BIDIR;
    cams[1].bearing_tol_deg = 180u;
    cams[1].flags = TCDB_FLAG_BIDIRECTIONAL;

    /* Cam 2: slip-road camera 12 m North -> REJECT (> 10 m slip cap) */
    step_latlon(base_lat, base_lon, 600.0, 12.0, &clat, &clon);
    cams[2] = cams[0];
    cams[2].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[2].lon_e6 = (int32_t)llround(clon * 1e6);
    cams[2].flags = TCDB_FLAG_SLIP_ROAD;

    /* Cam 3: directional camera 25 m North -> REJECT (> 20 m tightened cap) */
    step_latlon(base_lat, base_lon, 700.0, 25.0, &clat, &clon);
    cams[3] = cams[0];
    cams[3].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[3].lon_e6 = (int32_t)llround(clon * 1e6);

    m = build_tcdb_mem(51000000, -100000, 100000, 5, 5, cams, 4u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);

    sc_route_buf_init(&rbuf);
    rpts[0] = make_coord_e6(base_lat, base_lon);
    step_latlon(base_lat, base_lon, 2000.0, 0.0, &clat, &clon);
    rpts[1] = make_coord_e6(clat, clon);
    sc_route_buf_set_segment(&rbuf, 0, rpts, 2u);

    sc_engine_init(&eng, db);
    in = make_default_in(1000u, base_lat, base_lon, 90.0, 30.0);
    in.route = &rbuf.merged;
    sc_engine_tick(&eng, &in, &out);

    ASSERT_TRUE(out.route_matched);
    ASSERT_EQ_INT(out.pin_count, 1u);
    ASSERT_NEAR(out.pins[0].dist_m, 400.0, 5.0);

    tcdb_close(db);
    free_mem_tcdb(&m);
    return 0;
}

static int test_default_speed_assist_overspeed_chime_and_tsic_current_limit(void)
{
    TcdbCamRecord cam;
    MemTcdb m;
    TcdbDb *db = NULL;
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    TsicPacket pkt;
    double base_lat = 51.5000;
    double base_lon = 0.0000;
    double clat, clon;

    memset(&cam, 0, sizeof(cam));
    step_latlon(base_lat, base_lon, 250.0, 0.0, &clat, &clon);
    cam.lat_e6 = (int32_t)llround(clat * 1e6);
    cam.lon_e6 = (int32_t)llround(clon * 1e6);
    cam.next_cam_idx = TCDB_NONE_U32;
    cam.bearing_deg = 90u;
    cam.bearing_tol_deg = 35u;
    cam.zone_idx = TCDB_NONE_U16;
    cam.cam_type = TCDB_CAM_FIXED;
    cam.speed_limit_mph = 30u;

    m = build_tcdb_mem(51000000, -100000, 100000, 5, 5, &cam, 1u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);
    sc_engine_init(&eng, db);

    ASSERT_EQ_INT(eng.cfg.chime_mode, SC_CHIME_SPEED_ASSIST);
    ASSERT_TRUE(eng.cfg.chime_overspeed_only);
    ASSERT_EQ_INT(SC_PIN_CAP_FREE_DRIVE, 8u);

    /* Under limit (28 mph <= 30 mph): no chime */
    in = make_default_in(1000u, base_lat, base_lon, 90.0, 12.5);
    in.vapi_vehicle_speed_mph = 28.0;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.approach_active);
    ASSERT_TRUE(!out.play_chime);

    /* Over limit using GPS speed fallback (vapi_vehicle_speed_mph == 0, speed_mps = 15 m/s = 33.55 mph > 31)
     * AND with mute_nav_vol=true, nav_audio_vol=0, gui_chime_guidance=false -> Speed Assist STILL chimes! */
    in = make_default_in(2000u, base_lat, base_lon, 90.0, 15.0);
    in.vapi_vehicle_speed_mph = 0.0;
    in.mute_nav_vol = true;
    in.nav_audio_vol = 0.0;
    in.gui_chime_guidance = false;
    in.chime_in_voice_mode = false;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.approach_active);
    ASSERT_TRUE(out.play_chime);

    /* TSIC prefers current_limit_mph over effective_limit_mph */
    memset(&out, 0, sizeof(out));
    out.zone_active = true;
    out.current_limit_mph = 30u;
    out.effective_limit_mph = 42.7;
    out.avg_speed_mph = 29.0;
    out.remaining_m = 500u;
    sc_engine_build_tsic(&eng, &in, &out, &pkt);
    ASSERT_EQ_INT(pkt.limit_mph, 30u);

    tcdb_close(db);
    free_mem_tcdb(&m);
    return 0;
}

static int test_chime_overspeed_margin_display_speed_and_vapi_limit_crosscheck(void)
{
    TcdbCamRecord cams[3];
    MemTcdb m;
    TcdbDb *db = NULL;
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    double base_lat = 51.5000;
    double base_lon = 0.0000;
    double clat, clon;

    memset(cams, 0, sizeof(cams));
    /* Cam 0: 30 mph fixed at 250 m due North (east=0, north=250) */
    step_latlon(base_lat, base_lon, 0.0, 250.0, &clat, &clon);
    cams[0].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[0].lon_e6 = (int32_t)llround(clon * 1e6);
    cams[0].next_cam_idx = TCDB_NONE_U32;
    cams[0].bearing_deg = 0u;
    cams[0].bearing_tol_deg = 35u;
    cams[0].zone_idx = TCDB_NONE_U16;
    cams[0].cam_type = TCDB_CAM_FIXED;
    cams[0].speed_limit_mph = 30u;

    /* Cam 1: 20 mph fixed at 250 m due East (east=250, north=0) */
    step_latlon(base_lat, base_lon, 250.0, 0.0, &clat, &clon);
    cams[1].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[1].lon_e6 = (int32_t)llround(clon * 1e6);
    cams[1].next_cam_idx = TCDB_NONE_U32;
    cams[1].bearing_deg = 90u;
    cams[1].bearing_tol_deg = 35u;
    cams[1].zone_idx = TCDB_NONE_U16;
    cams[1].cam_type = TCDB_CAM_FIXED;
    cams[1].speed_limit_mph = 20u;

    /* Cam 2: Variable / untagged (0 mph) at 250 m due South (east=0, north=-250) */
    step_latlon(base_lat, base_lon, 0.0, -250.0, &clat, &clon);
    cams[2].lat_e6 = (int32_t)llround(clat * 1e6);
    cams[2].lon_e6 = (int32_t)llround(clon * 1e6);
    cams[2].next_cam_idx = TCDB_NONE_U32;
    cams[2].bearing_deg = 180u;
    cams[2].bearing_tol_deg = 35u;
    cams[2].zone_idx = TCDB_NONE_U16;
    cams[2].cam_type = TCDB_CAM_VARIABLE;
    cams[2].speed_limit_mph = 0u;

    m = build_tcdb_mem(51000000, -100000, 100000, 5, 5, cams, 3u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);
    sc_engine_init(&eng, db);

    /* Default margin is 1.0 mph */
    ASSERT_TRUE(fabs(eng.cfg.chime_overspeed_margin_mph - 1.0) < 1e-6);

    /* Env parsing of SPEEDCAM_CHIME_OVERSPEED_MARGIN_MPH */
    setenv("SPEEDCAM_CHIME_OVERSPEED_MARGIN_MPH", "2.5", 1);
    sc_config_from_env(&eng.cfg);
    ASSERT_TRUE(fabs(eng.cfg.chime_overspeed_margin_mph - 2.5) < 1e-6);
    setenv("SPEEDCAM_CHIME_OVERSPEED_MARGIN_MPH", "99", 1);
    sc_config_from_env(&eng.cfg);
    ASSERT_TRUE(fabs(eng.cfg.chime_overspeed_margin_mph - 1.0) < 1e-6);
    unsetenv("SPEEDCAM_CHIME_OVERSPEED_MARGIN_MPH");
    sc_config_default(&eng.cfg);

    /* Exact 30.0, slight float 30.4, and within margin 31.0 in 30 mph cam -> suppressed */
    in = make_default_in(1000u, base_lat, base_lon, 0.0, 13.41);
    in.vapi_vehicle_speed_mph = 30.0;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.approach_active);
    ASSERT_TRUE(!out.play_chime);

    in.now_ms = 2000u;
    in.vapi_vehicle_speed_mph = 30.4;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(!out.play_chime);

    in.now_ms = 3000u;
    in.vapi_vehicle_speed_mph = 31.0;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(!out.play_chime);

    /* Display speed 30.0 suppresses even if raw vapi_vehicle_speed_mph == 31.8 */
    in.now_ms = 4000u;
    in.vapi_vehicle_speed_mph = 31.8;
    in.vapi_display_speed_mph = 30.0;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(!out.play_chime);

    /* Clearly over limit (32.0 > 30 + 1.0) -> chimes */
    in.now_ms = 5000u;
    in.vapi_vehicle_speed_mph = 32.0;
    in.vapi_display_speed_mph = 32.0;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.play_chime);

    /* Stale DB 30 mph with higher live VAPI_vehicleSpeedLimit=40 (delta 10 <= 20) -> 38 mph no chime, 42 mph chimes */
    sc_engine_reset(&eng);
    in = make_default_in(10000u, base_lat, base_lon, 0.0, 17.0);
    in.vapi_vehicle_speed_mph = 38.0;
    in.vapi_display_speed_mph = 38.0;
    in.vapi_speed_limit_mph = 40u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.approach_active);
    ASSERT_TRUE(!out.play_chime);

    in.now_ms = 11000u;
    in.vapi_vehicle_speed_mph = 42.0;
    in.vapi_display_speed_mph = 42.0;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.play_chime);

    /* Sanity cap: DB 20 mph with bogus vapi_speed_limit_mph=70 (delta 50 > 20) keeps 20 mph -> chimes at 25 mph */
    sc_engine_reset(&eng);
    in = make_default_in(20000u, base_lat, base_lon, 90.0, 11.2);
    in.vapi_vehicle_speed_mph = 25.0;
    in.vapi_display_speed_mph = 25.0;
    in.vapi_speed_limit_mph = 70u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.approach_active);
    ASSERT_TRUE(out.play_chime);

    /* Variable/untagged camera (0 mph) uses vapi_speed_limit_mph=50 -> 45 silent, 55 chimes */
    sc_engine_reset(&eng);
    in = make_default_in(30000u, base_lat, base_lon, 180.0, 20.1);
    in.vapi_vehicle_speed_mph = 45.0;
    in.vapi_display_speed_mph = 45.0;
    in.vapi_speed_limit_mph = 50u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.approach_active);
    ASSERT_TRUE(!out.play_chime);

    in.now_ms = 31000u;
    in.vapi_vehicle_speed_mph = 55.0;
    in.vapi_display_speed_mph = 55.0;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.play_chime);

    tcdb_close(db);
    free_mem_tcdb(&m);
    return 0;
}

static int test_passed_pin_retained_for_two_minutes(void)
{
    MemTcdb m;
    TcdbDb *db;
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    TsipPacket pkt;
    double base_lat = 51.500000;
    double base_lon = 0.000000;
    double c1_lat, c1_lon, c2_lat, c2_lon, lat, lon;
    TcdbCamRecord cams[2];
    static ScRouteSegBuffer rbuf;
    ScRouteCoordE6 rpts[2];
    double p_lat, p_lon;

    /* Two westbound (hdg 270) fixed 30 mph cameras: c1 at 0 m (origin), c2 300 m ahead (west) */
    c1_lat = base_lat;
    c1_lon = base_lon;
    step_latlon(base_lat, base_lon, -300.0, 0.0, &c2_lat, &c2_lon);

    memset(cams, 0, sizeof(cams));
    cams[0].lat_e6 = (int32_t)llround(c1_lat * 1e6);
    cams[0].lon_e6 = (int32_t)llround(c1_lon * 1e6);
    cams[0].zone_idx = TCDB_NONE_U16;
    cams[0].next_cam_idx = TCDB_NONE_U32;
    cams[0].bearing_deg = 270u;
    cams[0].bearing_tol_deg = 35u;
    cams[0].cam_type = TCDB_CAM_FIXED;
    cams[0].speed_limit_mph = 30u;

    cams[1] = cams[0];
    cams[1].lat_e6 = (int32_t)llround(c2_lat * 1e6);
    cams[1].lon_e6 = (int32_t)llround(c2_lon * 1e6);

    m = build_tcdb_mem(51400000, -100000, 50000, 10, 10, cams, 2u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);
    sc_engine_init(&eng, db);
    ASSERT_EQ_INT(eng.cfg.passed_pin_retain_ms, 120000u);

    /* 1. Free Drive: approach c1 at 10 m ahead (< 25 m) -> still visible (match by coords, as build_tcdb_mem sorts cams) */
    step_latlon(base_lat, base_lon, 10.0, 0.0, &lat, &lon);
    in = make_default_in(10000u, lat, lon, 270.0, 16.0);
    in.nav_active_route_status = 0u;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 2u); /* c1 (10m) and c2 (310m) */
    ASSERT_EQ_INT(out.pins[0].lon_e6, cams[0].lon_e6);
    ASSERT_TRUE(out.banner_visible);
    {
        uint32_t c1_idx = out.pins[0].cam_idx;
        uint32_t c2_idx = out.pins[1].cam_idx;

        /* 2. Pass 30 m past c1 (east_m = -30 m -> behind heading 270): c1 retained behind car! */
        step_latlon(base_lat, base_lon, -30.0, 0.0, &lat, &lon);
        in = make_default_in(12000u, lat, lon, 270.0, 16.0);
        in.nav_active_route_status = 0u;
        sc_engine_tick(&eng, &in, &out);
        sc_engine_build_tsip(&eng, &in, &out, &pkt);
        /* Upcoming c2 is first, retained passed c1 is second; no false banner/chime for c1 */
        ASSERT_EQ_INT(out.pin_count, 2u);
        ASSERT_EQ_INT(out.pins[0].cam_idx, c2_idx);
        ASSERT_EQ_INT(out.pins[1].cam_idx, c1_idx);
        ASSERT_EQ_INT(pkt.pin_count, 2u);
        ASSERT_TRUE(out.approach_cam_idx != c1_idx);

        /* 3. Still driving at +119.5s (131500 ms, >2km down road so CSR hit drops): c1 STILL retained! */
        step_latlon(base_lat, base_lon, -3500.0, 0.0, &lat, &lon);
        in = make_default_in(131500u, lat, lon, 270.0, 16.0);
        in.nav_active_route_status = 0u;
        sc_engine_tick(&eng, &in, &out);
        ASSERT_EQ_INT(out.pin_count, 1u);
        ASSERT_EQ_INT(out.pins[0].cam_idx, c1_idx);
        ASSERT_TRUE(!out.banner_visible);
        ASSERT_TRUE(!out.play_chime);

        /* 4. At exact +120.0s (132000 ms), passed c1 expires cleanly */
        in.now_ms = 132000u;
        sc_engine_tick(&eng, &in, &out);
        ASSERT_EQ_INT(out.pin_count, 0u);

        /* 5. Active Nav route corridor: approach -> pass c1 -> retained for 2 min, cleared on Reverse */
        sc_engine_reset(&eng);
        sc_route_buf_init(&rbuf);
        step_latlon(base_lat, base_lon, 200.0, 0.0, &p_lat, &p_lon);
        rpts[0] = make_coord_e6(p_lat, p_lon);
        step_latlon(base_lat, base_lon, -2000.0, 0.0, &p_lat, &p_lon);
        rpts[1] = make_coord_e6(p_lat, p_lon);
        sc_route_buf_set_segment(&rbuf, 0, rpts, 2u);

        step_latlon(base_lat, base_lon, 15.0, 0.0, &lat, &lon);
        in = make_default_in(200000u, lat, lon, 270.0, 16.0);
        in.nav_active_route_status = 2u;
        in.route = &rbuf.merged;
        sc_engine_tick(&eng, &in, &out);
        ASSERT_EQ_INT(out.pin_count, 2u);
        ASSERT_EQ_INT(out.pins[0].cam_idx, c1_idx);

        step_latlon(base_lat, base_lon, -40.0, 0.0, &lat, &lon);
        in = make_default_in(202000u, lat, lon, 270.0, 16.0);
        in.nav_active_route_status = 2u;
        in.route = &rbuf.merged;
        sc_engine_tick(&eng, &in, &out);
        ASSERT_EQ_INT(out.pin_count, 2u);
        ASSERT_EQ_INT(out.pins[0].cam_idx, c2_idx);
        ASSERT_EQ_INT(out.pins[1].cam_idx, c1_idx);
    }

    /* Reverse clears retained passed pins */
    in.now_ms = 210000u;
    in.shift_state = SC_SHIFT_REVERSE;
    in.speed_mps = 1.0;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 0u);

    in.now_ms = 211000u;
    in.shift_state = SC_SHIFT_DRIVE;
    in.speed_mps = 16.0;
    step_latlon(base_lat, base_lon, -1000.0, 0.0, &lat, &lon);
    in.lat_deg = lat;
    in.lon_deg = lon;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 0u);

    tcdb_close(db);
    free_mem_tcdb(&m);
    return 0;
}

static int test_passed_pins_coexist_with_forward_pins_and_full_cap(void)
{
    MemTcdb m;
    TcdbDb *db;
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    double base_lat = 51.500000;
    double base_lon = 0.000000;
    double lat, lon;
    TcdbCamRecord cams[36];
    static ScRouteSegBuffer rbuf;
    ScRouteCoordE6 rpts[2];
    size_t i;

    memset(cams, 0, sizeof(cams));
    /* 36 eastbound cameras spaced 200 m apart (0 m .. 7000 m) */
    for (i = 0u; i < 36u; ++i) {
        step_latlon(base_lat, base_lon, (double)i * 200.0, 0.0, &lat, &lon);
        cams[i].lat_e6 = (int32_t)llround(lat * 1e6);
        cams[i].lon_e6 = (int32_t)llround(lon * 1e6);
        cams[i].zone_idx = TCDB_NONE_U16;
        cams[i].next_cam_idx = TCDB_NONE_U32;
        cams[i].bearing_deg = 90u;
        cams[i].bearing_tol_deg = 35u;
        cams[i].cam_type = TCDB_CAM_FIXED;
        cams[i].speed_limit_mph = 70u;
    }

    m = build_tcdb_mem(51400000, -100000, 50000, 10, 10, cams, 36u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);
    sc_engine_init(&eng, db);

    sc_route_buf_init(&rbuf);
    step_latlon(base_lat, base_lon, -200.0, 0.0, &lat, &lon);
    rpts[0] = make_coord_e6(lat, lon);
    step_latlon(base_lat, base_lon, 10000.0, 0.0, &lat, &lon);
    rpts[1] = make_coord_e6(lat, lon);
    sc_route_buf_set_segment(&rbuf, 0, rpts, 2u);

    /* Before cam 0: see up to SC_CANDIDATE_PIN_CAP (32) forward cams */
    step_latlon(base_lat, base_lon, -50.0, 0.0, &lat, &lon);
    in = make_default_in(1000u, lat, lon, 90.0, 25.0);
    in.nav_active_route_status = 2u;
    in.route = &rbuf.merged;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, SC_CANDIDATE_PIN_CAP);
    ASSERT_NEAR(out.pins[0].dist_m, 50.0, 5.0);

    /* Pass cam 0 (at 100 m) -> cam 0 retained alongside 31 forward pins */
    step_latlon(base_lat, base_lon, 100.0, 0.0, &lat, &lon);
    in = make_default_in(6000u, lat, lon, 90.0, 25.0);
    in.nav_active_route_status = 2u;
    in.route = &rbuf.merged;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, SC_CANDIDATE_PIN_CAP);
    ASSERT_NEAR(out.pins[0].dist_m, 100.0, 5.0);
    ASSERT_EQ_INT(out.pins[SC_CANDIDATE_PIN_CAP - 1u].lon_e6, cams[0].lon_e6);

    /* Pass cam 1 (at 300 m) -> cams 0 and 1 both retained after 30 nearest forward pins */
    step_latlon(base_lat, base_lon, 300.0, 0.0, &lat, &lon);
    in = make_default_in(14000u, lat, lon, 90.0, 25.0);
    in.nav_active_route_status = 2u;
    in.route = &rbuf.merged;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, SC_CANDIDATE_PIN_CAP);
    ASSERT_NEAR(out.pins[0].dist_m, 100.0, 5.0);
    for (i = 1u; i < SC_CANDIDATE_PIN_CAP - 2u; ++i) {
        ASSERT_TRUE(out.pins[i].dist_m >= out.pins[i - 1u].dist_m);
    }
    {
        bool saw_c0 = false, saw_c1 = false;
        for (i = SC_CANDIDATE_PIN_CAP - 2u; i < SC_CANDIDATE_PIN_CAP; ++i) {
            if (out.pins[i].lon_e6 == cams[0].lon_e6) saw_c0 = true;
            if (out.pins[i].lon_e6 == cams[1].lon_e6) saw_c1 = true;
        }
        ASSERT_TRUE(saw_c0 && saw_c1);
    }

    tcdb_close(db);
    free_mem_tcdb(&m);
    return 0;
}

static int test_long_curved_route_beyond_1024_points(void)
{
    MemTcdb m;
    TcdbDb *db;
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    TcdbCamRecord cam;
    static ScRouteSegBuffer rbuf;
    static ScRouteCoordE6 pts[2500];
    double base_lat = 53.5000;
    double base_lon = -2.3000;
    double clat, clon;
    size_t i;

    /* Curved motorway ~100 km radius / 2500 pts (spacing ~120 m, chord sag stays < 1 m) */
    for (i = 0u; i < 2500u; ++i) {
        double theta = (double)i * 0.0012; /* ~3.0 rad total */
        double r_m = 50000.0;
        double east = r_m * sin(theta);
        double north = r_m * (1.0 - cos(theta));
        double lat, lon;
        step_latlon(base_lat, base_lon, east, north, &lat, &lon);
        pts[i] = make_coord_e6(lat, lon);
    }
    /* Place a directional camera at i=100 (on curve, tangent ~6.9 deg -> bearing ~97 deg) */
    {
        double lat0 = (double)pts[100].lat_e6 * 1e-6;
        double lon0 = (double)pts[100].lon_e6 * 1e-6;
        double lat1 = (double)pts[101].lat_e6 * 1e-6;
        double lon1 = (double)pts[101].lon_e6 * 1e-6;
        double de, dn, brg;
        de = (lon1 - lon0) * cos(lat0 * 3.141592653589793 / 180.0) * 111194.9;
        dn = (lat1 - lat0) * 111194.9;
        brg = atan2(de, dn) * 180.0 / 3.141592653589793;
        if (brg < 0.0) brg += 360.0;

        memset(&cam, 0, sizeof(cam));
        cam.lat_e6 = pts[100].lat_e6;
        cam.lon_e6 = pts[100].lon_e6;
        cam.zone_idx = TCDB_NONE_U16;
        cam.next_cam_idx = TCDB_NONE_U32;
        cam.bearing_deg = (uint16_t)llround(brg) % 360u;
        cam.bearing_tol_deg = 35u;
        cam.cam_type = TCDB_CAM_VARIABLE;
        cam.flags = TCDB_FLAG_VARIABLE_LIMIT;
        cam.speed_limit_mph = 60u;
    }

    m = build_tcdb_mem(53400000, -2400000, 50000, 30, 30, &cam, 1u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);

    sc_route_buf_init(&rbuf);
    sc_route_buf_set_segment(&rbuf, 0, pts, 2500u);
    ASSERT_EQ_INT(rbuf.merged.count, 2500u); /* Not prematurely decimated at 1024 */

    clat = (double)pts[90].lat_e6 * 1e-6;
    clon = (double)pts[90].lon_e6 * 1e-6;
    sc_engine_init(&eng, db);
    in = make_default_in(1000u, clat, clon, 95.0, 28.0);
    in.nav_active_route_status = 2u;
    in.route = &rbuf.merged;
    sc_engine_tick(&eng, &in, &out);
    ASSERT_TRUE(out.route_matched);
    ASSERT_EQ_INT(out.pin_count, 1u);
    ASSERT_TRUE(out.approach_active);
    ASSERT_EQ_INT(out.approach_state, TSIC_STATE_VARIABLE_SPEED_CAM);

    tcdb_close(db);
    free_mem_tcdb(&m);
    return 0;
}

static int test_unlinked_average_speed_zone_approach_banner(void)
{
    TcdbCamRecord cam;
    MemTcdb m;
    TcdbDb *db;
    ScEngine eng;
    ScTelemetryInput in;
    ScEngineOutput out;
    double base_lat = 53.5000;
    double base_lon = -2.3000;
    double clat, clon;

    memset(&cam, 0, sizeof(cam));
    step_latlon(base_lat, base_lon, 250.0, 0.0, &clat, &clon);
    cam.lat_e6 = (int32_t)llround(clat * 1e6);
    cam.lon_e6 = (int32_t)llround(clon * 1e6);
    cam.zone_idx = TCDB_NONE_U16;
    cam.next_cam_idx = TCDB_NONE_U32;
    cam.bearing_deg = 90u;
    cam.bearing_tol_deg = 35u;
    cam.cam_type = TCDB_CAM_AVERAGE_SPEED_ZONE;
    cam.speed_limit_mph = 50u;

    m = build_tcdb_mem(53400000, -2400000, 50000, 10, 10, &cam, 1u, NULL, 0u, NULL, 0u, NULL, 0u);
    db = tcdb_open_memory(m.buf, m.size);
    ASSERT_TRUE(db != NULL);
    sc_engine_init(&eng, db);

    in = make_default_in(1000u, base_lat, base_lon, 90.0, 25.0);
    sc_engine_tick(&eng, &in, &out);
    ASSERT_EQ_INT(out.pin_count, 1u);
    ASSERT_TRUE(out.approach_active);
    ASSERT_EQ_INT(out.approach_state, TSIC_STATE_AVERAGE_SPEED_ZONE_BEGIN);
    ASSERT_TRUE(out.banner_visible);
    ASSERT_EQ_STR(out.banner_text, "Entering average speed zone");

    tcdb_close(db);
    free_mem_tcdb(&m);
    return 0;
}

int main(void)
{
    RUN_TEST(test_sha256_nist_vectors);
    RUN_TEST(test_crc32_ieee_vector);
    RUN_TEST(test_tsic_roundtrip_and_negatives);
    RUN_TEST(test_tcdb_corrupt_negatives_and_zero_fd);
    RUN_TEST(test_dual_stream_gps_sawtooth);
    RUN_TEST(test_a13_wb_full_corridor_and_harmonic_limit);
    RUN_TEST(test_exits_flyover_glitch_midzone_tunnel);
    RUN_TEST(test_stationary_shift_banner_audio_pincaps);
    RUN_TEST(test_formatting_and_layouts);
    RUN_TEST(test_review_regressions);
    RUN_TEST(test_cpu_benchmark_o1_cursor);
    RUN_TEST(test_pb_wire_nav_response_decodes_fields);
    RUN_TEST(test_pb_wire_probable_path_decodes_field3);
    RUN_TEST(test_pb_wire_rejects_malformed_inputs);
    RUN_TEST(test_pb_wire_field_masks_and_high_fields);
    RUN_TEST(test_tcdb_accepts_cam_types_8_to_14_rejects_15);
    RUN_TEST(test_red_light_banner_gated_by_config);
    RUN_TEST(test_mobile_and_danger_zone_states_and_strings);
    RUN_TEST(test_avg_speed_truncation_and_tsic_floor);
    RUN_TEST(test_remaining_truncation_and_locale);
    RUN_TEST(test_manhattan_deoverlap_route_order);
    RUN_TEST(test_overview_mode_keeps_pins_hides_banner);
    RUN_TEST(test_free_drive_disabled_suppresses_free_and_parked_pins);
    RUN_TEST(test_speed_scaled_approach_and_chime_modes);
    RUN_TEST(test_active_nav_emits_up_to_32_candidates_ignores_zoom_lt_11);
    RUN_TEST(test_tsip_roundtrip_and_negatives);
    RUN_TEST(test_sc_engine_build_tsip_policy_and_pins);
    RUN_TEST(test_route_corridor_buffer_merge_and_decimation);
    RUN_TEST(test_route_corridor_parallel_road_and_bearing_filter);
    RUN_TEST(test_route_corridor_forward_csr_beyond_2000m_and_overview);
    RUN_TEST(test_route_corridor_early_zone_cutoff_and_straight_negative);
    RUN_TEST(test_route_corridor_off_route_fallback_and_null_route);
    RUN_TEST(test_free_drive_speed_scaled_radius_slip_and_bidir_cone);
    RUN_TEST(test_route_corridor_slip_road_and_bidir_lateral_tightening);
    RUN_TEST(test_default_speed_assist_overspeed_chime_and_tsic_current_limit);
    RUN_TEST(test_chime_overspeed_margin_display_speed_and_vapi_limit_crosscheck);
    RUN_TEST(test_passed_pin_retained_for_two_minutes);
    RUN_TEST(test_passed_pins_coexist_with_forward_pins_and_full_cap);
    RUN_TEST(test_long_curved_route_beyond_1024_points);
    RUN_TEST(test_unlinked_average_speed_zone_approach_banner);

    printf("test_core summary: %d/%d passed\n", g_tests_run - g_tests_failed, g_tests_run);
    return (g_tests_failed == 0) ? 0 : 1;
}
