#define _POSIX_C_SOURCE 200809L
#include "cid_udp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static int set_nonblocking_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return -1;
    }
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return -1;
    }
    flags = fcntl(fd, F_GETFD, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
    return 0;
}

bool sc_cid_path_is_non_var(const char *path)
{
    const char *p;
    if (path == NULL || path[0] == '\0') {
        return false;
    }
    /* Normalize repeated leading slashes */
    p = path;
    while (p[0] == '/' && p[1] == '/') {
        p++;
    }
    /* Reject any path traversal component ("..") */
    if (strstr(path, "/../") != NULL || strcmp(path, "..") == 0 ||
        strncmp(path, "../", 3) == 0) {
        return false;
    }
    {
        size_t len = strlen(path);
        if (len >= 3u && strcmp(path + len - 3u, "/..") == 0) {
            return false;
        }
    }
    /* Reject any path under the disallowed var prefix */
    if (p[0] == '/' && p[1] == 'v' && p[2] == 'a' && p[3] == 'r' &&
        (p[4] == '/' || p[4] == '\0')) {
        return false;
    }
    return true;
}

int sc_cid_ic_udp_init(ScCidIcUdpSender *sender, bool enable, const char *host, uint16_t port)
{
    uint16_t target_port = (port != 0u) ? port : (uint16_t)SC_CID_IC_UDP_DEFAULT_PORT;
    struct in_addr parsed_ip;
    int fd;

    if (sender == NULL) {
        return -1;
    }
    memset(sender, 0, sizeof(*sender));
    sender->sock_fd = -1;

    if (!enable) {
        return 0;
    }
    if (host == NULL || host[0] == '\0' || inet_pton(AF_INET, host, &parsed_ip) != 1) {
        return -1;
    }

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }
    if (set_nonblocking_cloexec(fd) != 0) {
        close(fd);
        return -1;
    }

    sender->dest_addr.sin_family = AF_INET;
    sender->dest_addr.sin_port = htons(target_port);
    sender->dest_addr.sin_addr = parsed_ip;
    sender->dest_addr_len = (socklen_t)sizeof(sender->dest_addr);

    sender->sock_fd = fd;
    sender->enabled = true;
    return 0;
}

int sc_cid_ic_udp_attach_fd(ScCidIcUdpSender *sender, int fd)
{
    if (sender == NULL || fd < 0) {
        return -1;
    }
    memset(sender, 0, sizeof(*sender));
    if (set_nonblocking_cloexec(fd) != 0) {
        return -1;
    }
    sender->sock_fd = fd;
    sender->dest_addr_len = 0;
    sender->enabled = true;
    return 0;
}

void sc_cid_ic_udp_close(ScCidIcUdpSender *sender)
{
    if (sender == NULL) {
        return;
    }
    if (sender->sock_fd >= 0) {
        close(sender->sock_fd);
        sender->sock_fd = -1;
    }
    sender->enabled = false;
}

static int send_udp_wire(const ScCidIcUdpSender *sender, const uint8_t *wire, size_t len)
{
    ssize_t n;
    if (sender->dest_addr_len > 0) {
        n = sendto(
            sender->sock_fd,
            wire,
            len,
            0,
            (const struct sockaddr *)&sender->dest_addr,
            sender->dest_addr_len);
    } else {
        n = send(sender->sock_fd, wire, len, 0);
    }
    return (n == (ssize_t)len) ? 0 : -1;
}

static bool tsic_state_differs(const TsicPacket *a, const TsicPacket *b)
{
    return a->flags != b->flags ||
           a->avg_speed_x10_mph != b->avg_speed_x10_mph ||
           a->limit_mph != b->limit_mph ||
           a->remaining_m != b->remaining_m ||
           a->approach_state != b->approach_state ||
           a->approach_limit_mph != b->approach_limit_mph ||
           a->approach_dist_m != b->approach_dist_m;
}

