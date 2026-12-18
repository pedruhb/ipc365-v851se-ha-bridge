#include "ipc365_common.h"

#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * audio_out.c — Native camera speaker driver via dlopen("/usr/lib/libasound.so.2")
 * Uses ALSA PlaybackRateDmix (16 kHz, S16_LE, mono) configured in /etc/asound.conf
 * so audio plays cleanly alongside zrt_app without blocking the speaker device.
 */

typedef struct _snd_pcm snd_pcm_t;
typedef int   (*fn_pcm_open_t)(snd_pcm_t **, const char *, int, int);
typedef int   (*fn_pcm_close_t)(snd_pcm_t *);
typedef int   (*fn_pcm_set_params_t)(snd_pcm_t *, int, int, unsigned int, unsigned int, int, unsigned int);
typedef long  (*fn_pcm_writei_t)(snd_pcm_t *, const void *, unsigned long);
typedef int   (*fn_pcm_prepare_t)(snd_pcm_t *);
typedef int   (*fn_pcm_drain_t)(snd_pcm_t *);
typedef int   (*fn_pcm_recover_t)(snd_pcm_t *, int, int);

static void *g_alsa_lib = NULL;
static fn_pcm_open_t       p_pcm_open = NULL;
static fn_pcm_close_t      p_pcm_close = NULL;
static fn_pcm_set_params_t p_pcm_set_params = NULL;
static fn_pcm_writei_t     p_pcm_writei = NULL;
static fn_pcm_prepare_t    p_pcm_prepare = NULL;
static fn_pcm_drain_t      p_pcm_drain = NULL;
static fn_pcm_recover_t    p_pcm_recover = NULL;

static pthread_mutex_t g_audio_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_siren_active = 0;
static volatile uint64_t g_siren_until_us = 0;
static pthread_t g_siren_thread;

static int alsa_load(void) {
    if (g_alsa_lib) return (p_pcm_open && p_pcm_writei && p_pcm_set_params) ? 0 : -1;
    g_alsa_lib = dlopen("/usr/lib/libasound.so.2", RTLD_LAZY);
    if (!g_alsa_lib) g_alsa_lib = dlopen("libasound.so.2", RTLD_LAZY);
    if (!g_alsa_lib) {
        cfw_log("[AUDIO] dlopen libasound.so.2 failed: %s", dlerror());
        return -1;
    }
    p_pcm_open       = (fn_pcm_open_t)dlsym(g_alsa_lib, "snd_pcm_open");
    p_pcm_close      = (fn_pcm_close_t)dlsym(g_alsa_lib, "snd_pcm_close");
    p_pcm_set_params = (fn_pcm_set_params_t)dlsym(g_alsa_lib, "snd_pcm_set_params");
    p_pcm_writei     = (fn_pcm_writei_t)dlsym(g_alsa_lib, "snd_pcm_writei");
    p_pcm_prepare    = (fn_pcm_prepare_t)dlsym(g_alsa_lib, "snd_pcm_prepare");
    p_pcm_drain      = (fn_pcm_drain_t)dlsym(g_alsa_lib, "snd_pcm_drain");
    p_pcm_recover    = (fn_pcm_recover_t)dlsym(g_alsa_lib, "snd_pcm_recover");
    return (p_pcm_open && p_pcm_writei && p_pcm_set_params && p_pcm_close) ? 0 : -1;
}

static snd_pcm_t *alsa_open_speaker(unsigned int rate) {
    if (alsa_load() != 0) return NULL;
    snd_pcm_t *pcm = NULL;
    /* Try dmix first (shares speaker safely with zrt_app), fallback to default/hw:0,0 */
    const char *devs[3] = { "PlaybackRateDmix", "default", "hw:0,0" };
    for (int i = 0; i < 3; i++) {
        if (p_pcm_open(&pcm, devs[i], 0 /* SND_PCM_STREAM_PLAYBACK */, 0) == 0) {
            /* format 2 = SND_PCM_FORMAT_S16_LE, access 3 = SND_PCM_ACCESS_RW_INTERLEAVED */
            if (p_pcm_set_params(pcm, 2, 3, 1, rate, 1, 200000) == 0) {
                return pcm;
            }
            p_pcm_close(pcm);
            pcm = NULL;
        }
    }
    return NULL;
}

