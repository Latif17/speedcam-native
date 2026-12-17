#ifndef SPEEDCAM_TSIC_H
#define SPEEDCAM_TSIC_H

#include "tcdb.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TSIC_MAGIC_0 'T'
#define TSIC_MAGIC_1 'S'
#define TSIC_MAGIC_2 'I'
#define TSIC_MAGIC_3 'C'
#define TSIC_VERSION 1u
#define TSIC_PACKET_SIZE 48u
#define TSIC_UDP_PORT 49180u
#define TSIC_DEFAULT_TTL_MS 2000u

typedef enum {
    TSIC_FLAG_ZONE_ACTIVE = (1u << 0),
    TSIC_FLAG_OVERSPEED = (1u << 1),
    TSIC_FLAG_LIMIT_VARIABLE = (1u << 2),
    TSIC_FLAG_NO_ENTRY_AVG = (1u << 3),
    TSIC_FLAG_METRIC_DIST = (1u << 4),
    TSIC_FLAG_NIGHT_MODE = (1u << 5),
    TSIC_FLAG_DARK_DAY = (1u << 6),
    TSIC_FLAG_APPROACH_ACTIVE = (1u << 7),
    TSIC_FLAG_EN_GB = (1u << 8)
} TsicFlags;

/* Mirrors stock RoadObjectState 0..9 */
typedef enum {
    TSIC_STATE_NONE = 0,
    TSIC_STATE_FIXED_SPEED_CAM = 1,
    TSIC_STATE_RED_LIGHT_SPEED_CAM = 2,
    TSIC_STATE_AVERAGE_SPEED_ZONE_BEGIN = 3,
    TSIC_STATE_AVERAGE_SPEED_ZONE_END = 4,
    TSIC_STATE_VARIABLE_SPEED_CAM = 5,
    TSIC_STATE_DANGEROUS_ZONE_BEGIN = 6,
    TSIC_STATE_DANGEROUS_ZONE_END = 7,
    TSIC_STATE_MOBILE_SPEED_CAM_ZONE_BEGIN = 8,
    TSIC_STATE_MOBILE_SPEED_CAM_ZONE_END = 9
} TsicRoadObjectState;

typedef struct {
    char magic[4];                  /* 0x00: "TSIC" */
    uint16_t version;               /* 0x04: 1 */
    uint16_t flags;                 /* 0x06 */
    uint32_t seq;                   /* 0x08 */
    uint32_t ttl_ms;                /* 0x0C */
    uint16_t avg_speed_x10_mph;     /* 0x10 */
    uint16_t limit_mph;             /* 0x12 */
    uint32_t remaining_m;           /* 0x14 */
    uint8_t approach_state;         /* 0x18 */
    uint8_t approach_limit_mph;     /* 0x19 */
    uint16_t approach_dist_m;       /* 0x1A */
    uint8_t reserved[16];           /* 0x1C..0x2B */
    uint32_t crc32;                 /* 0x2C..0x2F */
} TsicPacket;

TCDB_STATIC_ASSERT(sizeof(TsicPacket) == 48u, "TsicPacket must be 48 bytes");
TCDB_STATIC_ASSERT(offsetof(TsicPacket, magic) == 0x00u, "tsic.magic offset");
TCDB_STATIC_ASSERT(offsetof(TsicPacket, version) == 0x04u, "tsic.version offset");
TCDB_STATIC_ASSERT(offsetof(TsicPacket, flags) == 0x06u, "tsic.flags offset");
TCDB_STATIC_ASSERT(offsetof(TsicPacket, seq) == 0x08u, "tsic.seq offset");
TCDB_STATIC_ASSERT(offsetof(TsicPacket, ttl_ms) == 0x0Cu, "tsic.ttl_ms offset");
TCDB_STATIC_ASSERT(offsetof(TsicPacket, avg_speed_x10_mph) == 0x10u, "tsic.avg_speed_x10_mph offset");
TCDB_STATIC_ASSERT(offsetof(TsicPacket, limit_mph) == 0x12u, "tsic.limit_mph offset");
TCDB_STATIC_ASSERT(offsetof(TsicPacket, remaining_m) == 0x14u, "tsic.remaining_m offset");
TCDB_STATIC_ASSERT(offsetof(TsicPacket, approach_state) == 0x18u, "tsic.approach_state offset");
TCDB_STATIC_ASSERT(offsetof(TsicPacket, approach_limit_mph) == 0x19u, "tsic.approach_limit_mph offset");
TCDB_STATIC_ASSERT(offsetof(TsicPacket, approach_dist_m) == 0x1Au, "tsic.approach_dist_m offset");
TCDB_STATIC_ASSERT(offsetof(TsicPacket, reserved) == 0x1Cu, "tsic.reserved offset");
TCDB_STATIC_ASSERT(offsetof(TsicPacket, crc32) == 0x2Cu, "tsic.crc32 offset");

