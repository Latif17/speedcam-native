#include "tsic.h"
#include "crc32.h"

#include <string.h>

static void put_u16_le(uint8_t *dst, uint16_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8u) & 0xFFu);
}

static void put_u32_le(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8u) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16u) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

static uint16_t get_u16_le(const uint8_t *src)
{
    return (uint16_t)((uint16_t)src[0] | ((uint16_t)src[1] << 8u));
}

static uint32_t get_u32_le(const uint8_t *src)
{
    return (uint32_t)src[0] |
           ((uint32_t)src[1] << 8u) |
           ((uint32_t)src[2] << 16u) |
           ((uint32_t)src[3] << 24u);
}

int tsic_encode(const TsicPacket *pkt, uint8_t out_buf[TSIC_PACKET_SIZE])
{
    uint32_t crc;
    uint32_t ttl;

    if (pkt == NULL || out_buf == NULL) {
        return -1;
    }

    memset(out_buf, 0, TSIC_PACKET_SIZE);
    out_buf[0] = (uint8_t)TSIC_MAGIC_0;
    out_buf[1] = (uint8_t)TSIC_MAGIC_1;
    out_buf[2] = (uint8_t)TSIC_MAGIC_2;
    out_buf[3] = (uint8_t)TSIC_MAGIC_3;
    put_u16_le(out_buf + 0x04, TSIC_VERSION);
    put_u16_le(out_buf + 0x06, pkt->flags);
    put_u32_le(out_buf + 0x08, pkt->seq);
    ttl = (pkt->ttl_ms == 0u) ? TSIC_DEFAULT_TTL_MS : pkt->ttl_ms;
    put_u32_le(out_buf + 0x0C, ttl);
    put_u16_le(out_buf + 0x10, pkt->avg_speed_x10_mph);
    put_u16_le(out_buf + 0x12, pkt->limit_mph);
    put_u32_le(out_buf + 0x14, pkt->remaining_m);
    out_buf[0x18] = pkt->approach_state;
    out_buf[0x19] = pkt->approach_limit_mph;
    put_u16_le(out_buf + 0x1A, pkt->approach_dist_m);
    /* Bytes 0x1C..0x2B stay zeroed */

    crc = sc_crc32(out_buf, 0x2Cu);
    put_u32_le(out_buf + 0x2C, crc);
    return 0;
}

int tsic_decode(const uint8_t *buf, size_t len, TsicPacket *out_pkt)
{
    uint32_t expected_crc;
    uint32_t actual_crc;
    uint16_t version;

    if (buf == NULL || out_pkt == NULL || len != TSIC_PACKET_SIZE) {
        return -1;
    }

    if (buf[0] != (uint8_t)TSIC_MAGIC_0 ||
        buf[1] != (uint8_t)TSIC_MAGIC_1 ||
        buf[2] != (uint8_t)TSIC_MAGIC_2 ||
        buf[3] != (uint8_t)TSIC_MAGIC_3) {
        return -1;
    }

    version = get_u16_le(buf + 0x04);
    if (version != TSIC_VERSION) {
        return -1;
    }

    expected_crc = get_u32_le(buf + 0x2C);
    actual_crc = sc_crc32(buf, 0x2Cu);
    if (expected_crc != actual_crc) {
        return -1;
    }

    memset(out_pkt, 0, sizeof(*out_pkt));
    memcpy(out_pkt->magic, buf, 4u);
    out_pkt->version = version;
    out_pkt->flags = get_u16_le(buf + 0x06);
    out_pkt->seq = get_u32_le(buf + 0x08);
    out_pkt->ttl_ms = get_u32_le(buf + 0x0C);
    out_pkt->avg_speed_x10_mph = get_u16_le(buf + 0x10);
    out_pkt->limit_mph = get_u16_le(buf + 0x12);
    out_pkt->remaining_m = get_u32_le(buf + 0x14);
    out_pkt->approach_state = buf[0x18];
    out_pkt->approach_limit_mph = buf[0x19];
    out_pkt->approach_dist_m = get_u16_le(buf + 0x1A);
    memcpy(out_pkt->reserved, buf + 0x1C, 16u);
    out_pkt->crc32 = expected_crc;

    return 0;
}

