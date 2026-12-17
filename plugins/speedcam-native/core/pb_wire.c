#include "pb_wire.h"

#include <string.h>

static int read_varint(const uint8_t **pp, const uint8_t *end, uint64_t *out)
{
    const uint8_t *p = *pp;
    uint64_t val = 0u;
    unsigned i;

    for (i = 0u; i < 10u; i++) {
        uint8_t b;
        if (p >= end) {
            return -1;
        }
        b = *p++;
        if (i == 9u && b > 0x01u) {
            return -1;
        }
        val |= ((uint64_t)(b & 0x7Fu)) << (i * 7u);
        if ((b & 0x80u) == 0u) {
            *pp = p;
            *out = val;
            return 0;
        }
    }
    return -1;
}

static int read_tag(const uint8_t **pp, const uint8_t *end,
                    uint32_t *field_num, uint32_t *wire_type)
{
    uint64_t tag = 0u;
    uint64_t fn;

    if (read_varint(pp, end, &tag) != 0) {
        return -1;
    }
    fn = tag >> 3u;
    if (fn == 0u || fn > 0x1FFFFFFFu) {
        return -1;
    }
    *field_num = (uint32_t)fn;
    *wire_type = (uint32_t)(tag & 0x7u);
    return 0;
}

static int read_len_slice(const uint8_t **pp, const uint8_t *end,
                          const uint8_t **sub, const uint8_t **sub_end)
{
    uint64_t slen = 0u;
    const uint8_t *p;

    if (read_varint(pp, end, &slen) != 0) {
        return -1;
    }
    p = *pp;
    if (slen > (uint64_t)(end - p)) {
        return -1;
    }
    *sub = p;
    *sub_end = p + (size_t)slen;
    *pp = *sub_end;
    return 0;
}

static int read_fixed64_double(const uint8_t **pp, const uint8_t *end, double *out)
{
    const uint8_t *p = *pp;
    uint64_t u;

    if ((size_t)(end - p) < 8u) {
        return -1;
    }
    u = (uint64_t)p[0] |
        ((uint64_t)p[1] << 8u) |
        ((uint64_t)p[2] << 16u) |
        ((uint64_t)p[3] << 24u) |
        ((uint64_t)p[4] << 32u) |
        ((uint64_t)p[5] << 40u) |
        ((uint64_t)p[6] << 48u) |
        ((uint64_t)p[7] << 56u);
    memcpy(out, &u, sizeof(*out));
    *pp = p + 8u;
    return 0;
}

static int skip_field(const uint8_t **pp, const uint8_t *end,
                      uint32_t field_num, uint32_t wire_type, unsigned depth)
{
    uint64_t dummy_varint;
    const uint8_t *sub;
    const uint8_t *sub_end;

    switch (wire_type) {
    case 0u:
        return read_varint(pp, end, &dummy_varint);
    case 1u:
        if ((size_t)(end - *pp) < 8u) {
            return -1;
        }
        *pp += 8u;
        return 0;
    case 2u:
        return read_len_slice(pp, end, &sub, &sub_end);
    case 3u:
        if (depth >= SC_PB_MAX_DEPTH) {
            return -1;
        }
        while (*pp < end) {
            uint32_t inner_fn = 0u;
            uint32_t inner_wt = 0u;
            if (read_tag(pp, end, &inner_fn, &inner_wt) != 0) {
                return -1;
            }
            if (inner_wt == 4u) {
                if (inner_fn != field_num) {
                    return -1;
                }
                return 0;
            }
            if (skip_field(pp, end, inner_fn, inner_wt, depth + 1u) != 0) {
                return -1;
            }
        }
        return -1;
    case 4u:
        return -1;
    case 5u:
        if ((size_t)(end - *pp) < 4u) {
            return -1;
        }
        *pp += 4u;
        return 0;
    default:
        return -1;
    }
}

