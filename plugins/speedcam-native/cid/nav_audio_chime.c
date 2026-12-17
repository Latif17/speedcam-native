#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "nav_audio_chime.h"

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

size_t sc_nav_chime_decimate_2x(
    const int16_t *in_samples,
    size_t in_count,
    int16_t *out_samples,
    size_t out_cap)
{
    size_t pairs;
    size_t i;

    if (in_samples == NULL || out_samples == NULL || in_count < 2u) {
        return 0u;
    }
    pairs = in_count / 2u;
    if (pairs > out_cap) {
        pairs = out_cap;
    }
    for (i = 0u; i < pairs; ++i) {
        int32_t sum = (int32_t)in_samples[i * 2u] + (int32_t)in_samples[i * 2u + 1u];
        out_samples[i] = (int16_t)(sum / 2);
    }
    return pairs;
}

static int read_bounded_file(const char *path, uint8_t **out_data, size_t *out_len)
{
    int fd;
    uint8_t *buf;
    size_t cap = SC_NAV_CHIME_MAX_FILE_BYTES;
    size_t total = 0u;

    if (path == NULL || path[0] == '\0' || out_data == NULL || out_len == NULL) {
        return -1;
    }
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    buf = (uint8_t *)malloc(cap + 1u);
    if (buf == NULL) {
        close(fd);
        return -1;
    }
    while (total < cap + 1u) {
        ssize_t n = read(fd, buf + total, (cap + 1u) - total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buf);
            close(fd);
            return -1;
        }
        if (n == 0) {
            break;
        }
        total += (size_t)n;
    }
    close(fd);

    if (total == 0u || total > cap) {
        free(buf);
        return -1;
    }
    *out_data = buf;
    *out_len = total;
    return 0;
}

static int decimate_le16_bytes(const uint8_t *raw, size_t raw_len, uint8_t **out_buf, size_t *out_len)
{
    size_t in_samples;
    size_t out_samples;
    int16_t *tmp_in;
    int16_t *tmp_out;
    uint8_t *pcm_out;
    size_t i;

    if (raw == NULL || raw_len < 4u || (raw_len % 2u) != 0u) {
        return -1;
    }
    in_samples = raw_len / 2u;
    out_samples = in_samples / 2u;
    if (out_samples == 0u) {
        return -1;
    }

    tmp_in = (int16_t *)malloc(in_samples * sizeof(int16_t));
    tmp_out = (int16_t *)malloc(out_samples * sizeof(int16_t));
    pcm_out = (uint8_t *)malloc(out_samples * 2u);
    if (tmp_in == NULL || tmp_out == NULL || pcm_out == NULL) {
        free(tmp_in);
        free(tmp_out);
        free(pcm_out);
        return -1;
    }

    for (i = 0u; i < in_samples; ++i) {
        tmp_in[i] = (int16_t)read_le16(raw + i * 2u);
    }
    out_samples = sc_nav_chime_decimate_2x(tmp_in, in_samples, tmp_out, out_samples);
    for (i = 0u; i < out_samples; ++i) {
        uint16_t u = (uint16_t)tmp_out[i];
        pcm_out[i * 2u] = (uint8_t)(u & 0xFFu);
        pcm_out[i * 2u + 1u] = (uint8_t)((u >> 8) & 0xFFu);
    }

    free(tmp_in);
    free(tmp_out);
    if (out_samples == 0u) {
        free(pcm_out);
        return -1;
    }
    *out_buf = pcm_out;
    *out_len = out_samples * 2u;
    return 0;
}