/* Encodes `pkt` into little-endian 48-byte buffer with computed CRC-32.
 * Returns 0 on success, -1 on invalid arguments. */
int tsic_encode(const TsicPacket *pkt, uint8_t out_buf[TSIC_PACKET_SIZE]);

/* Decodes and validates 48-byte buffer (magic, version, reserved?, CRC-32).
 * Returns 0 on success, -1 on invalid/corrupted packet. */
int tsic_decode(const uint8_t *buf, size_t len, TsicPacket *out_pkt);

/* Returns true if packet is expired relative to rx_ms.
 * Handles 32-bit monotonic ms wrap-around safely. */
bool tsic_is_expired(uint64_t now_ms, uint64_t rx_ms, uint32_t ttl_ms);

/* Companion 408-byte TSIP v1 active-route/free-drive IC pin-list protocol */
#define TSIP_MAGIC_0 'T'
#define TSIP_MAGIC_1 'S'
#define TSIP_MAGIC_2 'I'
#define TSIP_MAGIC_3 'P'
#define TSIP_VERSION 1u
#define TSIP_MAX_PINS 32u
#define TSIP_PACKET_SIZE 408u

typedef enum {
    TSIP_FLAG_NIGHT_MODE   = (1u << 0),
    TSIP_FLAG_DARK_DAY     = (1u << 1),
    TSIP_FLAG_ROUTE_ACTIVE = (1u << 2)
} TsipFlags;

typedef struct {
    int32_t lat_e6;
    int32_t lon_e6;
    uint8_t cam_type;
    uint8_t pad[3];
} TsipPin; /* 12 bytes */

TCDB_STATIC_ASSERT(sizeof(TsipPin) == 12u, "TsipPin must be 12 bytes");
TCDB_STATIC_ASSERT(offsetof(TsipPin, lat_e6) == 0x00u, "tsip_pin.lat_e6 offset");
TCDB_STATIC_ASSERT(offsetof(TsipPin, lon_e6) == 0x04u, "tsip_pin.lon_e6 offset");
TCDB_STATIC_ASSERT(offsetof(TsipPin, cam_type) == 0x08u, "tsip_pin.cam_type offset");
TCDB_STATIC_ASSERT(offsetof(TsipPin, pad) == 0x09u, "tsip_pin.pad offset");

typedef struct {
    char     magic[4];              /* 0x00: "TSIP" */
    uint16_t version;               /* 0x04: 1 */
    uint16_t flags;                 /* 0x06 */
    uint32_t seq;                   /* 0x08 */
    uint32_t ttl_ms;                /* 0x0C */
    uint8_t  pin_count;             /* 0x10: 0..32 */
    uint8_t  reserved[3];           /* 0x11..0x13 */
    TsipPin  pins[TSIP_MAX_PINS];   /* 0x14..0x193 */
    uint32_t crc32;                 /* 0x194..0x197 */
} TsipPacket; /* 408 bytes */

TCDB_STATIC_ASSERT(sizeof(TsipPacket) == TSIP_PACKET_SIZE, "TsipPacket must be 408 bytes");
TCDB_STATIC_ASSERT(offsetof(TsipPacket, magic) == 0x00u, "tsip.magic offset");
TCDB_STATIC_ASSERT(offsetof(TsipPacket, version) == 0x04u, "tsip.version offset");
TCDB_STATIC_ASSERT(offsetof(TsipPacket, flags) == 0x06u, "tsip.flags offset");
TCDB_STATIC_ASSERT(offsetof(TsipPacket, seq) == 0x08u, "tsip.seq offset");
TCDB_STATIC_ASSERT(offsetof(TsipPacket, ttl_ms) == 0x0Cu, "tsip.ttl_ms offset");
TCDB_STATIC_ASSERT(offsetof(TsipPacket, pin_count) == 0x10u, "tsip.pin_count offset");
TCDB_STATIC_ASSERT(offsetof(TsipPacket, reserved) == 0x11u, "tsip.reserved offset");
TCDB_STATIC_ASSERT(offsetof(TsipPacket, pins) == 0x14u, "tsip.pins offset");
TCDB_STATIC_ASSERT(offsetof(TsipPacket, crc32) == 0x194u, "tsip.crc32 offset");

/* Encodes `pkt` into little-endian 408-byte buffer with computed CRC-32.
 * Returns 0 on success, -1 on invalid arguments or pin_count > TSIP_MAX_PINS. */
int tsip_encode(const TsipPacket *pkt, uint8_t out_buf[TSIP_PACKET_SIZE]);

/* Decodes and validates 408-byte buffer (magic, version, pin_count <= 32, CRC-32).
 * Returns 0 on success, -1 on invalid/corrupted packet. */
int tsip_decode(const uint8_t *buf, size_t len, TsipPacket *out_pkt);

#ifdef __cplusplus
}
#endif

#endif /* SPEEDCAM_TSIC_H */