static bool tsip_state_differs(const TsipPacket *a, const TsipPacket *b)
{
    uint8_t i;
    if (a->flags != b->flags || a->pin_count != b->pin_count) {
        return true;
    }
    for (i = 0u; i < a->pin_count && i < TSIP_MAX_PINS; ++i) {
        if (a->pins[i].lat_e6 != b->pins[i].lat_e6 ||
            a->pins[i].lon_e6 != b->pins[i].lon_e6 ||
            a->pins[i].cam_type != b->pins[i].cam_type) {
            return true;
        }
    }
    return false;
}

int sc_cid_ic_udp_maybe_send(ScCidIcUdpSender *sender, uint64_t now_ms, const TsicPacket *pkt)
{
    bool is_active;
    bool was_active;
    bool should_send = false;
    uint8_t wire[TSIC_PACKET_SIZE];

    if (sender == NULL || pkt == NULL) {
        return -1;
    }
    if (!sender->enabled || sender->sock_fd < 0) {
        return 0;
    }

    is_active = ((pkt->flags & (TSIC_FLAG_ZONE_ACTIVE | TSIC_FLAG_APPROACH_ACTIVE)) != 0u);
    was_active = sender->has_prev_pkt &&
                 ((sender->prev_pkt.flags & (TSIC_FLAG_ZONE_ACTIVE | TSIC_FLAG_APPROACH_ACTIVE)) != 0u);

    if (!sender->has_prev_pkt) {
        if (is_active) {
            should_send = true;
        }
    } else if (tsic_state_differs(&sender->prev_pkt, pkt)) {
        if (is_active || was_active) {
            should_send = true;
        }
    } else if (is_active && now_ms >= sender->last_send_ms &&
               (now_ms - sender->last_send_ms) >= SC_CID_IC_HEARTBEAT_MS) {
        should_send = true;
    }

    if (!should_send) {
        return 0;
    }

    if (tsic_encode(pkt, wire) != 0) {
        return -1;
    }
    if (send_udp_wire(sender, wire, sizeof(wire)) != 0) {
        return -1;
    }

    sender->prev_pkt = *pkt;
    sender->has_prev_pkt = true;
    sender->last_send_ms = now_ms;
    sender->packets_sent++;
    return 1;
}

int sc_cid_ic_udp_maybe_send_pins(ScCidIcUdpSender *sender, uint64_t now_ms, const TsipPacket *pkt)
{
    bool is_active;
    bool was_active;
    bool should_send = false;
    uint8_t wire[TSIP_PACKET_SIZE];

    if (sender == NULL || pkt == NULL || pkt->pin_count > TSIP_MAX_PINS) {
        return -1;
    }
    if (!sender->enabled || sender->sock_fd < 0) {
        return 0;
    }

    is_active = (pkt->pin_count > 0u);
    was_active = sender->has_prev_pins_pkt && (sender->prev_pins_pkt.pin_count > 0u);

    if (!sender->has_prev_pins_pkt) {
        if (is_active) {
            should_send = true;
        }
    } else if (tsip_state_differs(&sender->prev_pins_pkt, pkt)) {
        if (is_active || was_active) {
            should_send = true;
        }
    } else if (is_active && now_ms >= sender->last_pins_send_ms &&
               (now_ms - sender->last_pins_send_ms) >= SC_CID_IC_HEARTBEAT_MS) {
        should_send = true;
    }

    if (!should_send) {
        return 0;
    }

    if (tsip_encode(pkt, wire) != 0) {
        return -1;
    }
    if (send_udp_wire(sender, wire, sizeof(wire)) != 0) {
        return -1;
    }

    sender->prev_pins_pkt = *pkt;
    sender->has_prev_pins_pkt = true;
    sender->last_pins_send_ms = now_ms;
    sender->pin_packets_sent++;
    return 1;
}