static int load_wav_pcm_common(
    const char *wav_path,
    bool decimate_high_rate,
    uint8_t **out_buf,
    size_t *out_len,
    uint32_t *out_sample_rate)
{
    uint8_t *raw = NULL;
    size_t raw_len = 0u;
    size_t pos = 12u;
    bool have_fmt = false;
    uint16_t channels = 0u;
    uint32_t sample_rate = 0u;
    uint16_t bits = 0u;
    const uint8_t *data_ptr = NULL;
    uint32_t data_sz = 0u;

    if (read_bounded_file(wav_path, &raw, &raw_len) != 0) {
        return -1;
    }
    if (raw_len < 44u ||
        memcmp(raw, "RIFF", 4) != 0 ||
        memcmp(raw + 8, "WAVE", 4) != 0) {
        free(raw);
        return -1;
    }

    while (pos + 8u <= raw_len) {
        const uint8_t *hdr = raw + pos;
        uint32_t chunk_sz = read_le32(hdr + 4);
        size_t payload_off = pos + 8u;
        size_t next_off;

        if ((size_t)chunk_sz > raw_len - payload_off) {
            break;
        }
        if (memcmp(hdr, "fmt ", 4) == 0 && chunk_sz >= 16u) {
            uint16_t fmt_tag = read_le16(raw + payload_off);
            channels = read_le16(raw + payload_off + 2u);
            sample_rate = read_le32(raw + payload_off + 4u);
            bits = read_le16(raw + payload_off + 14u);
            if (fmt_tag == 1u && channels == 1u && bits == 16u) {
                have_fmt = true;
            }
        } else if (memcmp(hdr, "data", 4) == 0) {
            data_ptr = raw + payload_off;
            data_sz = chunk_sz;
            break;
        }
        next_off = payload_off + (size_t)chunk_sz + ((size_t)chunk_sz & 1u);
        if (next_off <= pos) {
            break;
        }
        pos = next_off;
    }

    if (!have_fmt || data_ptr == NULL || data_sz < 4u || (data_sz % 2u) != 0u) {
        free(raw);
        return -1;
    }

    if (decimate_high_rate && sample_rate >= 40000u) {
        int rc = decimate_le16_bytes(data_ptr, (size_t)data_sz, out_buf, out_len);
        free(raw);
        if (rc == 0 && out_sample_rate != NULL) {
            *out_sample_rate = sample_rate / 2u;
        }
        return rc;
    }
    if (sample_rate < 16000u || sample_rate > 48000u) {
        free(raw);
        return -1;
    }
    if (!decimate_high_rate && sample_rate < 16000u) {
        free(raw);
        return -1;
    }
    if (decimate_high_rate && sample_rate > 26000u) {
        free(raw);
        return -1;
    }

    {
        uint8_t *pcm_out = (uint8_t *)malloc((size_t)data_sz);
        if (pcm_out == NULL) {
            free(raw);
            return -1;
        }
        memcpy(pcm_out, data_ptr, (size_t)data_sz);
        free(raw);
        *out_buf = pcm_out;
        *out_len = (size_t)data_sz;
        if (out_sample_rate != NULL) {
            *out_sample_rate = sample_rate;
        }
        return 0;
    }
}

int sc_nav_chime_load_native_pcm(
    const char *s16_path,
    const char *wav_fallback_path,
    uint8_t **out_buf,
    size_t *out_len,
    uint32_t *out_sample_rate)
{
    uint8_t *raw = NULL;
    size_t raw_len = 0u;

    if (out_buf == NULL || out_len == NULL || out_sample_rate == NULL) {
        return -1;
    }
    *out_buf = NULL;
    *out_len = 0u;
    *out_sample_rate = 0u;

    if (s16_path != NULL && read_bounded_file(s16_path, &raw, &raw_len) == 0) {
        if (raw_len >= 4u && (raw_len % 2u) == 0u) {
            *out_buf = raw;
            *out_len = raw_len;
            *out_sample_rate = SC_NAV_CHIME_NATIVE_HZ;
            return 0;
        }
        free(raw);
    }

    if (wav_fallback_path != NULL &&
        load_wav_pcm_common(wav_fallback_path, false, out_buf, out_len, out_sample_rate) == 0) {
        return 0;
    }

    return -1;
}

static void *resolve_alsa_sym(void *dl_handle, const char *sym_name)
{
    void *sym = dlsym(RTLD_DEFAULT, sym_name);
    if (sym == NULL && dl_handle != NULL) {
        sym = dlsym(dl_handle, sym_name);
    }
    return sym;
}