bool tsic_is_expired(uint64_t now_ms, uint64_t rx_ms, uint32_t ttl_ms)
{
    if (ttl_ms == 0u) {
        return true;
    }
    if (now_ms >= rx_ms) {
        return (now_ms - rx_ms) > (uint64_t)ttl_ms;
    }
    /* Handle 32-bit monotonic millisecond wrap-around cleanly */
    if (now_ms <= 0xFFFFFFFFULL && rx_ms <= 0xFFFFFFFFULL &&
        (rx_ms - now_ms) > 0x80000000ULL) {
        uint32_t elapsed = (uint32_t)now_ms - (uint32_t)rx_ms;
        return elapsed > ttl_ms;
    }
    /* Backward/invalid timestamp fails closed */
    return true;
}

int tsip_encode(const TsipPacket *pkt, uint8_t out_buf[TSIP_PACKET_SIZE])
{
    uint32_t crc;
    uint32_t ttl;
    uint8_t i;

    if (pkt == NULL || out_buf == NULL || pkt->pin_count > TSIP_MAX_PINS) {
        return -1;
    }

    memset(out_buf, 0, TSIP_PACKET_SIZE);
    out_buf[0] = (uint8_t)TSIP_MAGIC_0;
    out_buf[1] = (uint8_t)TSIP_MAGIC_1;
    out_buf[2] = (uint8_t)TSIP_MAGIC_2;
    out_buf[3] = (uint8_t)TSIP_MAGIC_3;
    put_u16_le(out_buf + 0x04, TSIP_VERSION);
    put_u16_le(out_buf + 0x06, pkt->flags);
    put_u32_le(out_buf + 0x08, pkt->seq);
    ttl = (pkt->ttl_ms == 0u) ? TSIC_DEFAULT_TTL_MS : pkt->ttl_ms;
    put_u32_le(out_buf + 0x0C, ttl);
    out_buf[0x10] = pkt->pin_count;
    /* Bytes 0x11..0x13 stay zeroed */

    for (i = 0u; i < pkt->pin_count; ++i) {
        size_t base = 0x14u + (size_t)i * 12u;
        put_u32_le(out_buf + base + 0x00u, (uint32_t)pkt->pins[i].lat_e6);
        put_u32_le(out_buf + base + 0x04u, (uint32_t)pkt->pins[i].lon_e6);
        out_buf[base + 0x08u] = pkt->pins[i].cam_type;
        /* Pad bytes 0x09..0x0B and unused slots stay zeroed */
    }

    crc = sc_crc32(out_buf, 0x194u);
    put_u32_le(out_buf + 0x194u, crc);
    return 0;
}

int tsip_decode(const uint8_t *buf, size_t len, TsipPacket *out_pkt)
{
    uint32_t expected_crc;
    uint32_t actual_crc;
    uint16_t version;
    uint8_t pin_count;
    uint8_t i;

    if (buf == NULL || out_pkt == NULL || len != TSIP_PACKET_SIZE) {
        return -1;
    }

    if (buf[0] != (uint8_t)TSIP_MAGIC_0 ||
        buf[1] != (uint8_t)TSIP_MAGIC_1 ||
        buf[2] != (uint8_t)TSIP_MAGIC_2 ||
        buf[3] != (uint8_t)TSIP_MAGIC_3) {
        return -1;
    }

    version = get_u16_le(buf + 0x04);
    if (version != TSIP_VERSION) {
        return -1;
    }

    pin_count = buf[0x10];
    if (pin_count > TSIP_MAX_PINS) {
        return -1;
    }

    expected_crc = get_u32_le(buf + 0x194u);
    actual_crc = sc_crc32(buf, 0x194u);
    if (expected_crc != actual_crc) {
        return -1;
    }

    memset(out_pkt, 0, sizeof(*out_pkt));
    memcpy(out_pkt->magic, buf, 4u);
    out_pkt->version = version;
    out_pkt->flags = get_u16_le(buf + 0x06);
    out_pkt->seq = get_u32_le(buf + 0x08);
    out_pkt->ttl_ms = get_u32_le(buf + 0x0C);
    out_pkt->pin_count = pin_count;
    memcpy(out_pkt->reserved, buf + 0x11, 3u);

    for (i = 0u; i < pin_count; ++i) {
        size_t base = 0x14u + (size_t)i * 12u;
        out_pkt->pins[i].lat_e6 = (int32_t)get_u32_le(buf + base + 0x00u);
        out_pkt->pins[i].lon_e6 = (int32_t)get_u32_le(buf + base + 0x04u);
        out_pkt->pins[i].cam_type = buf[base + 0x08u];
        memcpy(out_pkt->pins[i].pad, buf + base + 0x09u, 3u);
    }

    out_pkt->crc32 = expected_crc;
    return 0;
}
