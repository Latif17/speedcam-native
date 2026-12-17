#ifndef SPEEDCAM_CID_NAV_AUDIO_CHIME_H
#define SPEEDCAM_CID_NAV_AUDIO_CHIME_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SC_NAV_CHIME_DEFAULT_HOST "127.0.0.1"
#define SC_NAV_CHIME_DEFAULT_PORT 4102u
#define SC_NAV_CHIME_DEFAULT_ALSA_DEVICE "navigation"
#define SC_NAV_CHIME_NATIVE_HZ 44100u
#define SC_NAV_CHIME_TARGET_HZ 22050u
#define SC_NAV_CHIME_MAX_FILE_BYTES (512u * 1024u)

typedef int (*ScAlsaPcmOpenFn)(void **pcm, const char *name, int stream, int mode);
typedef int (*ScAlsaPcmNonblockFn)(void *pcm, int nonblock);
typedef int (*ScAlsaPcmSetParamsFn)(
    void *pcm,
    int format,
    int access,
    unsigned int channels,
    unsigned int rate,
    int soft_resample,
    unsigned int latency);
typedef long (*ScAlsaPcmWriteiFn)(void *pcm, const void *buffer, unsigned long size);
typedef int (*ScAlsaPcmRecoverFn)(void *pcm, int err, int silent);
typedef int (*ScAlsaPcmDrainFn)(void *pcm);
typedef int (*ScAlsaPcmDropFn)(void *pcm);
typedef int (*ScAlsaPcmCloseFn)(void *pcm);

typedef struct ScAlsaOps {
    ScAlsaPcmOpenFn pcm_open;
    ScAlsaPcmNonblockFn pcm_nonblock;
    ScAlsaPcmSetParamsFn pcm_set_params;
    ScAlsaPcmWriteiFn pcm_writei;
    ScAlsaPcmRecoverFn pcm_recover;
    ScAlsaPcmDrainFn pcm_drain;
    ScAlsaPcmDropFn pcm_drop;
    ScAlsaPcmCloseFn pcm_close;
} ScAlsaOps;

/* Boxcar 2:1 downsamples mono S16_LE PCM from ~44.1/48 kHz to ~22.05/24 kHz.
 * Returns number of output int16 samples written (in_count / 2). */
size_t sc_nav_chime_decimate_2x(
    const int16_t *in_samples,
    size_t in_count,
    int16_t *out_samples,
    size_t out_cap);

/* Loads native mono S16_LE PCM from s16_path (44100 Hz), falling back to
 * wav_fallback_path (e.g. nav/chime.wav, preserving WAV sample rate).
 * Caller owns *out_buf (free with free()). Returns 0 on success, -1 on failure. */
int sc_nav_chime_load_native_pcm(
    const char *s16_path,
    const char *wav_fallback_path,
    uint8_t **out_buf,
    size_t *out_len,
    uint32_t *out_sample_rate);

/* Resolves ALSA playback symbols via RTLD_DEFAULT or dlopen("libasound.so.2").
 * Returns 0 on success, -1 if unavailable. */
int sc_nav_chime_resolve_alsa_ops(ScAlsaOps *out_ops);

/* Plays mono S16_LE PCM over ALSA using explicit ops table (hardware DSP ducks
 * media when playing on pcm.navigation). Returns 0 on success, -1 on error/busy. */
int sc_nav_chime_play_alsa_with_ops(
    const ScAlsaOps *ops,
    const char *device,
    const uint8_t *pcm,
    size_t len,
    uint32_t sample_rate);

/* Resolves libasound.so.2 ops once and plays mono S16_LE PCM on device.
 * Returns 0 on success, -1 on error/busy. */
int sc_nav_chime_play_alsa(
    const char *device,
    const uint8_t *pcm,
    size_t len,
    uint32_t sample_rate);

/* Loads speed-assist raw .s16 (44100 Hz) and downsamples 2:1 to 22050 Hz S16_LE PCM,
 * falling back to wav_fallback_path (e.g. nav/chime.wav) if s16_path is unavailable.
 * Caller owns *out_buf (free with free()). Returns 0 on success, -1 on failure. */
int sc_nav_chime_load_pcm(
    const char *s16_path,
    const char *wav_fallback_path,
    uint8_t **out_buf,
    size_t *out_len);

/* Streams raw S16_LE PCM over an already-connected stream fd, closing fd when done.
 * Returns 0 on success, -1 on error. */
int sc_nav_chime_send_fd(
    int fd,
    const uint8_t *pcm,
    size_t len,
    int timeout_ms);

/* Streams raw S16_LE PCM over TCP to qtcar-nav-audio (host:port) with bounded
 * non-blocking connect timeout and zero SIGPIPE risk. Closes socket cleanly on EOF.
 * Returns 0 on success, -1 on error. */
int sc_nav_chime_send_tcp(
    const char *host,
    uint16_t port,
    const uint8_t *pcm,
    size_t len,
    int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* SPEEDCAM_CID_NAV_AUDIO_CHIME_H */
