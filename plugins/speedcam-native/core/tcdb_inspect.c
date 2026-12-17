#include "tcdb_reader.h"

#include <stdio.h>
#include <stdlib.h>

static const char *cam_type_name(uint8_t t)
{
    switch (t) {
    case TCDB_CAM_UNKNOWN: return "UNKNOWN";
    case TCDB_CAM_FIXED: return "FIXED";
    case TCDB_CAM_RED_LIGHT: return "RED_LIGHT";
    case TCDB_CAM_RED_LIGHT_SPEED: return "RED_LIGHT_SPEED";
    case TCDB_CAM_AVERAGE_SPEED_ENTRY: return "AVERAGE_SPEED_ENTRY";
    case TCDB_CAM_AVERAGE_SPEED_CHECKPOINT: return "AVERAGE_SPEED_CHECKPOINT";
    case TCDB_CAM_AVERAGE_SPEED_EXIT: return "AVERAGE_SPEED_EXIT";
    case TCDB_CAM_VARIABLE: return "VARIABLE";
    case TCDB_CAM_MOBILE_SPEED: return "MOBILE_SPEED";
    case TCDB_CAM_MOBILE_ZONE_BEGIN: return "MOBILE_ZONE_BEGIN";
    case TCDB_CAM_MOBILE_ZONE_END: return "MOBILE_ZONE_END";
    case TCDB_CAM_DANGER_ZONE: return "DANGER_ZONE";
    case TCDB_CAM_DANGER_ZONE_BEGIN: return "DANGER_ZONE_BEGIN";
    case TCDB_CAM_DANGER_ZONE_END: return "DANGER_ZONE_END";
    case TCDB_CAM_AVERAGE_SPEED_ZONE: return "AVERAGE_SPEED_ZONE";
    default: return "INVALID";
    }
}

static const char *auth_name(uint8_t a)
{
    switch (a) {
    case TCDB_AUTH_UNKNOWN: return "UNKNOWN";
    case TCDB_AUTH_TFL: return "TFL";
    case TCDB_AUTH_ESSEX: return "ESSEX";
    case TCDB_AUTH_NATIONAL_HIGHWAYS: return "NATIONAL_HIGHWAYS";
    case TCDB_AUTH_MET_POLICE: return "MET_POLICE";
    case TCDB_AUTH_OTHER_UK: return "OTHER_UK";
    default: return "OTHER";
    }
}

int main(int argc, char **argv)
{
    const char *path;
    TcdbError err = TCDB_OK;
    TcdbDb *db;
    const TcdbHeader *h;
    uint32_t counts[15] = {0};
    uint32_t unverified = 0u;
    uint32_t i;

    if (argc < 2) {
        fprintf(stderr, "Usage: %s <file.tcdb> [lat lon radius_m]\n", argv[0]);
        return 2;
    }

    path = argv[1];
    db = tcdb_open_file_ex(path, &err);
    if (db == NULL) {
        fprintf(stderr, "FAIL: %s: %s (%d)\n", path, tcdb_error_str(err), (int)err);
        return 1;
    }

    h = &db->header;
    printf("TCDB OK: %s (%zu bytes)\n", path, db->file_size);
    printf("  version=%u header_size=%u endian=0x%04x timestamp=%llu\n",
           h->format_version, h->header_size, h->endian_magic,
           (unsigned long long)h->build_timestamp_utc);
    printf("  grid=%ux%u lat_min_e6=%d lon_min_e6=%d cell_size_e6=%d flags=0x%08x\n",
           h->grid_rows, h->grid_cols, h->lat_min_e6, h->lon_min_e6, h->cell_size_e6, h->flags);
    printf("  counts: cams=%u zones=%u zone_paths=%u strpool=%u\n",
           h->cam_count, h->zone_count, h->zone_path_count, h->strpool_size);
    printf("  offsets: grid=%u cams=%u zones=%u zone_paths=%u strpool=%u\n",
           h->off_grid, h->off_cams, h->off_zones, h->off_zone_paths, h->off_strpool);
    printf("  payload_sha256=");
    for (i = 0; i < 32u; ++i) {
        printf("%02x", h->payload_sha256[i]);
    }
    printf("\n");

    for (i = 0; i < h->cam_count; ++i) {
        const TcdbCamRecord *c = &db->cams[i];
        if (c->cam_type < 15u) {
            counts[c->cam_type]++;
        }
        if ((c->flags & TCDB_FLAG_UNVERIFIED) != 0u) {
            unverified++;
        }
    }
    printf("  cam_types:");
    for (i = 0; i < 15u; ++i) {
        if (counts[i] > 0u) {
            printf(" %s=%u", cam_type_name((uint8_t)i), counts[i]);
        }
    }
    printf(" UNVERIFIED=%u\n", unverified);

    for (i = 0; i < h->zone_count; ++i) {
        const TcdbZoneRecord *z = &db->zones[i];
        uint32_t chain_len = 0u;
        uint32_t cur = z->first_cam_idx;
        while (cur != TCDB_NONE_U32 && chain_len <= h->cam_count) {
            chain_len++;
            cur = db->cams[cur].next_cam_idx;
        }
        if (cur != TCDB_NONE_U32) {
            fprintf(stderr, "FAIL: cycle detected in zone_id=%u chain\n", z->zone_id);
            tcdb_close(db);
            return 1;
        }
        printf("  zone[%u] id=%u name=\"%s\" auth=%s limit=%u mph len=%u m gantries=%u chain=%u path_nodes=%u\n",
               i, z->zone_id, tcdb_zone_name(db, z), auth_name(z->authority_id),
               z->zone_limit_mph, z->total_length_m, z->gantry_count, chain_len, z->path_count);
    }

    if (argc >= 5) {
        double qlat = atof(argv[2]);
        double qlon = atof(argv[3]);
        double qrad = atof(argv[4]);
        TcdbCamHit hits[64];
        size_t n = tcdb_query_radius(db, qlat, qlon, qrad, hits, 64u);
        size_t lim = n < 64u ? n : 64u;
        size_t j;
        printf("  query(%.6f, %.6f, %.1fm) -> %zu hits:\n", qlat, qlon, qrad, n);
        for (j = 0; j < lim; ++j) {
            const TcdbCamRecord *c = &db->cams[hits[j].cam_idx];
            printf("    cam[%u] dist=%.1fm lat=%.6f lon=%.6f type=%s limit=%u bearing=%u flags=0x%04x\n",
                   hits[j].cam_idx, hits[j].dist_m,
                   (double)c->lat_e6 * 1e-6, (double)c->lon_e6 * 1e-6,
                   cam_type_name(c->cam_type), c->speed_limit_mph, c->bearing_deg, c->flags);
        }
    }

    tcdb_close(db);
    return 0;
}