static int parse_location_coordinate(const uint8_t *p, const uint8_t *end,
                                     ScPbRoadObject *obj, unsigned depth)
{
    if (depth > SC_PB_MAX_DEPTH) {
        return -1;
    }
    while (p < end) {
        uint32_t fn = 0u;
        uint32_t wt = 0u;
        if (read_tag(&p, end, &fn, &wt) != 0) {
            return -1;
        }
        if (fn == 1u && wt == 1u) {
            if (read_fixed64_double(&p, end, &obj->lat_deg) != 0) {
                return -1;
            }
        } else if (fn == 2u && wt == 1u) {
            if (read_fixed64_double(&p, end, &obj->lon_deg) != 0) {
                return -1;
            }
        } else {
            if (skip_field(&p, end, fn, wt, depth) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

static int parse_road_object_metadata(const uint8_t *p, const uint8_t *end,
                                      ScPbRoadObject *obj, unsigned depth)
{
    if (depth > SC_PB_MAX_DEPTH) {
        return -1;
    }
    while (p < end) {
        uint32_t fn = 0u;
        uint32_t wt = 0u;
        if (read_tag(&p, end, &fn, &wt) != 0) {
            return -1;
        }
        if (fn == 1u && wt == 0u) {
            uint64_t v = 0u;
            if (read_varint(&p, end, &v) != 0) {
                return -1;
            }
            obj->speed_limit = (int32_t)(uint32_t)v;
            obj->has_speed_limit = true;
        } else if (fn == 2u && wt == 2u) {
            const uint8_t *sub = NULL;
            const uint8_t *sub_end = NULL;
            if (read_len_slice(&p, end, &sub, &sub_end) != 0) {
                return -1;
            }
            if (sub_end > sub) {
                obj->has_camera_id = true;
            }
        } else {
            if (skip_field(&p, end, fn, wt, depth) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

static int parse_road_object_alert(const uint8_t *p, const uint8_t *end,
                                   ScPbRoadObject *obj, unsigned depth)
{
    if (depth > SC_PB_MAX_DEPTH) {
        return -1;
    }
    while (p < end) {
        uint32_t fn = 0u;
        uint32_t wt = 0u;
        if (read_tag(&p, end, &fn, &wt) != 0) {
            return -1;
        }
        if (fn == 1u && wt == 0u) {
            uint64_t v = 0u;
            if (read_varint(&p, end, &v) != 0) {
                return -1;
            }
            obj->alert_seg_index = (int32_t)(uint32_t)v;
        } else if (fn == 2u && wt == 1u) {
            if (read_fixed64_double(&p, end, &obj->alert_offset_m) != 0) {
                return -1;
            }
        } else {
            if (skip_field(&p, end, fn, wt, depth) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

static int parse_road_object(const uint8_t *p, const uint8_t *end,
                             ScPbRoadObject *obj, bool from_shadow, unsigned depth)
{
    if (depth > SC_PB_MAX_DEPTH) {
        return -1;
    }
    memset(obj, 0, sizeof(*obj));
    obj->from_shadow = from_shadow;

    while (p < end) {
        uint32_t fn = 0u;
        uint32_t wt = 0u;
        if (read_tag(&p, end, &fn, &wt) != 0) {
            return -1;
        }
        if (fn == 1u && wt == 0u) {
            uint64_t v = 0u;
            if (read_varint(&p, end, &v) != 0) {
                return -1;
            }
            obj->object_type = (int32_t)(uint32_t)v;
        } else if (fn == 2u && wt == 2u) {
            const uint8_t *sub = NULL;
            const uint8_t *sub_end = NULL;
            if (read_len_slice(&p, end, &sub, &sub_end) != 0) {
                return -1;
            }
            if (parse_location_coordinate(sub, sub_end, obj, depth + 1u) != 0) {
                return -1;
            }
            obj->has_coord = true;
        } else if (fn == 3u && wt == 0u) {
            uint64_t v = 0u;
            if (read_varint(&p, end, &v) != 0) {
                return -1;
            }
            obj->segment_index = (int32_t)(uint32_t)v;
        } else if (fn == 5u && wt == 2u) {
            const uint8_t *sub = NULL;
            const uint8_t *sub_end = NULL;
            if (read_len_slice(&p, end, &sub, &sub_end) != 0) {
                return -1;
            }
            if (parse_road_object_metadata(sub, sub_end, obj, depth + 1u) != 0) {
                return -1;
            }
        } else if (fn == 6u && wt == 0u) {
            uint64_t v = 0u;
            if (read_varint(&p, end, &v) != 0) {
                return -1;
            }
            obj->object_category = (int32_t)(uint32_t)v;
        } else if (fn == 7u && wt == 1u) {
            if (read_fixed64_double(&p, end, &obj->offset_m) != 0) {
                return -1;
            }
        } else if (fn == 8u && wt == 2u) {
            const uint8_t *sub = NULL;
            const uint8_t *sub_end = NULL;
            if (read_len_slice(&p, end, &sub, &sub_end) != 0) {
                return -1;
            }
            if (parse_road_object_alert(sub, sub_end, obj, depth + 1u) != 0) {
                return -1;
            }
        } else {
            if (skip_field(&p, end, fn, wt, depth) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

static int parse_road_object_data(const uint8_t *p, const uint8_t *end,
                                  ScPbScanResult *out, bool from_shadow,
                                  bool collect_objects, uint32_t *count_out,
                                  unsigned depth)
{
    if (depth > SC_PB_MAX_DEPTH) {
        return -1;
    }
    while (p < end) {
        uint32_t fn = 0u;
        uint32_t wt = 0u;
        if (read_tag(&p, end, &fn, &wt) != 0) {
            return -1;
        }
        if (fn == 1u && wt == 2u) {
            const uint8_t *sub = NULL;
            const uint8_t *sub_end = NULL;
            ScPbRoadObject tmp;
            if (read_len_slice(&p, end, &sub, &sub_end) != 0) {
                return -1;
            }
            if (parse_road_object(sub, sub_end, &tmp, from_shadow, depth + 1u) != 0) {
                return -1;
            }
            (*count_out)++;
            if (collect_objects && out->object_count < SC_PB_MAX_ROAD_OBJECTS) {
                out->objects[out->object_count++] = tmp;
            }
        } else {
            if (skip_field(&p, end, fn, wt, depth) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

static int parse_valhalla_trip_directions(const uint8_t *p, const uint8_t *end,
                                          ScPbScanResult *out, unsigned depth)
{
    if (depth > SC_PB_MAX_DEPTH) {
        return -1;
    }
    while (p < end) {
        uint32_t fn = 0u;
        uint32_t wt = 0u;
        if (read_tag(&p, end, &fn, &wt) != 0) {
            return -1;
        }
        if (fn == 21u && wt == 2u) {
            const uint8_t *sub = NULL;
            const uint8_t *sub_end = NULL;
            if (read_len_slice(&p, end, &sub, &sub_end) != 0) {
                return -1;
            }
            out->primary_avg_speed_cam_count++;
        } else {
            if (skip_field(&p, end, fn, wt, depth) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

static int parse_valhalla_trip(const uint8_t *p, const uint8_t *end,
                               ScPbScanResult *out, unsigned depth)
{
    if (depth > SC_PB_MAX_DEPTH) {
        return -1;
    }
    while (p < end) {
        uint32_t fn = 0u;
        uint32_t wt = 0u;
        if (read_tag(&p, end, &fn, &wt) != 0) {
            return -1;
        }
        if (fn == 3u && wt == 2u) {
            const uint8_t *sub = NULL;
            const uint8_t *sub_end = NULL;
            if (read_len_slice(&p, end, &sub, &sub_end) != 0) {
                return -1;
            }
            if (parse_valhalla_trip_directions(sub, sub_end, out, depth + 1u) != 0) {
                return -1;
            }
        } else {
            if (skip_field(&p, end, fn, wt, depth) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

static int parse_valhalla_route(const uint8_t *p, const uint8_t *end,
                                ScPbScanResult *out, unsigned depth)
{
    if (depth > SC_PB_MAX_DEPTH) {
        return -1;
    }
    while (p < end) {
        uint32_t fn = 0u;
        uint32_t wt = 0u;
        if (read_tag(&p, end, &fn, &wt) != 0) {
            return -1;
        }
        if (fn == 1u && wt == 2u) {
            const uint8_t *sub = NULL;
            const uint8_t *sub_end = NULL;
            if (read_len_slice(&p, end, &sub, &sub_end) != 0) {
                return -1;
            }
            if (parse_valhalla_trip(sub, sub_end, out, depth + 1u) != 0) {
                return -1;
            }
        } else {
            if (skip_field(&p, end, fn, wt, depth) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

static void record_primary_route_field(ScPbScanResult *out, uint32_t fn, uint32_t wt)
{
    uint32_t i;

    if (out == NULL) {
        return;
    }
    if (fn < 64u) {
        out->primary_route_fields_mask |= (1ULL << fn);
    }
    if (fn > 27u) {
        for (i = 0u; i < out->primary_route_high_count && i < SC_PB_MAX_HIGH_FIELDS; ++i) {
            if (out->primary_route_high_fields[i] == fn &&
                out->primary_route_high_wtypes[i] == (uint8_t)(wt & 0x7u)) {
                return;
            }
        }
        if (out->primary_route_high_count < SC_PB_MAX_HIGH_FIELDS) {
            uint32_t idx = out->primary_route_high_count++;
            out->primary_route_high_fields[idx] = fn;
            out->primary_route_high_wtypes[idx] = (uint8_t)(wt & 0x7u);
        }
    }
}

static int parse_route(const uint8_t *p, const uint8_t *end, ScPbScanResult *out,
                       bool is_primary, uint32_t alt_idx, unsigned depth)
{
    if (depth > SC_PB_MAX_DEPTH) {
        return -1;
    }
    while (p < end) {
        uint32_t fn = 0u;
        uint32_t wt = 0u;
        if (read_tag(&p, end, &fn, &wt) != 0) {
            return -1;
        }
        if (is_primary) {
            record_primary_route_field(out, fn, wt);
        }
        if (is_primary && fn == 6u && wt == 2u) {
            const uint8_t *sub = NULL;
            const uint8_t *sub_end = NULL;
            if (read_len_slice(&p, end, &sub, &sub_end) != 0) {
                return -1;
            }
            if (parse_valhalla_route(sub, sub_end, out, depth + 1u) != 0) {
                return -1;
            }
        } else if (fn == 18u && wt == 2u) {
            const uint8_t *sub = NULL;
            const uint8_t *sub_end = NULL;
            uint32_t cnt = 0u;
            if (read_len_slice(&p, end, &sub, &sub_end) != 0) {
                return -1;
            }
            if (parse_road_object_data(sub, sub_end, out, false, is_primary,
                                       &cnt, depth + 1u) != 0) {
                return -1;
            }
            if (is_primary) {
                out->primary_field18_total += cnt;
            } else if (alt_idx < SC_PB_MAX_ALT_ROUTES) {
                out->alt_field18_counts[alt_idx] += cnt;
            }
        } else if (fn == 22u && wt == 2u) {
            const uint8_t *sub = NULL;
            const uint8_t *sub_end = NULL;
            uint32_t cnt = 0u;
            if (read_len_slice(&p, end, &sub, &sub_end) != 0) {
                return -1;
            }
            if (parse_road_object_data(sub, sub_end, out, true, is_primary,
                                       &cnt, depth + 1u) != 0) {
                return -1;
            }
            if (is_primary) {
                out->primary_field22_total += cnt;
            } else if (alt_idx < SC_PB_MAX_ALT_ROUTES) {
                out->alt_field22_counts[alt_idx] += cnt;
            }
        } else {
            if (skip_field(&p, end, fn, wt, depth) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

int sc_pb_scan_nav_response(const uint8_t *buf, size_t len, ScPbScanResult *out)
{
    const uint8_t *p;
    const uint8_t *end;

    if (buf == NULL || len == 0u || out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    p = buf;
    end = buf + len;

    while (p < end) {
        uint32_t fn = 0u;
        uint32_t wt = 0u;
        if (read_tag(&p, end, &fn, &wt) != 0) {
            return -1;
        }
        if (fn < 64u) {
            out->resp_fields_mask |= (1ULL << fn);
        }
        if (fn == 1u) {
            out->has_status = true;
            if (skip_field(&p, end, fn, wt, 0u) != 0) {
                return -1;
            }
        } else if (fn == 2u && wt == 2u) {
            const uint8_t *sub = NULL;
            const uint8_t *sub_end = NULL;
            if (read_len_slice(&p, end, &sub, &sub_end) != 0) {
                return -1;
            }
            out->has_primary_route = true;
            if (parse_route(sub, sub_end, out, true, 0u, 1u) != 0) {
                return -1;
            }
        } else if (fn == 4u && wt == 2u) {
            const uint8_t *sub = NULL;
            const uint8_t *sub_end = NULL;
            uint32_t alt_idx = out->alt_route_count;
            if (read_len_slice(&p, end, &sub, &sub_end) != 0) {
                return -1;
            }
            if (out->alt_route_count < SC_PB_MAX_ALT_ROUTES) {
                out->alt_route_count++;
            }
            if (parse_route(sub, sub_end, out, false, alt_idx, 1u) != 0) {
                return -1;
            }
        } else {
            if (skip_field(&p, end, fn, wt, 0u) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

int sc_pb_scan_probable_path_response(const uint8_t *buf, size_t len, ScPbScanResult *out)
{
    const uint8_t *p;
    const uint8_t *end;

    if (buf == NULL || len == 0u || out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    p = buf;
    end = buf + len;

    while (p < end) {
        uint32_t fn = 0u;
        uint32_t wt = 0u;
        if (read_tag(&p, end, &fn, &wt) != 0) {
            return -1;
        }
        if (fn == 3u && wt == 2u) {
            const uint8_t *sub = NULL;
            const uint8_t *sub_end = NULL;
            uint32_t cnt = 0u;
            if (read_len_slice(&p, end, &sub, &sub_end) != 0) {
                return -1;
            }
            if (parse_road_object_data(sub, sub_end, out, true, true, &cnt, 1u) != 0) {
                return -1;
            }
        } else {
            if (skip_field(&p, end, fn, wt, 0u) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

int sc_pb_scan_route_request(
    const uint8_t *buf,
    size_t len,
    uint64_t *out_fields_mask,
    bool *out_has_f46,
    uint64_t *out_f46_val)
{
    const uint8_t *p;
    const uint8_t *end;

    if (out_fields_mask != NULL) {
        *out_fields_mask = 0u;
    }
    if (out_has_f46 != NULL) {
        *out_has_f46 = false;
    }
    if (out_f46_val != NULL) {
        *out_f46_val = 0u;
    }
    if (buf == NULL || len == 0u) {
        return -1;
    }

    p = buf;
    end = buf + len;
    while (p < end) {
        uint32_t fn = 0u;
        uint32_t wt = 0u;
        if (read_tag(&p, end, &fn, &wt) != 0) {
            return -1;
        }
        if (out_fields_mask != NULL && fn < 64u) {
            *out_fields_mask |= (1ULL << fn);
        }
        if (fn == 46u && wt == 0u) {
            uint64_t v = 0u;
            if (read_varint(&p, end, &v) != 0) {
                return -1;
            }
            if (out_has_f46 != NULL) {
                *out_has_f46 = true;
            }
            if (out_f46_val != NULL) {
                *out_f46_val = v;
            }
        } else {
            if (skip_field(&p, end, fn, wt, 0u) != 0) {
                return -1;
            }
        }
    }
    return 0;
}