int sc_cid_test_ipc_init(ScCidTestIpc *ipc, bool enable, uint16_t port)
{
    struct sockaddr_in addr;
    socklen_t addr_len = sizeof(addr);
    int fd;

    if (ipc == NULL) {
        return -1;
    }
    memset(ipc, 0, sizeof(*ipc));
    ipc->sock_fd = -1;

    if (!enable) {
        return 0;
    }

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }
    if (set_nonblocking_cloexec(fd) != 0) {
        close(fd);
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(0x7f000001u); /* 127.0.0.1 loopback */
    addr.sin_port = htons(port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    if (getsockname(fd, (struct sockaddr *)&addr, &addr_len) == 0) {
        ipc->bound_port = ntohs(addr.sin_port);
    }

    ipc->sock_fd = fd;
    ipc->enabled = true;
    return 0;
}

int sc_cid_test_ipc_attach_fd(ScCidTestIpc *ipc, int fd)
{
    if (ipc == NULL || fd < 0) {
        return -1;
    }
    memset(ipc, 0, sizeof(*ipc));
    if (set_nonblocking_cloexec(fd) != 0) {
        return -1;
    }
    ipc->sock_fd = fd;
    ipc->enabled = true;
    return 0;
}

void sc_cid_test_ipc_close(ScCidTestIpc *ipc)
{
    if (ipc == NULL) {
        return;
    }
    if (ipc->sock_fd >= 0) {
        close(ipc->sock_fd);
        ipc->sock_fd = -1;
    }
    ipc->enabled = false;
}

static bool parse_bool_strict(const char *val, bool *out_b)
{
    if (strcmp(val, "1") == 0 || strcmp(val, "true") == 0 || strcmp(val, "TRUE") == 0) {
        *out_b = true;
        return true;
    }
    if (strcmp(val, "0") == 0 || strcmp(val, "false") == 0 || strcmp(val, "FALSE") == 0) {
        *out_b = false;
        return true;
    }
    return false;
}

static bool parse_double_bounded(const char *val, double min_v, double max_v, double *out_d)
{
    char *endptr = NULL;
    double d;
    if (val == NULL || val[0] == '\0') {
        return false;
    }
    errno = 0;
    d = strtod(val, &endptr);
    if (errno != 0 || endptr == val || *endptr != '\0' || !isfinite(d)) {
        return false;
    }
    if (d < min_v || d > max_v) {
        return false;
    }
    *out_d = d;
    return true;
}

static bool parse_u64_bounded(const char *val, uint64_t max_v, uint64_t *out_u)
{
    char *endptr = NULL;
    unsigned long long u;
    if (val == NULL || val[0] == '\0' || val[0] == '-') {
        return false;
    }
    errno = 0;
    u = strtoull(val, &endptr, 10);
    if (errno != 0 || endptr == val || *endptr != '\0' || (uint64_t)u > max_v) {
        return false;
    }
    *out_u = (uint64_t)u;
    return true;
}

int sc_cid_parse_test_frame(const uint8_t *buf, size_t len, uint64_t now_ms, ScCidTestOverride *ov)
{
    char text[512];
    char *saveptr = NULL;
    char *tok;
    ScCidTestOverride candidate;
    bool any_field = false;
    bool clear_req = false;

    if (buf == NULL || len == 0u || len >= sizeof(text) || ov == NULL) {
        return -1;
    }

    memcpy(text, buf, len);
    text[len] = '\0';
    candidate = *ov;

    for (tok = strtok_r(text, " \t\r\n,;", &saveptr);
         tok != NULL;
         tok = strtok_r(NULL, " \t\r\n,;", &saveptr)) {
        char *eq = strchr(tok, '=');
        const char *k;
        const char *v;
        double dval = 0.0;
        uint64_t uval = 0u;
        bool bval = false;

        if (eq == NULL || eq == tok || eq[1] == '\0') {
            return -1;
        }
        *eq = '\0';
        k = tok;
        v = eq + 1;

        if (strcmp(k, "clear") == 0) {
            if (!parse_bool_strict(v, &bval)) {
                return -1;
            }
            if (bval) {
                clear_req = true;
            }
            any_field = true;
        } else if (strcmp(k, "lat") == 0) {
            if (!parse_double_bounded(v, -90.0, 90.0, &dval)) {
                return -1;
            }
            candidate.has_lat_lon = true;
            candidate.lat_deg = dval;
            any_field = true;
        } else if (strcmp(k, "lon") == 0) {
            if (!parse_double_bounded(v, -180.0, 180.0, &dval)) {
                return -1;
            }
            candidate.has_lat_lon = true;
            candidate.lon_deg = dval;
            any_field = true;
        } else if (strcmp(k, "hdg") == 0 || strcmp(k, "heading") == 0) {
            if (!parse_double_bounded(v, -360.0, 360.0, &dval)) {
                return -1;
            }
            candidate.has_heading = true;
            candidate.heading_deg = dval;
            any_field = true;
        } else if (strcmp(k, "speed_mps") == 0 || strcmp(k, "speed") == 0) {
            if (!parse_double_bounded(v, 0.0, 150.0, &dval)) {
                return -1;
            }
            candidate.has_speed_mps = true;
            candidate.speed_mps = dval;
            any_field = true;
        } else if (strcmp(k, "shift") == 0) {
            if (!parse_u64_bounded(v, 5u, &uval)) {
                return -1;
            }
            candidate.has_shift = true;
            candidate.shift_state = (uint8_t)uval;
            any_field = true;
        } else if (strcmp(k, "nav") == 0) {
            if (!parse_u64_bounded(v, 5u, &uval)) {
                return -1;
            }
            candidate.has_nav_active = true;
            candidate.nav_active_route_status = (uint8_t)uval;
            any_field = true;
        } else if (strcmp(k, "reroute") == 0) {
            if (!parse_u64_bounded(v, 2u, &uval)) {
                return -1;
            }
            candidate.has_rerouting = true;
            candidate.nav_rerouting_status = (uint8_t)uval;
            any_field = true;
        } else if (strcmp(k, "track") == 0) {
            if (!parse_u64_bounded(v, 4u, &uval)) {
                return -1;
            }
            candidate.has_tracking_mode = true;
            candidate.map_tracking_mode = (uint8_t)uval;
            any_field = true;
        } else if (strcmp(k, "zoom") == 0) {
            if (!parse_u64_bounded(v, 30u, &uval)) {
                return -1;
            }
            candidate.has_zoom = true;
            candidate.map_zoom_level = (uint8_t)uval;
            any_field = true;
        } else if (strcmp(k, "rhd") == 0) {
            if (!parse_bool_strict(v, &bval)) {
                return -1;
            }
            candidate.has_rhd = true;
            candidate.is_rhd = bval;
            any_field = true;
        } else if (strcmp(k, "night") == 0) {
            if (!parse_bool_strict(v, &bval)) {
                return -1;
            }
            candidate.has_night = true;
            candidate.night_mode = bval;
            any_field = true;
        } else if (strcmp(k, "dark_day") == 0) {
            if (!parse_bool_strict(v, &bval)) {
                return -1;
            }
            candidate.has_dark_day = true;
            candidate.dark_day = bval;
            any_field = true;
        } else if (strcmp(k, "metric") == 0) {
            if (!parse_bool_strict(v, &bval)) {
                return -1;
            }
            candidate.has_metric = true;
            candidate.metric_dist = bval;
            any_field = true;
        } else if (strcmp(k, "mute") == 0) {
            if (!parse_bool_strict(v, &bval)) {
                return -1;
            }
            candidate.has_mute = true;
            candidate.mute_nav_vol = bval;
            any_field = true;
        } else if (strcmp(k, "nav_vol") == 0) {
            if (!parse_double_bounded(v, 0.0, 100.0, &dval)) {
                return -1;
            }
            candidate.has_nav_vol = true;
            candidate.nav_audio_vol = dval;
            any_field = true;
        } else if (strcmp(k, "chime_guidance") == 0) {
            if (!parse_bool_strict(v, &bval)) {
                return -1;
            }
            candidate.has_chime_guidance = true;
            candidate.gui_chime_guidance = bval;
            any_field = true;
        } else if (strcmp(k, "dismiss") == 0) {
            if (!parse_bool_strict(v, &bval)) {
                return -1;
            }
            if (bval) {
                candidate.pending_dismiss = true;
            }
            any_field = true;
        } else if (strcmp(k, "ttl_ms") == 0) {
            if (!parse_u64_bounded(v, 86400000ull, &uval)) {
                return -1;
            }
            candidate.has_ttl = true;
            candidate.ttl_ms = uval;
            any_field = true;
        }
    }

    if (!any_field) {
        return -1;
    }
    if (clear_req) {
        memset(ov, 0, sizeof(*ov));
        return 0;
    }
    candidate.active = true;
    candidate.updated_ms = now_ms;
    if (!candidate.has_ttl) {
        candidate.ttl_ms = 5000u;
    }
    *ov = candidate;
    return 0;
}

int sc_cid_test_ipc_poll(ScCidTestIpc *ipc, uint64_t now_ms)
{
    uint8_t buf[512];
    int count = 0;
    int i;

    if (ipc == NULL || !ipc->enabled || ipc->sock_fd < 0) {
        return 0;
    }

    for (i = 0; i < 8; ++i) {
        ssize_t n = recvfrom(ipc->sock_fd, buf, sizeof(buf), 0, NULL, NULL);
        if (n <= 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            break;
        }
        if (sc_cid_parse_test_frame(buf, (size_t)n, now_ms, &ipc->ov) == 0) {
            count++;
        }
    }
    return count;
}

void sc_cid_apply_test_override(
    ScCidTestIpc *ipc,
    uint64_t now_ms,
    ScTelemetryInput *tel_in,
    bool *is_rhd,
    bool *out_dismiss_requested)
{
    ScCidTestOverride *ov;
    if (out_dismiss_requested != NULL) {
        *out_dismiss_requested = false;
    }
    if (ipc == NULL || !ipc->enabled || !ipc->ov.active || tel_in == NULL) {
        return;
    }
    ov = &ipc->ov;
    if (ov->ttl_ms > 0u && now_ms >= ov->updated_ms && (now_ms - ov->updated_ms) > ov->ttl_ms) {
        ov->active = false;
        return;
    }
    if (ov->has_lat_lon) {
        tel_in->lat_deg = ov->lat_deg;
        tel_in->lon_deg = ov->lon_deg;
        tel_in->pos_valid = true;
        tel_in->estimated_gps_valid = true;
        tel_in->gps_msg_id = SC_GPS_MSG_ESTIMATED;
    }
    if (ov->has_heading) {
        tel_in->heading_deg = ov->heading_deg;
    }
    if (ov->has_speed_mps) {
        tel_in->speed_mps = ov->speed_mps;
        tel_in->vapi_vehicle_speed_mph = ov->speed_mps * 2.2369362920544;
    }
    if (ov->has_shift) {
        tel_in->shift_state = ov->shift_state;
    }
    if (ov->has_nav_active) {
        tel_in->nav_active_route_status = ov->nav_active_route_status;
    }
    if (ov->has_rerouting) {
        tel_in->nav_rerouting_status = ov->nav_rerouting_status;
    }
    if (ov->has_tracking_mode) {
        tel_in->map_tracking_mode = ov->map_tracking_mode;
    }
    if (ov->has_zoom) {
        tel_in->map_zoom_level = ov->map_zoom_level;
    }
    if (ov->has_rhd && is_rhd != NULL) {
        *is_rhd = ov->is_rhd;
    }
    if (ov->has_night) {
        tel_in->night_mode = ov->night_mode;
    }
    if (ov->has_dark_day) {
        tel_in->dark_day = ov->dark_day;
    }
    if (ov->has_metric) {
        tel_in->metric_dist = ov->metric_dist;
    }
    if (ov->has_mute) {
        tel_in->mute_nav_vol = ov->mute_nav_vol;
    }
    if (ov->has_nav_vol) {
        tel_in->nav_audio_vol = ov->nav_audio_vol;
    }
    if (ov->has_chime_guidance) {
        tel_in->gui_chime_guidance = ov->gui_chime_guidance;
    }
    if (ov->pending_dismiss) {
        if (out_dismiss_requested != NULL) {
            *out_dismiss_requested = true;
        }
        ov->pending_dismiss = false;
    }
}

int sc_cid_write_status_file(const char *path, bool enabled, const ScCidStatusSnapshot *snap)
{
    char tmp_path[512];
    FILE *fp;
    int n;

    if (!enabled || snap == NULL || !sc_cid_path_is_non_var(path)) {
        return -1;
    }
    n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
        return -1;
    }

    fp = fopen(tmp_path, "w");
    if (fp == NULL) {
        return -1;
    }
    double safe_avg = isfinite(snap->avg_speed_mph) ? snap->avg_speed_mph : 0.0;

    fprintf(
        fp,
        "{\"ticks_total\":%llu,\"setter_calls_total\":%llu,\"active_zone\":%s,"
        "\"zone_id\":%u,\"avg_speed_mph\":%.2f,\"overspeed\":%s,"
        "\"approach_state\":%u,\"pin_count\":%zu,\"rhd\":%s,"
        "\"syms_ok\":%s,\"db_loaded\":%s,\"ic_udp_sent\":%llu,"
        "\"has_map_transform\":%s,\"overlays_ok\":%s,\"nav_win_ok\":%s,"
        "\"pins_ok\":%s,\"banner_ok\":%s,\"banner_vis\":%s,\"banner_have_vis\":%s,"
        "\"capsule_ok\":%s,\"pins_vis\":%u,\"pin0_x\":%d,\"pin0_y\":%d,\"pixmap_fails\":%llu,"
        "\"route_pts\":%zu,\"route_matched\":%s,\"route_gen\":%u}\n",
        (unsigned long long)snap->ticks_total,
        (unsigned long long)snap->setter_calls_total,
        snap->active_zone ? "true" : "false",
        snap->zone_id,
        safe_avg,
        snap->overspeed ? "true" : "false",
        (unsigned)snap->approach_state,
        snap->pin_count,
        snap->rhd ? "true" : "false",
        snap->syms_ok ? "true" : "false",
        snap->db_loaded ? "true" : "false",
        (unsigned long long)snap->ic_udp_sent,
        snap->has_map_transform ? "true" : "false",
        snap->overlays_ok ? "true" : "false",
        snap->nav_win_ok ? "true" : "false",
        snap->pins_ok ? "true" : "false",
        snap->banner_ok ? "true" : "false",
        snap->banner_vis ? "true" : "false",
        snap->banner_have_vis ? "true" : "false",
        snap->capsule_ok ? "true" : "false",
        snap->pins_vis,
        snap->pin0_x,
        snap->pin0_y,
        (unsigned long long)snap->pixmap_fails,
        snap->route_pts,
        snap->route_matched ? "true" : "false",
        snap->route_gen);
    if (fclose(fp) != 0) {
        unlink(tmp_path);
        return -1;
    }
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    return 0;
}