int sc_nav_chime_resolve_alsa_ops(ScAlsaOps *out_ops)
{
    static void *s_dl_alsa = NULL;
    void *sym = NULL;

    if (out_ops == NULL) {
        return -1;
    }
    memset(out_ops, 0, sizeof(*out_ops));

    if (dlsym(RTLD_DEFAULT, "snd_pcm_open") == NULL && s_dl_alsa == NULL) {
        s_dl_alsa = dlopen("libasound.so.2", RTLD_LAZY | RTLD_LOCAL);
    }

    sym = resolve_alsa_sym(s_dl_alsa, "snd_pcm_open");
    memcpy(&out_ops->pcm_open, &sym, sizeof(out_ops->pcm_open));
    sym = resolve_alsa_sym(s_dl_alsa, "snd_pcm_nonblock");
    memcpy(&out_ops->pcm_nonblock, &sym, sizeof(out_ops->pcm_nonblock));
    sym = resolve_alsa_sym(s_dl_alsa, "snd_pcm_set_params");
    memcpy(&out_ops->pcm_set_params, &sym, sizeof(out_ops->pcm_set_params));
    sym = resolve_alsa_sym(s_dl_alsa, "snd_pcm_writei");
    memcpy(&out_ops->pcm_writei, &sym, sizeof(out_ops->pcm_writei));
    sym = resolve_alsa_sym(s_dl_alsa, "snd_pcm_recover");
    memcpy(&out_ops->pcm_recover, &sym, sizeof(out_ops->pcm_recover));
    sym = resolve_alsa_sym(s_dl_alsa, "snd_pcm_drain");
    memcpy(&out_ops->pcm_drain, &sym, sizeof(out_ops->pcm_drain));
    sym = resolve_alsa_sym(s_dl_alsa, "snd_pcm_drop");
    memcpy(&out_ops->pcm_drop, &sym, sizeof(out_ops->pcm_drop));
    sym = resolve_alsa_sym(s_dl_alsa, "snd_pcm_close");
    memcpy(&out_ops->pcm_close, &sym, sizeof(out_ops->pcm_close));

    if (out_ops->pcm_open == NULL ||
        out_ops->pcm_nonblock == NULL ||
        out_ops->pcm_set_params == NULL ||
        out_ops->pcm_writei == NULL ||
        out_ops->pcm_recover == NULL ||
        out_ops->pcm_drain == NULL ||
        out_ops->pcm_drop == NULL ||
        out_ops->pcm_close == NULL) {
        memset(out_ops, 0, sizeof(*out_ops));
        return -1;
    }
    return 0;
}

static void sleep_ms_bounded(unsigned int ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    (void)nanosleep(&ts, NULL);
}

int sc_nav_chime_play_alsa_with_ops(
    const ScAlsaOps *ops,
    const char *device,
    const uint8_t *pcm,
    size_t len,
    uint32_t sample_rate)
{
    enum {
        SC_SND_PCM_STREAM_PLAYBACK = 0,
        SC_SND_PCM_NONBLOCK = 1,
        SC_SND_PCM_FORMAT_S16_LE = 2,
        SC_SND_PCM_ACCESS_RW_INTERLEAVED = 3,
        SC_ALSA_LATENCY_US = 50000,
        SC_ALSA_MAX_CHUNK_FRAMES = 2048,
        SC_ALSA_MAX_RECOVER = 8,
        SC_ALSA_MAX_ZERO = 8,
        SC_ALSA_MAX_EAGAIN = 64
    };
    void *handle = NULL;
    size_t total_frames;
    size_t offset = 0u;
    int recover_cnt = 0;
    int zero_cnt = 0;
    int eagain_cnt = 0;

    if (ops == NULL ||
        ops->pcm_open == NULL ||
        ops->pcm_nonblock == NULL ||
        ops->pcm_set_params == NULL ||
        ops->pcm_writei == NULL ||
        ops->pcm_recover == NULL ||
        ops->pcm_drain == NULL ||
        ops->pcm_drop == NULL ||
        ops->pcm_close == NULL ||
        device == NULL || device[0] == '\0' ||
        pcm == NULL || len < 2u || (len % 2u) != 0u ||
        sample_rate < 8000u || sample_rate > 96000u) {
        return -1;
    }

    if (ops->pcm_open(&handle, device, SC_SND_PCM_STREAM_PLAYBACK, SC_SND_PCM_NONBLOCK) < 0 ||
        handle == NULL) {
        return -1;
    }
    if (ops->pcm_nonblock(handle, 0) < 0) {
        (void)ops->pcm_close(handle);
        return -1;
    }
    if (ops->pcm_set_params(
            handle,
            SC_SND_PCM_FORMAT_S16_LE,
            SC_SND_PCM_ACCESS_RW_INTERLEAVED,
            1u,
            (unsigned int)sample_rate,
            1,
            (unsigned int)SC_ALSA_LATENCY_US) < 0) {
        (void)ops->pcm_close(handle);
        return -1;
    }

    total_frames = len / 2u;
    while (offset < total_frames) {
        size_t rem = total_frames - offset;
        size_t chunk = (rem > (size_t)SC_ALSA_MAX_CHUNK_FRAMES)
                           ? (size_t)SC_ALSA_MAX_CHUNK_FRAMES
                           : rem;
        long n = ops->pcm_writei(handle, pcm + offset * 2u, (unsigned long)chunk);
        if (n == (long)(-EAGAIN)) {
            if (++eagain_cnt > SC_ALSA_MAX_EAGAIN) {
                (void)ops->pcm_drop(handle);
                (void)ops->pcm_close(handle);
                return -1;
            }
            sleep_ms_bounded(5u);
            continue;
        }
        if (n < 0) {
            if (++recover_cnt > SC_ALSA_MAX_RECOVER ||
                ops->pcm_recover(handle, (int)n, 1) < 0) {
                (void)ops->pcm_drop(handle);
                (void)ops->pcm_close(handle);
                return -1;
            }
            eagain_cnt = 0;
            continue;
        }
        if (n == 0) {
            if (++zero_cnt > SC_ALSA_MAX_ZERO) {
                (void)ops->pcm_drop(handle);
                (void)ops->pcm_close(handle);
                return -1;
            }
            sleep_ms_bounded(2u);
            continue;
        }
        if ((size_t)n > chunk) {
            (void)ops->pcm_drop(handle);
            (void)ops->pcm_close(handle);
            return -1;
        }
        offset += (size_t)n;
        eagain_cnt = 0;
        zero_cnt = 0;
    }

    (void)ops->pcm_drain(handle);
    (void)ops->pcm_close(handle);
    return 0;
}