static void alsa_write_samples(snd_pcm_t *pcm, const int16_t *samples, size_t nframes) {
    int vol = g_cfg.speaker_volume;
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    int16_t scaled[1024];
    size_t pos = 0;
    while (pos < nframes && g_running) {
        size_t chunk = (nframes - pos > 1024) ? 1024 : (nframes - pos);
        const int16_t *src = samples + pos;
        if (vol != 100) {
            for (size_t i = 0; i < chunk; i++) {
                scaled[i] = (int16_t)(((int32_t)src[i] * vol) / 100);
            }
            src = scaled;
        }
        size_t off = 0;
        while (off < chunk && g_running) {
            long w = p_pcm_writei(pcm, src + off, (unsigned long)(chunk - off));
            if (w < 0) {
                if (p_pcm_recover) p_pcm_recover(pcm, (int)w, 1);
                else if (p_pcm_prepare) p_pcm_prepare(pcm);
                else return;
            } else {
                off += (size_t)w;
            }
        }
        pos += chunk;
    }
}

/* Standard ITU-T G.711 A-law byte -> signed 16-bit PCM */
static int16_t alaw_to_pcm16(uint8_t a) {
    a ^= 0x55;
    int t = (a & 0x0F) << 4;
    int seg = (a & 0x70) >> 4;
    if (seg == 0) t += 8;
    else if (seg == 1) t += 0x108;
    else t = (t + 0x108) << (seg - 1);
    return (int16_t)((a & 0x80) ? t : -t);
}

int audio_play_builtin(const char *name) {
    if (!name || !name[0]) return -1;
    const char *path = NULL;
    if (strcmp(name, "dingdong") == 0) path = "/usr/bin/VoiceGeneral/dingdong.g711a";
    else if (strcmp(name, "alarm") == 0 || strcmp(name, "motion") == 0) path = "/usr/bin/VoiceGeneral/motion.g711a";
    else if (strcmp(name, "smoke") == 0) path = "/usr/bin/VoiceGeneral/smoke.g711a";
    else if (strcmp(name, "call") == 0) path = "/usr/bin/VoiceGeneral/call.g711a";
    else return -1;

    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;

    pthread_mutex_lock(&g_audio_lock);
    snd_pcm_t *pcm = alsa_open_speaker(16000);
    if (!pcm) {
        fclose(fp);
        pthread_mutex_unlock(&g_audio_lock);
        return -1;
    }

    uint8_t in[512];
    int16_t out[1024]; /* 8kHz -> 16kHz 2x linear upsample */
    size_t n;
    int16_t prev = 0;
    while ((n = fread(in, 1, sizeof(in), fp)) > 0 && g_running) {
        for (size_t i = 0; i < n; i++) {
            int16_t cur = alaw_to_pcm16(in[i]);
            out[i * 2]     = (int16_t)((prev + cur) / 2);
            out[i * 2 + 1] = cur;
            prev = cur;
        }
        alsa_write_samples(pcm, out, n * 2);
    }
    if (p_pcm_drain) p_pcm_drain(pcm);
    p_pcm_close(pcm);
    fclose(fp);
    pthread_mutex_unlock(&g_audio_lock);
    cfw_log("[AUDIO] Played builtin sound: %s", name);
    return 0;
}