static int ensure_dir_0755(const char *dir_path)
{
    char buf[512];
    size_t len;
    size_t i;

    if (dir_path == NULL || dir_path[0] == '\0') {
        return -1;
    }
    len = strlen(dir_path);
    if (len >= sizeof(buf)) {
        return -1;
    }
    memcpy(buf, dir_path, len + 1u);
    while (len > 1u && buf[len - 1u] == '/') {
        buf[--len] = '\0';
    }

    for (i = 1u; i < len; ++i) {
        if (buf[i] == '/') {
            buf[i] = '\0';
            if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
                return -1;
            }
            buf[i] = '/';
        }
    }
    if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    if (chmod(buf, 0755) != 0) {
        return -1;
    }
    return 0;
}

static const ScEmbeddedAssetMeta *lookup_embedded_meta(
    ScAssetKind kind, ScAssetTheme theme, ScAssetIcon icon)
{
    int t = (int)theme;
    int ic = (int)icon;
    if (t < 0 || t > 2) {
        t = 0;
    }
    if (ic < 0 || ic > 4) {
        ic = 0;
    }
    if (kind == SC_ASSET_KIND_MARKER) {
        return &sc_embedded_assets_manifest[t * 5 + ic];
    }
    if (kind == SC_ASSET_KIND_TURN_LIST) {
        int tl_t = (t == (int)SC_ASSET_THEME_DAY) ? 0 : 1;
        return &sc_embedded_assets_manifest[15 + tl_t * 5 + ic];
    }
    if (kind == SC_ASSET_KIND_CAPSULE) {
        return &sc_embedded_assets_manifest[25 + t];
    }
    return NULL;
}