int sc_nav_chime_play_alsa(
    const char *device,
    const uint8_t *pcm,
    size_t len,
    uint32_t sample_rate)
{
    static pthread_mutex_t s_alsa_mtx = PTHREAD_MUTEX_INITIALIZER;
    static bool s_ops_ready = false;
    static ScAlsaOps s_ops;
    ScAlsaOps local_ops;

    pthread_mutex_lock(&s_alsa_mtx);
    if (!s_ops_ready) {
        if (sc_nav_chime_resolve_alsa_ops(&s_ops) == 0) {
            s_ops_ready = true;
        }
    }
    local_ops = s_ops;
    if (!s_ops_ready) {
        pthread_mutex_unlock(&s_alsa_mtx);
        return -1;
    }
    pthread_mutex_unlock(&s_alsa_mtx);

    return sc_nav_chime_play_alsa_with_ops(&local_ops, device, pcm, len, sample_rate);
}

int sc_nav_chime_load_pcm(
    const char *s16_path,
    const char *wav_fallback_path,
    uint8_t **out_buf,
    size_t *out_len)
{
    uint8_t *raw = NULL;
    size_t raw_len = 0u;

    if (out_buf == NULL || out_len == NULL) {
        return -1;
    }
    *out_buf = NULL;
    *out_len = 0u;

    if (s16_path != NULL && read_bounded_file(s16_path, &raw, &raw_len) == 0) {
        int rc = decimate_le16_bytes(raw, raw_len, out_buf, out_len);
        free(raw);
        if (rc == 0) {
            return 0;
        }
    }

    if (wav_fallback_path != NULL &&
        load_wav_pcm_common(wav_fallback_path, true, out_buf, out_len, NULL) == 0) {
        return 0;
    }

    return -1;
}

int sc_nav_chime_send_fd(
    int fd,
    const uint8_t *pcm,
    size_t len,
    int timeout_ms)
{
    size_t sent = 0u;
    struct timeval tv;

    if (fd < 0 || pcm == NULL || len == 0u) {
        if (fd >= 0) {
            close(fd);
        }
        return -1;
    }
    if (timeout_ms <= 0) {
        timeout_ms = 200;
    }

    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    {
        int one = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
#endif

    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (suseconds_t)((timeout_ms % 1000) * 1000);
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    while (sent < len) {
#ifdef MSG_NOSIGNAL
        int send_flags = MSG_NOSIGNAL;
#else
        int send_flags = 0;
#endif
        ssize_t n = send(fd, pcm + sent, len - sent, send_flags);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return -1;
        }
        if (n == 0) {
            close(fd);
            return -1;
        }
        sent += (size_t)n;
    }

    close(fd);
    return 0;
}

int sc_nav_chime_send_tcp(
    const char *host,
    uint16_t port,
    const uint8_t *pcm,
    size_t len,
    int timeout_ms)
{
    int fd = -1;
    struct sockaddr_in addr;
    int flags;
    int rc;

    if (host == NULL || port == 0u || pcm == NULL || len == 0u) {
        return -1;
    }
    if (timeout_ms <= 0) {
        timeout_ms = 200;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        return -1;
    }

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);

    flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        return -1;
    }

    rc = connect(fd, (const struct sockaddr *)&addr, sizeof(addr));
    if (rc < 0) {
        struct pollfd pfd;
        int so_err = 0;
        socklen_t so_len = sizeof(so_err);
        if (errno != EINPROGRESS) {
            int saved = errno;
            close(fd);
            errno = saved;
            return -1;
        }
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        rc = poll(&pfd, 1, timeout_ms);
        if (rc <= 0 ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0 ||
            so_err != 0) {
            int saved = (so_err != 0) ? so_err : errno;
            close(fd);
            errno = saved;
            return -1;
        }
    }

    if (fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0) {
        close(fd);
        return -1;
    }

    return sc_nav_chime_send_fd(fd, pcm, len, timeout_ms);
}