int audio_play_wav_bytes(const uint8_t *data, size_t len) {
    if (!data || len < 44) return -1;
    unsigned int rate = 16000;
    int channels = 1;
    size_t data_off = 0, data_len = len;

    /* Parse standard RIFF/WAVE header if present */
    if (memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WAVE", 4) == 0) {
        size_t pos = 12;
        while (pos + 8 <= len) {
            uint32_t csz = (uint32_t)data[pos+4] | ((uint32_t)data[pos+5] << 8) |
                           ((uint32_t)data[pos+6] << 16) | ((uint32_t)data[pos+7] << 24);
            if (memcmp(data + pos, "fmt ", 4) == 0 && pos + 24 <= len) {
                channels = data[pos+10] | (data[pos+11] << 8);
                rate = (unsigned int)data[pos+12] | ((unsigned int)data[pos+13] << 8) |
                       ((unsigned int)data[pos+14] << 16) | ((unsigned int)data[pos+15] << 24);
            } else if (memcmp(data + pos, "data", 4) == 0) {
                data_off = pos + 8;
                data_len = (data_off + csz <= len) ? csz : (len - data_off);
                break;
            }
            pos += 8 + csz + (csz & 1);
        }
    }
    if (rate < 8000 || rate > 48000) rate = 16000;
    if (channels < 1 || channels > 2) channels = 1;
    if (data_off >= len || data_len < 2) return -1;

    pthread_mutex_lock(&g_audio_lock);
    snd_pcm_t *pcm = alsa_open_speaker(rate);
    if (!pcm) {
        pthread_mutex_unlock(&g_audio_lock);
        return -1;
    }

    const int16_t *src = (const int16_t *)(data + data_off);
    size_t nframes = data_len / (size_t)(2 * channels);
    if (channels == 1) {
        alsa_write_samples(pcm, src, nframes);
    } else {
        int16_t mono[1024];
        size_t done = 0;
        while (done < nframes && g_running) {
            size_t chunk = (nframes - done > 1024) ? 1024 : (nframes - done);
            for (size_t i = 0; i < chunk; i++) {
                int32_t l = src[(done + i) * 2];
                int32_t r = src[(done + i) * 2 + 1];
                mono[i] = (int16_t)((l + r) / 2);
            }
            alsa_write_samples(pcm, mono, chunk);
            done += chunk;
        }
    }
    if (p_pcm_drain) p_pcm_drain(pcm);
    p_pcm_close(pcm);
    pthread_mutex_unlock(&g_audio_lock);
    cfw_log("[AUDIO] Played WAV/PCM (%u Hz, %d ch, %zu frames)", rate, channels, nframes);
    return 0;
}

static void *siren_worker(void *arg) {
    (void)arg;
    const unsigned int rate = 16000;
    int16_t buf[1600]; /* 100ms chunk */
    double phase = 0.0;
    double sweep = 0.0;

    while (g_running) {
        if (!g_siren_active) {
            usleep(150000);
            continue;
        }
        pthread_mutex_lock(&g_audio_lock);
        snd_pcm_t *pcm = alsa_open_speaker(rate);
        if (!pcm) {
            g_siren_active = 0;
            pthread_mutex_unlock(&g_audio_lock);
            usleep(500000);
            continue;
        }
        cfw_log("[AUDIO] Siren started");
        while (g_running && g_siren_active) {
            if (g_siren_until_us > 0 && monotonic_us() >= g_siren_until_us) {
                g_siren_active = 0;
                break;
            }
            for (int i = 0; i < 1600; i++) {
                /* Loud European/security sweep 850 Hz <-> 1850 Hz every 0.8s */
                double freq = 1350.0 + 500.0 * sin(sweep);
                sweep += (2.0 * 3.14159265 / (rate * 0.8));
                phase += (2.0 * 3.14159265 * freq) / (double)rate;
                if (phase > 6.2831853) phase -= 6.2831853;
                double s = sin(phase) + 0.25 * sin(phase * 3.0); /* harmonic punch */
                if (s > 1.0) s = 1.0;
                if (s < -1.0) s = -1.0;
                buf[i] = (int16_t)(s * 28000.0);
            }
            alsa_write_samples(pcm, buf, 1600);
        }
        if (p_pcm_drain) p_pcm_drain(pcm);
        p_pcm_close(pcm);
        pthread_mutex_unlock(&g_audio_lock);
        cfw_log("[AUDIO] Siren stopped");
        mqtt_publish_state_now();
    }
    return NULL;
}

void audio_init(void) {
    pthread_create(&g_siren_thread, NULL, siren_worker, NULL);
}

int audio_siren_set(int on, int duration_s) {
    if (on) {
        if (duration_s <= 0) duration_s = 15;
        if (duration_s > 120) duration_s = 120;
        g_siren_until_us = monotonic_us() + (uint64_t)duration_s * 1000000ULL;
        g_siren_active = 1;
    } else {
        g_siren_active = 0;
        g_siren_until_us = 0;
    }
    mqtt_publish_state_now();
    return 0;
}

int audio_siren_is_active(void) {
    return g_siren_active ? 1 : 0;
}