static int join_flat_asset_path(
    const char *asset_dir, const char *rel_path, char *out_path, size_t out_sz)
{
    char dir_buf[384];
    char flat_name[128];
    size_t dlen;
    size_t rlen;
    size_t i;
    int n;

    if (!sc_cid_path_is_non_var(asset_dir) || rel_path == NULL || out_path == NULL || out_sz == 0u) {
        return -1;
    }
    dlen = strlen(asset_dir);
    if (dlen == 0u || dlen >= sizeof(dir_buf)) {
        return -1;
    }
    memcpy(dir_buf, asset_dir, dlen + 1u);
    while (dlen > 1u && dir_buf[dlen - 1u] == '/') {
        dir_buf[--dlen] = '\0';
    }

    rlen = strlen(rel_path);
    if (rlen == 0u || rlen >= sizeof(flat_name)) {
        return -1;
    }
    for (i = 0u; i < rlen; ++i) {
        flat_name[i] = (rel_path[i] == '/') ? '_' : rel_path[i];
    }
    flat_name[rlen] = '\0';

    n = snprintf(out_path, out_sz, "%s/%s", dir_buf, flat_name);
    if (n <= 0 || (size_t)n >= out_sz) {
        return -1;
    }
    return 0;
}

int sc_cid_get_asset_path(
    const char *asset_dir,
    ScAssetKind kind,
    ScAssetTheme theme,
    ScAssetIcon icon,
    char *out_path,
    size_t out_sz)
{
    const ScEmbeddedAssetMeta *meta = lookup_embedded_meta(kind, theme, icon);
    if (meta == NULL) {
        return -1;
    }
    return join_flat_asset_path(asset_dir, meta->rel_path, out_path, out_sz);
}

