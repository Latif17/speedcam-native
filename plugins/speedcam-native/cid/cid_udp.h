#ifndef SPEEDCAM_CID_UDP_H
#define SPEEDCAM_CID_UDP_H

#include "embedded_assets.h"
#include "../core/speedcam_engine.h"
#include "../core/tsic.h"

#include <netinet/in.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SC_CID_IC_UDP_DEFAULT_PORT 49180u
#define SC_CID_TEST_IPC_DEFAULT_PORT 49181u
#define SC_CID_IC_HEARTBEAT_MS 1000u

typedef struct {
    bool enabled;
    int sock_fd;
    struct sockaddr_in dest_addr;
    socklen_t dest_addr_len;
    bool has_prev_pkt;
    TsicPacket prev_pkt;
    uint64_t last_send_ms;
    uint64_t packets_sent;
    bool has_prev_pins_pkt;
    TsipPacket prev_pins_pkt;
    uint64_t last_pins_send_ms;
    uint64_t pin_packets_sent;
} ScCidIcUdpSender;

typedef struct {
    bool active;
    bool has_lat_lon;
    double lat_deg;
    double lon_deg;
    bool has_heading;
    double heading_deg;
    bool has_speed_mps;
    double speed_mps;
    bool has_shift;
    uint8_t shift_state;
    bool has_nav_active;
    uint8_t nav_active_route_status;
    bool has_rerouting;
    uint8_t nav_rerouting_status;
    bool has_tracking_mode;
    uint8_t map_tracking_mode;
    bool has_zoom;
    uint8_t map_zoom_level;
    bool has_rhd;
    bool is_rhd;
    bool has_night;
    bool night_mode;
    bool has_dark_day;
    bool dark_day;
    bool has_metric;
    bool metric_dist;
    bool has_mute;
    bool mute_nav_vol;
    bool has_nav_vol;
    double nav_audio_vol;
    bool has_chime_guidance;
    bool gui_chime_guidance;
    bool pending_dismiss;
    bool has_ttl;
    uint64_t updated_ms;
    uint64_t ttl_ms;
} ScCidTestOverride;

typedef struct {
    bool enabled;
    int sock_fd;
    uint16_t bound_port;
    ScCidTestOverride ov;
} ScCidTestIpc;

typedef struct {
    uint64_t ticks_total;
    uint64_t setter_calls_total;
    bool active_zone;
    uint32_t zone_id;
    double avg_speed_mph;
    bool overspeed;
    uint8_t approach_state;
    size_t pin_count;
    bool rhd;
    bool syms_ok;
    bool db_loaded;
    uint64_t ic_udp_sent;
    bool has_map_transform;
    bool overlays_ok;
    bool nav_win_ok;
    bool pins_ok;
    bool banner_ok;
    bool banner_vis;
    bool banner_have_vis;
    bool capsule_ok;
    uint32_t pins_vis;
    int32_t pin0_x;
    int32_t pin0_y;
    uint64_t pixmap_fails;
    size_t route_pts;
    bool route_matched;
    uint32_t route_gen;
} ScCidStatusSnapshot;

/* Validates that `path` is non-empty and does NOT reside under /var. */
bool sc_cid_path_is_non_var(const char *path);

/* Initializes unconnected non-blocking UDP sender for IC TSIC/TSIP mirror.
 * Enabled only if `enable` is true AND `host` is a strict numeric IPv4 address.
 * Returns 0 on success (or disabled), -1 on invalid host/error. */
int sc_cid_ic_udp_init(ScCidIcUdpSender *sender, bool enable, const char *host, uint16_t port);
/* Attaches an already-connected datagram fd (e.g., socketpair for sandboxed host tests). */
int sc_cid_ic_udp_attach_fd(ScCidIcUdpSender *sender, int fd);
void sc_cid_ic_udp_close(ScCidIcUdpSender *sender);

/* Sends `pkt` if active state changed, transitioned active->inactive, or 1 Hz heartbeat elapsed.
 * Returns 1 if sent, 0 if skipped, -1 on error. */
int sc_cid_ic_udp_maybe_send(ScCidIcUdpSender *sender, uint64_t now_ms, const TsicPacket *pkt);

/* Sends 408-byte TSIP `pkt` if pin list/flags changed, transitioned non-empty->empty,
 * or 1 Hz heartbeat elapsed while non-empty. Returns 1 if sent, 0 if skipped, -1 on error. */
int sc_cid_ic_udp_maybe_send_pins(
    ScCidIcUdpSender *sender,
    uint64_t now_ms,
    const TsipPacket *pkt);

/* Bench-only synthetic telemetry injector (127.0.0.1:49181). */
int sc_cid_test_ipc_init(ScCidTestIpc *ipc, bool enable, uint16_t port);
int sc_cid_test_ipc_attach_fd(ScCidTestIpc *ipc, int fd);
void sc_cid_test_ipc_close(ScCidTestIpc *ipc);

/* Parses a single text key=value or binary SCFX frame into `ov`. Returns 0 on success, -1 on invalid. */
int sc_cid_parse_test_frame(const uint8_t *buf, size_t len, uint64_t now_ms, ScCidTestOverride *ov);

/* Polls non-blocking UDP socket and updates `ipc->ov`. Returns count of valid frames applied. */
int sc_cid_test_ipc_poll(ScCidTestIpc *ipc, uint64_t now_ms);

/* Applies active test overrides (within TTL, or infinite if ttl_ms == 0) onto `tel_in` and `is_rhd`. */
void sc_cid_apply_test_override(
    ScCidTestIpc *ipc,
    uint64_t now_ms,
    ScTelemetryInput *tel_in,
    bool *is_rhd,
    bool *out_dismiss_requested);

/* Writes status JSON atomically to `path` (only when `enabled` is true; rejects any /var path).
 * Returns 0 on success, -1 on disabled/rejected/error. */
int sc_cid_write_status_file(const char *path, bool enabled, const ScCidStatusSnapshot *snap);

/* Materializes the 18 embedded MCU2 PNGs atomically into `asset_dir` (0755 dir, 0644 files).
 * Validates `sc_cid_path_is_non_var(asset_dir)`. Returns 0 on success, -1 on error. */
int sc_cid_materialize_assets(const char *asset_dir);

/* Builds deterministic materialized PNG path for (kind, theme, icon) inside `asset_dir`.
 * Returns 0 on success, -1 on invalid path/args/overflow. */
int sc_cid_get_asset_path(
    const char *asset_dir,
    ScAssetKind kind,
    ScAssetTheme theme,
    ScAssetIcon icon,
    char *out_path,
    size_t out_sz);

#ifdef __cplusplus
}
#endif

#endif /* SPEEDCAM_CID_UDP_H */