int sc_cid_materialize_assets(const char *asset_dir)
{
    size_t i;

    if (!sc_cid_path_is_non_var(asset_dir)) {
        return -1;
    }
    if (ensure_dir_0755(asset_dir) != 0) {
        return -1;
    }

    for (i = 0u; i < SC_EMBEDDED_ASSET_COUNT; ++i) {
        const ScEmbeddedAssetMeta *m = &sc_embedded_assets_manifest[i];
        char dst_path[512];
        char tmp_path[544];
        FILE *fp;
        int n;

        if (join_flat_asset_path(asset_dir, m->rel_path, dst_path, sizeof(dst_path)) != 0) {
            return -1;
        }
        n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", dst_path);
        if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
            return -1;
        }
        fp = fopen(tmp_path, "wb");
        if (fp == NULL) {
            return -1;
        }
        if (fwrite(m->data, 1u, m->len, fp) != m->len || fflush(fp) != 0) {
            (void)fclose(fp);
            (void)unlink(tmp_path);
            return -1;
        }
        if (fclose(fp) != 0) {
            (void)unlink(tmp_path);
            return -1;
        }
        if (chmod(tmp_path, 0644) != 0 || rename(tmp_path, dst_path) != 0) {
            (void)unlink(tmp_path);
            return -1;
        }
    }
    return 0;
}
