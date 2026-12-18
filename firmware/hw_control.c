#include "ipc365_common.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netdb.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int read_int_file(const char *path, int def_val);

#define PWM_BASE "/sys/class/pwm/pwmchip0/pwm9"
#define PWM_PERIOD_DEFAULT 50000
#define SPI_DEV "/dev/spidev3.0"
#define SPI_SPEED_HZ 500000U

/* Linux 4.9 spidev ABI (exact 32-byte layout & ioctls verified in stock zrt_app) */
#ifndef SPI_MODE_0
#define SPI_MODE_0 0
#endif
#define CFW_SPI_IOC_WR_MODE          0x40016b01U
#define CFW_SPI_IOC_WR_BITS_PER_WORD 0x40016b03U
#define CFW_SPI_IOC_WR_MAX_SPEED_HZ  0x40046b04U
#define CFW_SPI_IOC_MESSAGE_1        0x40206b00U

typedef struct {
    uint64_t tx_buf;
    uint64_t rx_buf;
    uint32_t len;
    uint32_t speed_hz;
    uint16_t delay_usecs;
    uint8_t  bits_per_word;
    uint8_t  cs_change;
    uint8_t  tx_nbits;
    uint8_t  rx_nbits;
    uint16_t pad;
} cfw_spi_transfer_t;

static pthread_mutex_t g_spi_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_spi_inited = 0;
static pthread_mutex_t g_hist_lock = PTHREAD_MUTEX_INITIALIZER;
static hist_sample_t g_hist[HISTORY_LEN];
static int g_hist_head = 0;
static int g_hist_count = 0;
static pthread_t g_hw_thread;
static volatile uint64_t g_ptz_stop_at_us = 0;
static volatile int g_ptz_moving = 0;

/* Hardware-tracked PTZ position, calibration & named presets */
static int g_ptz_pan = 0;            /* exact electrical_cycles * 4 */
static int g_ptz_tilt = 0;           /* exact electrical_cycles * 4 */
static int g_ptz_calibrated = 0;     /* 1 after physical end-stop homing */
static volatile uint32_t g_goto_gen = 0;
static volatile int g_ptz_busy_goto = 0;
static int g_run_active = 0;         /* 1 = TMI8150B counter has uncommitted cycles */
static int g_run_is_vert = 0;        /* 1 = tilt (CH12), 0 = pan (CH34) */
static int g_run_rev = 0;            /* 1 = down/left (counter decrements from 8192) */
static int g_run_req_cyc = 0;        /* requested electrical cycles */
static int g_run_track_pos = 1;      /* 1 = commit cycles to g_ptz_pan/tilt; 0 = calibration sweep */
static ptz_preset_t g_presets[MAX_PTZ_PRESETS];

/* Forward declarations for TMI8150B SPI low-level engine */
static int ptz_stop_and_commit_locked(int save_disk);
static int ptz_start_hw_run_locked(int is_vert, int rev, int cycles, int speed, int track_pos, uint64_t *dur_us_out);
static int ptz_read_live_exec_cyc_locked(void);

/* Real-time per-lens H.264 bitrate spike motion detector */
static pthread_mutex_t g_mot_lock = PTHREAD_MUTEX_INITIALIZER;
static double g_pframe_base[NUM_VIDEO_CHANNELS] = { 0, 0, 0 };
static int g_pframe_spikes[NUM_VIDEO_CHANNELS] = { 0, 0, 0 };
static volatile int g_motion_active = 0;
static volatile int g_motion_lens = 0;
static volatile uint32_t g_motion_count = 0;
static volatile uint64_t g_motion_until_us = 0;
static volatile uint64_t g_motion_cooldown_until_us = 0;
static volatile uint64_t g_floodlight_off_at_us = 0;
static volatile int g_led_target_pct = -1; /* -1 = not overridden yet; 0..100 = enforce against zrt_app */
static char g_last_motion_str[128] = "nenhum";

static void ptz_state_save_locked(void) {
    /* Write directly + fsync (allwin_fuse on /media does not support rename() over existing files) */
    FILE *fp = fopen(PTZ_STATE_PATH, "w");
    if (!fp) return;
    fprintf(fp, "{\"pan\":%d,\"tilt\":%d,\"calibrated\":%d}\n",
            g_ptz_pan, g_ptz_tilt, g_ptz_calibrated);
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
}

static void ptz_state_load(void) {
    FILE *fp = fopen(PTZ_STATE_PATH, "r");
    if (!fp) return;
    char buf[256];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    pthread_mutex_lock(&g_spi_lock);
    const char *p = strstr(buf, "\"pan\":");
    if (p) g_ptz_pan = atoi(p + 6);
    p = strstr(buf, "\"tilt\":");
    if (p) g_ptz_tilt = atoi(p + 7);
    p = strstr(buf, "\"calibrated\":");
    if (p) g_ptz_calibrated = atoi(p + 13) ? 1 : 0;
    pthread_mutex_unlock(&g_spi_lock);
}

static void presets_save(void) {
    FILE *fp = fopen(PRESETS_PATH, "w");
    if (!fp) return;
    fprintf(fp, "[\n");
    for (int i = 0; i < MAX_PTZ_PRESETS; i++) {
        fprintf(fp, "  {\"used\":%d,\"name\":\"%s\",\"pan\":%d,\"tilt\":%d}%s\n",
                g_presets[i].used, g_presets[i].name, g_presets[i].pan, g_presets[i].tilt,
                (i + 1 < MAX_PTZ_PRESETS) ? "," : "");
    }
    fprintf(fp, "]\n");
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
}

static void presets_load(void) {
    memset(g_presets, 0, sizeof(g_presets));
    FILE *fp = fopen(PRESETS_PATH, "r");
    if (!fp) return;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    const char *p = buf;
    for (int i = 0; i < MAX_PTZ_PRESETS; i++) {
        p = strchr(p, '{');
        if (!p) break;
        const char *end = strchr(p, '}');
        if (!end) break;
        int used = 0, pan = 0, tilt = 0;
        char name[32] = "";
        const char *u = strstr(p, "\"used\":");
        if (u && u < end) used = atoi(u + 7);
        const char *pa = strstr(p, "\"pan\":");
        if (pa && pa < end) pan = atoi(pa + 6);
        const char *ti = strstr(p, "\"tilt\":");
        if (ti && ti < end) tilt = atoi(ti + 7);
        const char *nm = strstr(p, "\"name\":\"");
        if (nm && nm < end) {
            nm += 8;
            size_t k = 0;
            while (nm < end && *nm != '"' && k + 1 < sizeof(name)) name[k++] = *nm++;
            name[k] = '\0';
        }
        g_presets[i].used = used ? 1 : 0;
        snprintf(g_presets[i].name, sizeof(g_presets[i].name), "%s", name);
        g_presets[i].pan = pan;
        g_presets[i].tilt = tilt;
        p = end + 1;
    }
}

void hw_ptz_set_home(void) {
    pthread_mutex_lock(&g_spi_lock);
    if (g_run_active) ptz_stop_and_commit_locked(0);
    g_ptz_pan = 0;
    g_ptz_tilt = 0;
    ptz_state_save_locked();
    pthread_mutex_unlock(&g_spi_lock);
}

void hw_ptz_get_position(int *pan, int *tilt, int *moving, int *calibrated) {
    pthread_mutex_lock(&g_spi_lock);
    int cur_pan = g_ptz_pan;
    int cur_tilt = g_ptz_tilt;
    if (g_run_active && g_run_track_pos) {
        int exec_cyc = ptz_read_live_exec_cyc_locked();
        if (exec_cyc > 0) {
            int delta = exec_cyc * 4 * (g_run_rev ? -1 : 1);
            if (g_run_is_vert) cur_tilt += delta;
            else cur_pan += delta;
        }
    }
    if (pan) *pan = cur_pan;
    if (tilt) *tilt = cur_tilt;
    if (moving) *moving = (g_ptz_moving || g_ptz_busy_goto) ? 1 : 0;
    if (calibrated) *calibrated = g_ptz_calibrated;
    pthread_mutex_unlock(&g_spi_lock);
}

int hw_ptz_get_presets(ptz_preset_t *out, int max_out) {
    if (!out || max_out <= 0) return 0;
    int n = max_out < MAX_PTZ_PRESETS ? max_out : MAX_PTZ_PRESETS;
    pthread_mutex_lock(&g_spi_lock);
    memcpy(out, g_presets, (size_t)n * sizeof(ptz_preset_t));
    pthread_mutex_unlock(&g_spi_lock);
    return n;
}

int hw_ptz_preset_find_by_name(const char *name) {
    if (!name || !name[0]) return -1;
    int found = -1;
    pthread_mutex_lock(&g_spi_lock);
    for (int i = 0; i < MAX_PTZ_PRESETS; i++) {
        if (g_presets[i].used && strcasecmp(g_presets[i].name, name) == 0) {
            found = i;
            break;
        }
    }
    pthread_mutex_unlock(&g_spi_lock);
    return found;
}

int hw_ptz_preset_save_ex(int slot, const char *name, int use_custom, int pan, int tilt) {
    char clean[32];
    snprintf(clean, sizeof(clean), "%.30s", (name && name[0]) ? name : "Preset");
    /* Strip quotes/control chars for clean JSON */
    for (size_t i = 0; clean[i]; i++) {
        if (clean[i] == '"' || clean[i] == '\\' || (unsigned char)clean[i] < 0x20) clean[i] = '_';
    }

    pthread_mutex_lock(&g_spi_lock);
    /* Commit any in-flight hardware steps before snapshotting current position */
    if (!use_custom && g_run_active && !g_ptz_busy_goto) {
        ptz_stop_and_commit_locked(1);
    }
    if (slot < 0) {
        /* Reuse existing slot with same name, else first free slot */
        for (int i = 0; i < MAX_PTZ_PRESETS; i++) {
            if (g_presets[i].used && strcasecmp(g_presets[i].name, clean) == 0) { slot = i; break; }
        }
        if (slot < 0) {
            for (int i = 0; i < MAX_PTZ_PRESETS; i++) {
                if (!g_presets[i].used) { slot = i; break; }
            }
        }
    }
    if (slot < 0 || slot >= MAX_PTZ_PRESETS) {
        pthread_mutex_unlock(&g_spi_lock);
        return -1;
    }
    g_presets[slot].used = 1;
    snprintf(g_presets[slot].name, sizeof(g_presets[slot].name), "%s", clean);
    g_presets[slot].pan = use_custom ? pan : g_ptz_pan;
    g_presets[slot].tilt = use_custom ? tilt : g_ptz_tilt;
    presets_save();
    pthread_mutex_unlock(&g_spi_lock);
    cfw_log("[PTZ] Preset #%d '%s' saved (pan=%d tilt=%d)", slot, clean, g_presets[slot].pan, g_presets[slot].tilt);
    return slot;
}

int hw_ptz_preset_save(int slot, const char *name) {
    return hw_ptz_preset_save_ex(slot, name, 0, 0, 0) >= 0 ? 0 : -1;
}

int hw_ptz_preset_delete(int slot) {
    if (slot < 0 || slot >= MAX_PTZ_PRESETS) return -1;
    pthread_mutex_lock(&g_spi_lock);
    memset(&g_presets[slot], 0, sizeof(ptz_preset_t));
    presets_save();
    pthread_mutex_unlock(&g_spi_lock);
    return 0;
}

/* Hardware-polled exact blocking move with automatic chunking (zero truncation, zero timer drift) */
static int ptz_move_exact_blocking(int is_vert, int rev, int total_cycles, int speed, uint32_t my_gen, int track_pos) {
    int rem = total_cycles;
    while (rem > 0 && g_running && g_goto_gen == my_gen) {
        int chunk = rem > 1600 ? 1600 : rem;
        uint64_t expected_us = 0;

        pthread_mutex_lock(&g_spi_lock);
        if (g_goto_gen != my_gen) {
            pthread_mutex_unlock(&g_spi_lock);
            return -1;
        }
        if (g_run_active) ptz_stop_and_commit_locked(0);
        int rc = ptz_start_hw_run_locked(is_vert, rev, chunk, speed, track_pos, &expected_us);
        pthread_mutex_unlock(&g_spi_lock);
        if (rc != 0) return -1;

        uint64_t start_us = monotonic_us();
        uint64_t deadline_us = start_us + expected_us + 900000ULL;
        int last_cyc = -1;
        uint64_t last_change_us = start_us;

        while (g_running && g_goto_gen == my_gen) {
            usleep(30000); /* 30ms hardware register poll */
            uint64_t now = monotonic_us();

            pthread_mutex_lock(&g_spi_lock);
            int cur_cyc = g_run_active ? ptz_read_live_exec_cyc_locked() : chunk;
            pthread_mutex_unlock(&g_spi_lock);

            if (cur_cyc >= chunk) break; /* Exact hardware cycle target reached! */
            if (cur_cyc != last_cyc) {
                last_cyc = cur_cyc;
                last_change_us = now;
            } else if (cur_cyc > 0 && (now - last_change_us) >= 180000ULL) {
                break; /* TMI8150B hardware auto-stopped */
            }
            if (now >= deadline_us) break;
        }

        pthread_mutex_lock(&g_spi_lock);
        ptz_stop_and_commit_locked(0);
        pthread_mutex_unlock(&g_spi_lock);

        if (g_goto_gen != my_gen) return -1;
        rem -= chunk;
        usleep(40000); /* 40ms mechanical settle between chunks/axes */
    }
    return (g_goto_gen == my_gen) ? 0 : -1;
}

typedef struct {
    int target_pan;
    int target_tilt;
    int speed;
    uint32_t gen;
} ptz_goto_arg_t;

static void *ptz_goto_thread(void *arg) {
    ptz_goto_arg_t *a = (ptz_goto_arg_t *)arg;
    int tpan = a->target_pan, ttilt = a->target_tilt, spd = a->speed;
    uint32_t my_gen = a->gen;
    free(a);

    g_ptz_busy_goto = 1;

    /* Commit any prior move so delta is computed from exact hardware position */
    pthread_mutex_lock(&g_spi_lock);
    if (g_run_active) ptz_stop_and_commit_locked(0);
    int dpan = tpan - g_ptz_pan;
    int dtilt = ttilt - g_ptz_tilt;
    pthread_mutex_unlock(&g_spi_lock);

    int pan_cyc = (abs(dpan) + 2) / 4;
    int tilt_cyc = (abs(dtilt) + 2) / 4;

    if (pan_cyc > 0 && g_goto_gen == my_gen) {
        ptz_move_exact_blocking(0, dpan < 0 ? 1 : 0, pan_cyc, spd, my_gen, 1);
    }
    if (tilt_cyc > 0 && g_goto_gen == my_gen) {
        ptz_move_exact_blocking(1, dtilt < 0 ? 1 : 0, tilt_cyc, spd, my_gen, 1);
    }

    pthread_mutex_lock(&g_spi_lock);
    ptz_state_save_locked();
    if (g_goto_gen == my_gen) g_ptz_busy_goto = 0;
    pthread_mutex_unlock(&g_spi_lock);
    cfw_log("[PTZ] Goto finished (target=%d,%d actual=%d,%d)", tpan, ttilt, g_ptz_pan, g_ptz_tilt);
    return NULL;
}

static int ptz_start_goto(int tpan, int ttilt, int speed) {
    if (speed < 1) speed = 1;
    if (speed > 10) speed = 10;
    ptz_goto_arg_t *a = (ptz_goto_arg_t *)malloc(sizeof(ptz_goto_arg_t));
    if (!a) return -1;
    pthread_mutex_lock(&g_spi_lock);
    uint32_t gen = ++g_goto_gen;
    pthread_mutex_unlock(&g_spi_lock);
    a->target_pan = tpan;
    a->target_tilt = ttilt;
    a->speed = speed;
    a->gen = gen;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    int rc = pthread_create(&th, &attr, ptz_goto_thread, a);
    pthread_attr_destroy(&attr);
    if (rc != 0) free(a);
    return rc;
}

int hw_ptz_goto_abs(int pan, int tilt, int speed) {
    return ptz_start_goto(pan, tilt, speed > 0 ? speed : 5);
}

int hw_ptz_preset_goto_ex(int slot, int speed) {
    if (slot < 0 || slot >= MAX_PTZ_PRESETS) return -1;
    pthread_mutex_lock(&g_spi_lock);
    int used = g_presets[slot].used;
    int tp = g_presets[slot].pan, tt = g_presets[slot].tilt;
    pthread_mutex_unlock(&g_spi_lock);
    if (!used) return -1;
    return ptz_start_goto(tp, tt, speed > 0 ? speed : 5);
}

int hw_ptz_preset_goto(int slot) {
    return hw_ptz_preset_goto_ex(slot, 5);
}

int hw_ptz_goto_home(void) {
    return ptz_start_goto(0, 0, 5);
}

static void *ptz_calibrate_thread(void *arg) {
    uint32_t my_gen = *(uint32_t *)arg;
    free(arg);

    g_ptz_busy_goto = 1;
    cfw_log("[PTZ] Physical end-stop calibration starting...");

    /* 1. Sweep pan to left physical hard-stop (~400 deg), then center (~175 deg right) */
    if (ptz_move_exact_blocking(0, 1, 1150, 6, my_gen, 0) == 0 && g_goto_gen == my_gen) {
        usleep(120000);
        ptz_move_exact_blocking(0, 0, 500, 5, my_gen, 0);
    }
    /* 2. Sweep tilt to bottom physical hard-stop (~135 deg), then center (~53 deg up) */
    if (g_goto_gen == my_gen) {
        usleep(120000);
        if (ptz_move_exact_blocking(1, 1, 380, 6, my_gen, 0) == 0 && g_goto_gen == my_gen) {
            usleep(120000);
            ptz_move_exact_blocking(1, 0, 150, 5, my_gen, 0);
        }
    }

    pthread_mutex_lock(&g_spi_lock);
    if (g_goto_gen == my_gen) {
        g_ptz_pan = 0;
        g_ptz_tilt = 0;
        g_ptz_calibrated = 1;
        ptz_state_save_locked();
        g_ptz_busy_goto = 0;
        cfw_log("[PTZ] Calibration complete! Origin anchored at (0, 0).");
    } else {
        cfw_log("[PTZ] Calibration cancelled by user.");
    }
    pthread_mutex_unlock(&g_spi_lock);
    return NULL;
}

int hw_ptz_calibrate(void) {
    uint32_t *gen_p = (uint32_t *)malloc(sizeof(uint32_t));
    if (!gen_p) return -1;
    pthread_mutex_lock(&g_spi_lock);
    *gen_p = ++g_goto_gen;
    pthread_mutex_unlock(&g_spi_lock);
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    int rc = pthread_create(&th, &attr, ptz_calibrate_thread, gen_p);
    pthread_attr_destroy(&attr);
    if (rc != 0) free(gen_p);
    return rc;
}

/* Async webhook sender on motion */
static void *webhook_thread(void *arg) {
    char *url = (char *)arg;
    if (!url || strncmp(url, "http://", 7) != 0) { free(url); return NULL; }
    char host[128] = {0}, path[200] = "/";
    int port = 80;
    const char *hstart = url + 7;
    const char *slash = strchr(hstart, '/');
    const char *col = strchr(hstart, ':');
    if (col && (!slash || col < slash)) {
        size_t hl = (size_t)(col - hstart);
        if (hl >= sizeof(host)) hl = sizeof(host) - 1;
        memcpy(host, hstart, hl);
        port = atoi(col + 1);
    } else {
        size_t hl = slash ? (size_t)(slash - hstart) : strlen(hstart);
        if (hl >= sizeof(host)) hl = sizeof(host) - 1;
        memcpy(host, hstart, hl);
    }
    if (slash) snprintf(path, sizeof(path), "%.198s", slash);
    free(url);

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char ps[16];
    snprintf(ps, sizeof(ps), "%d", port > 0 ? port : 80);
    if (getaddrinfo(host, ps, &hints, &res) != 0 || !res) return NULL;
    int s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s >= 0) {
        struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (connect(s, res->ai_addr, res->ai_addrlen) == 0) {
            char body[160], req[512];
            int bl = snprintf(body, sizeof(body),
                "{\"event\":\"motion\",\"lens\":%d,\"count\":%u,\"time\":%u}",
                (int)g_motion_lens, (unsigned int)g_motion_count, (unsigned int)time(NULL));
            int rl = snprintf(req, sizeof(req),
                "POST %s HTTP/1.1\r\nHost: %s\r\nContent-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s",
                path, host, bl, body);
            send(s, req, (size_t)rl, MSG_NOSIGNAL);
        }
        close(s);
    }
    freeaddrinfo(res);
    return NULL;
}

static void trigger_motion_event(int lens) {
    uint64_t now = monotonic_us();
    int cool = 15, flood = 0, flood_s = 30, siren = 0, d2n = 900;
    char wh[256] = {0};
    pthread_mutex_lock(&g_cfg_lock);
    cool = g_cfg.motion_cooldown_s > 2 ? g_cfg.motion_cooldown_s : 15;
    flood = g_cfg.motion_floodlight;
    flood_s = g_cfg.motion_floodlight_s > 5 ? g_cfg.motion_floodlight_s : 30;
    siren = g_cfg.motion_siren;
    d2n = g_cfg.ldr_day2night;
    snprintf(wh, sizeof(wh), "%s", g_cfg.motion_webhook);
    pthread_mutex_unlock(&g_cfg_lock);

    g_motion_active = 1;
    g_motion_lens = lens;
    g_motion_until_us = now + (uint64_t)cool * 1000000ULL;

    if (now < g_motion_cooldown_until_us) return;
    g_motion_cooldown_until_us = now + (uint64_t)cool * 1000000ULL;
    g_motion_count++;

    time_t tnow = time(NULL);
    struct tm tm_n;
    localtime_r(&tnow, &tm_n);
    char tbuf[32];
    strftime(tbuf, sizeof(tbuf), "%H:%M:%S", &tm_n);
    pthread_mutex_lock(&g_mot_lock);
    snprintf(g_last_motion_str, sizeof(g_last_motion_str), "Lente %d às %s", lens + 1, tbuf);
    pthread_mutex_unlock(&g_mot_lock);

    cfw_log("[MOTION] Detected on cam%d (total=%u)", lens, (unsigned int)g_motion_count);
    mqtt_publish_state_now();

    /* Auto floodlight on motion (exclusive CFW control; zrt_app PWM9 is blocked) */
    (void)d2n;
    if (flood) {
        hw_set_led(85);
        g_floodlight_off_at_us = now + (uint64_t)flood_s * 1000000ULL;
        cfw_log("[MOTION] Auto-floodlight ON for %ds", flood_s);
    }

    /* Alarm Armed: Auto-Siren */
    if (siren && !audio_siren_is_active()) {
        audio_siren_set(1, 10);
    }

    /* Async Webhook */
    if (wh[0] && strncmp(wh, "http://", 7) == 0) {
        char *copy = strdup(wh);
        if (copy) {
            pthread_t th;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            pthread_attr_setstacksize(&attr, 64 * 1024);
            if (pthread_create(&th, &attr, webhook_thread, copy) != 0) free(copy);
            pthread_attr_destroy(&attr);
        }
    }
}

void hw_notify_frame_size(int ch, size_t len, int is_kf) {
    if (ch < 0 || ch >= NUM_VIDEO_CHANNELS || is_kf || len < 200) return;
    /* Fast lock-free early exit when motion detection is OFF or PTZ motor is moving */
    if (!g_cfg.motion_enabled || g_ptz_moving) return;

    int en = 0, sens = 55;
    pthread_mutex_lock(&g_cfg_lock);
    en = g_cfg.motion_enabled;
    sens = g_cfg.motion_sensitivity;
    pthread_mutex_unlock(&g_cfg_lock);
    if (!en) return;

    /* Sensitivity 1..100 -> spike ratio threshold ~4.5x (low) down to 1.6x (high) */
    if (sens < 1) sens = 1;
    if (sens > 100) sens = 100;
    double ratio = 4.6 - ((double)sens * 0.03);
    if (ratio < 1.55) ratio = 1.55;

    pthread_mutex_lock(&g_mot_lock);
    double base = g_pframe_base[ch];
    if (base < 500.0) {
        g_pframe_base[ch] = (double)len;
        pthread_mutex_unlock(&g_mot_lock);
        return;
    }
    int fired = 0;
    if ((double)len > base * ratio && len > 4500) {
        g_pframe_spikes[ch]++;
        if (g_pframe_spikes[ch] >= 3) {
            g_pframe_spikes[ch] = 0;
            fired = 1;
        }
    } else {
        if (g_pframe_spikes[ch] > 0) g_pframe_spikes[ch]--;
        /* Smooth exponential baseline */
        g_pframe_base[ch] = base * 0.96 + (double)len * 0.04;
    }
    pthread_mutex_unlock(&g_mot_lock);

    if (fired) trigger_motion_event(ch);
}

int hw_get_history(hist_sample_t *out, int max_out) {
    if (!out || max_out <= 0) return 0;
    pthread_mutex_lock(&g_hist_lock);
    int n = g_hist_count < max_out ? g_hist_count : max_out;
    int start = (g_hist_head - n + HISTORY_LEN) % HISTORY_LEN;
    for (int i = 0; i < n; i++) {
        out[i] = g_hist[(start + i) % HISTORY_LEN];
    }
    pthread_mutex_unlock(&g_hist_lock);
    return n;
}

/* Safe sysfs write helper */
static int write_text_file(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        /* sysfs files don't accept O_CREAT */
        fd = open(path, O_WRONLY);
        if (fd < 0) return -1;
    }
    ssize_t n = write(fd, val, strlen(val));
    close(fd);
    return (n >= 0) ? 0 : -1;
}

static int read_int_file(const char *path, int def_val) {
    char buf[64];
    int fd = open(path, O_RDONLY);
    if (fd < 0) return def_val;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return def_val;
    buf[n] = '\0';
    return atoi(buf);
}

static int spi_open_configured(void) {
    int fd = open(SPI_DEV, O_RDWR);
    if (fd < 0) return -1;
    uint8_t mode = SPI_MODE_0;
    uint8_t bits = 8;
    uint32_t speed = SPI_SPEED_HZ; /* 500 kHz — DT default is 24 MHz which TMI8150B rejects! */
    ioctl(fd, CFW_SPI_IOC_WR_MODE, &mode);
    ioctl(fd, CFW_SPI_IOC_WR_BITS_PER_WORD, &bits);
    ioctl(fd, CFW_SPI_IOC_WR_MAX_SPEED_HZ, &speed);
    return fd;
}

static int spi_write_reg_fd(int fd, uint8_t reg, uint8_t val) {
    uint8_t tx[2] = { (uint8_t)(0x80 | (reg & 0x7F)), val };
    uint8_t rx[2] = { 0, 0 };
    cfw_spi_transfer_t tr;
    memset(&tr, 0, sizeof(tr));
    tr.tx_buf = (uintptr_t)tx;
    tr.rx_buf = (uintptr_t)rx;
    tr.len = 2;
    tr.speed_hz = SPI_SPEED_HZ;
    tr.bits_per_word = 8;
    int rc = ioctl(fd, CFW_SPI_IOC_MESSAGE_1, &tr);
    usleep(500);
    return (rc >= 0) ? 0 : -1;
}

static int spi_read_reg_fd(int fd, uint8_t reg) {
    uint8_t tx[2] = { (uint8_t)(reg & 0x7F), 0x00 };
    uint8_t rx[2] = { 0, 0 };
    cfw_spi_transfer_t tr;
    memset(&tr, 0, sizeof(tr));
    tr.tx_buf = (uintptr_t)tx;
    tr.rx_buf = (uintptr_t)rx;
    tr.len = 2;
    tr.speed_hz = SPI_SPEED_HZ;
    tr.bits_per_word = 8;
    int rc = ioctl(fd, CFW_SPI_IOC_MESSAGE_1, &tr);
    if (rc < 0) return -1;
    return (int)rx[1];
}

static void tmi8150_ensure_init_fd(int fd) {
    if (g_spi_inited) return;
    /* Exact TMI8150B register init from stock zrt_app (never clear GENABLE bit 3 of reg 0x02!) */
    spi_write_reg_fd(fd, 0x03, 0x1D);
    spi_write_reg_fd(fd, 0x07, 0x80);
    spi_write_reg_fd(fd, 0x0A, 0x80);
    spi_write_reg_fd(fd, 0x17, 0x80);
    spi_write_reg_fd(fd, 0x1A, 0x80);
    spi_write_reg_fd(fd, 0x02, 0x8B); /* GRESET=1 | GENABLE=1 | bit1=1 | CLK_RDY=1 */
    g_spi_inited = 1;
}

static int tmi8150_read_cnt_fd(int fd, int is_vert) {
    int lo = spi_read_reg_fd(fd, is_vert ? 0x08 : 0x18);
    int hi = spi_read_reg_fd(fd, is_vert ? 0x09 : 0x19);
    if (lo < 0 || hi < 0) return -1;
    return (lo & 0xFF) | ((hi & 0x1F) << 8);
}

static int tmi8150_cnt_to_exec(int cnt, int rev, int req_cyc) {
    if (cnt < 0) return 0;
    int exec = rev ? ((cnt == 0) ? 0 : ((8192 - cnt) & 0x1FFF)) : cnt;
    if (exec > req_cyc) exec = req_cyc;
    if (exec < 0) exec = 0;
    return exec;
}

static int ptz_read_live_exec_cyc_locked(void) {
    if (!g_run_active) return 0;
    int fd = spi_open_configured();
    if (fd < 0) return 0;
    int cnt = tmi8150_read_cnt_fd(fd, g_run_is_vert);
    close(fd);
    return tmi8150_cnt_to_exec(cnt, g_run_rev, g_run_req_cyc);
}

static int ptz_stop_and_commit_locked(int save_disk) {
    /* NEVER write 0x81 to reg 0x02 (disabling GENABLE breaks zrt_app SEI channel bits!) */
    int fd = spi_open_configured();
    int rc = -1;
    int delta_steps = 0;
    if (fd >= 0) {
        rc = 0;
        /* 1. Freeze motor coils first so the 13-bit hardware step counter holds steady */
        rc |= spi_write_reg_fd(fd, 0x05, 0x7F);
        rc |= spi_write_reg_fd(fd, 0x15, 0x7F);
        /* 2. Read exact executed electrical cycles from TMI8150B counter registers */
        if (g_run_active) {
            int cnt = tmi8150_read_cnt_fd(fd, g_run_is_vert);
            int exec_cyc = tmi8150_cnt_to_exec(cnt, g_run_rev, g_run_req_cyc);
            if (g_run_track_pos && exec_cyc > 0) {
                delta_steps = exec_cyc * 4 * (g_run_rev ? -1 : 1);
                if (g_run_is_vert) g_ptz_tilt += delta_steps;
                else g_ptz_pan += delta_steps;
            }
            g_run_active = 0;
        }
        /* 3. Reset channel control registers (keeping GENABLE bit 3 intact in reg 0x02) */
        rc |= spi_write_reg_fd(fd, 0x04, 0x03);
        rc |= spi_write_reg_fd(fd, 0x14, 0x03);
        close(fd);
    } else {
        g_run_active = 0;
    }
    g_ptz_moving = 0;
    g_ptz_stop_at_us = 0;
    if (save_disk && delta_steps != 0) {
        ptz_state_save_locked();
    }
    return rc;
}

static int ptz_start_hw_run_locked(int is_vert, int rev, int cycles, int speed, int track_pos, uint64_t *dur_us_out) {
    if (speed < 1) speed = 1;
    if (speed > 10) speed = 10;
    if (cycles < 1) cycles = 1;
    if (cycles > 2000) cycles = 2000;

    /* Calibrated TMI8150B CLK_DIV table (bits 7..5 = prediv 2^n, bits 4..0 = div-1).
     * Visually verified on PC305-B10Y15: 0xAF (prediv=32, div=16) = ~71 cycles/s smooth torque.
     * Speed 1..10 spans ~36..175 cycles/s without ever stalling the stepper motor.
     */
    static const uint8_t clk_tbl[10] = {
        0xBF, /* 1: ~36 cyc/s */
        0xB7, /* 2: ~48 cyc/s */
        0xB3, /* 3: ~58 cyc/s */
        0xAF, /* 4: ~71 cyc/s (default) */
        0xAD, /* 5: ~81 cyc/s */
        0xAB, /* 6: ~95 cyc/s */
        0x97, /* 7: ~110 cyc/s */
        0x93, /* 8: ~128 cyc/s */
        0x8F, /* 9: ~145 cyc/s */
        0x8C, /* 10: ~175 cyc/s */
    };
    static const uint16_t cyc_per_s[10] = { 36, 48, 58, 71, 81, 95, 110, 128, 145, 175 };
    uint8_t clk_reg = clk_tbl[speed - 1];

    uint64_t dur_us = ((uint64_t)cycles * 1000000ULL) / cyc_per_s[speed - 1] + 250000ULL;
    if (dur_us < 200000ULL) dur_us = 200000ULL;
    if (dur_us_out) *dur_us_out = dur_us;

    /* Visually verified PC305-B10Y15 mapping (Auto-Cycle mode 0x03 -> 0x83):
     * Tilt (up/down)    -> CH12 (0x04..0x0C): up=0x05 (fwd), down=0x0A (rev)
     * Pan  (left/right) -> CH34 (0x14..0x1C): right=0x05 (fwd), left=0x0A (rev)
     */
    uint8_t r_ctrl = is_vert ? 0x04 : 0x14;
    uint8_t r_set  = is_vert ? 0x05 : 0x15;
    uint8_t r_clk  = is_vert ? 0x06 : 0x16;
    uint8_t r_cntL = is_vert ? 0x08 : 0x18;
    uint8_t r_cntH = is_vert ? 0x09 : 0x19;
    uint8_t r_setL = is_vert ? 0x0B : 0x1B;
    uint8_t r_setH = is_vert ? 0x0C : 0x1C;

    uint8_t dir_bits = rev ? 0x0A : 0x05;
    int target = rev ? (8192 - cycles) : cycles;

    int fd = spi_open_configured();
    int rc = -1;
    if (fd >= 0) {
        tmi8150_ensure_init_fd(fd);
        rc = 0;
        rc |= spi_write_reg_fd(fd, r_clk, clk_reg);
        rc |= spi_write_reg_fd(fd, r_cntL, 0x00);
        rc |= spi_write_reg_fd(fd, r_cntH, 0x00);
        rc |= spi_write_reg_fd(fd, r_set, (uint8_t)(0x70 | dir_bits)); /* 1/512 microstep + dir */
        rc |= spi_write_reg_fd(fd, r_setL, (uint8_t)(target & 0xFF));
        rc |= spi_write_reg_fd(fd, r_setH, (uint8_t)((target >> 8) & 0x1F));
        rc |= spi_write_reg_fd(fd, r_ctrl, 0x03); /* reset channel */
        rc |= spi_write_reg_fd(fd, r_ctrl, 0x83); /* CH_EN=1, MODE=011 (auto-cycle) */
        rc |= spi_write_reg_fd(fd, 0x02, 0x8B);   /* GRESET=1 | GENABLE=1 | bit1=1 | CLK_RDY=1 (trigger!) */
        close(fd);
    }
    if (rc == 0) {
        g_run_active = 1;
        g_run_is_vert = is_vert;
        g_run_rev = rev;
        g_run_req_cyc = cycles;
        g_run_track_pos = track_pos;
        g_ptz_moving = 1;
        g_ptz_stop_at_us = monotonic_us() + dur_us;
    }
    return rc;
}

int hw_ptz_stop(void) {
    pthread_mutex_lock(&g_spi_lock);
    g_goto_gen++; /* Cancel any active goto/calibrate immediately */
    g_ptz_busy_goto = 0;
    int rc = ptz_stop_and_commit_locked(1);
    pthread_mutex_unlock(&g_spi_lock);
    return rc;
}

int hw_ptz_move(const char *dir, int steps, int speed, int hold) {
    if (!dir) return -1;
    if (strcmp(dir, "stop") == 0) return hw_ptz_stop();

    int is_vert = (strcmp(dir, "up") == 0 || strcmp(dir, "down") == 0);
    int is_horiz = (strcmp(dir, "left") == 0 || strcmp(dir, "right") == 0);
    if (!is_vert && !is_horiz) return -1;

    if (speed < 1) speed = 1;
    if (speed > 10) speed = 10;
    if (steps < 20) steps = 20;
    if (steps > 2000) steps = 2000;

    /* Scale UI steps (40..1200, default 100) to TMI8150B electrical cycles (~25 cyc = ~9 deg) */
    int cycles = hold ? 1200 : (steps + 2) / 4;
    if (cycles < 5) cycles = 5;
    if (cycles > 2000) cycles = 2000;

    int rev = (strcmp(dir, "down") == 0 || strcmp(dir, "left") == 0) ? 1 : 0;

    pthread_mutex_lock(&g_spi_lock);
    /* Cancel any background goto and commit exact executed cycles of previous move first! */
    g_goto_gen++;
    g_ptz_busy_goto = 0;
    if (g_run_active) ptz_stop_and_commit_locked(0);
    uint64_t dur_us = 0;
    int rc = ptz_start_hw_run_locked(is_vert, rev, cycles, speed, 1, &dur_us);
    if (rc == 0 && hold) {
        g_ptz_stop_at_us = monotonic_us() + 8000000ULL;
    }
    int p_now = g_ptz_pan, t_now = g_ptz_tilt;
    pthread_mutex_unlock(&g_spi_lock);
    cfw_log("[PTZ] %s steps=%d cyc=%d spd=%d hold=%d rc=%d pos=(%d,%d)",
            dir, steps, cycles, speed, hold, rc, p_now, t_now);
    return rc;
}

int hw_set_led(int pct) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    g_led_target_pct = pct;
    int period = read_int_file(PWM_BASE "/period", PWM_PERIOD_DEFAULT);
    if (period <= 0) period = PWM_PERIOD_DEFAULT;
    int duty = (period * pct) / 100;

    char buf[32];
    snprintf(buf, sizeof(buf), "%d", period);
    write_text_file(PWM_BASE "/period", buf);
    snprintf(buf, sizeof(buf), "%d", duty);
    int rc = write_text_file(PWM_BASE "/duty_cycle", buf);
    write_text_file(PWM_BASE "/enable", pct > 0 ? "1" : "0");
    return rc;
}

int hw_set_ir(int on) {
    return write_text_file("/sys/class/gpio/gpio234/value", on ? "1" : "0");
}

int hw_set_ircut(int day) {
    /* Day: 130=1, 138=0; Night: 130=0, 138=1 (NEVER touch gpio139 Wi-Fi!) */
    int r1 = write_text_file("/sys/class/gpio/gpio130/value", day ? "1" : "0");
    int r2 = write_text_file("/sys/class/gpio/gpio138/value", day ? "0" : "1");
    return (r1 == 0 && r2 == 0) ? 0 : -1;
}

int hw_set_recording(int enabled) {
    pthread_mutex_lock(&g_cfg_lock);
    g_cfg.recording_enabled = enabled ? 1 : 0;
    pthread_mutex_unlock(&g_cfg_lock);
    return write_text_file(REC_STATE_PATH, enabled ? "1\n" : "0\n");
}

int hw_get_recording(void) {
    return read_int_file(REC_STATE_PATH, 1) ? 1 : 0;
}

int hw_set_block_cloud(int enabled) {
    pthread_mutex_lock(&g_cfg_lock);
    g_cfg.block_cloud = enabled ? 1 : 0;
    pthread_mutex_unlock(&g_cfg_lock);
    return write_text_file(CLOUD_BLOCK_PATH, enabled ? "1\n" : "0\n");
}

int hw_get_block_cloud(void) {
    return read_int_file(CLOUD_BLOCK_PATH, 0) ? 1 : 0;
}

static int find_pid_by_comm(const char *name) {
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *de;
    int found = 0;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        char path[64], comm[64];
        snprintf(path, sizeof(path), "/proc/%s/comm", de->d_name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        ssize_t n = read(fd, comm, sizeof(comm) - 1);
        close(fd);
        if (n > 0) {
            comm[n] = '\0';
            char *nl = strchr(comm, '\n');
            if (nl) *nl = '\0';
            if (strcmp(comm, name) == 0) {
                found = atoi(de->d_name);
                break;
            }
        }
    }
    closedir(d);
    return found;
}

static void get_iface_ip_mac(const char *ifname, char *ip_out, size_t ip_cap, char *mac_out, size_t mac_cap) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
    if (ioctl(s, SIOCGIFADDR, &ifr) == 0) {
        struct sockaddr_in *sa = (struct sockaddr_in *)&ifr.ifr_addr;
        inet_ntop(AF_INET, &sa->sin_addr, ip_out, (socklen_t)ip_cap);
    }
    if (ioctl(s, SIOCGIFHWADDR, &ifr) == 0) {
        const uint8_t *m = (const uint8_t *)ifr.ifr_hwaddr.sa_data;
        snprintf(mac_out, mac_cap, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    }
    close(s);
}

void hw_read_status(hw_status_t *st) {
    memset(st, 0, sizeof(*st));

    st->ldr = read_int_file("/sys/class/gpadc/data", -1);
    st->pwm_period = read_int_file(PWM_BASE "/period", PWM_PERIOD_DEFAULT);
    st->pwm_duty   = read_int_file(PWM_BASE "/duty_cycle", 0);
    st->pwm_enable = read_int_file(PWM_BASE "/enable", 0);
    if (st->pwm_enable && st->pwm_period > 0) {
        st->led_pct = (st->pwm_duty * 100 + st->pwm_period / 2) / st->pwm_period;
        if (st->led_pct > 100) st->led_pct = 100;
    } else {
        st->led_pct = 0;
    }

    st->ir_on = read_int_file("/sys/class/gpio/gpio234/value", 0) ? 1 : 0;
    int g130 = read_int_file("/sys/class/gpio/gpio130/value", -1);
    int g138 = read_int_file("/sys/class/gpio/gpio138/value", -1);
    if (g130 == 1 && g138 == 0) st->ircut_day = 1;
    else if (g130 == 0 && g138 == 1) st->ircut_day = 0;
    else st->ircut_day = -1;

    /* Only read thermal_zone0 (primary SoC sensor) to cut sysfs reads by 3x */
    st->temp_c[0] = (double)read_int_file("/sys/class/thermal/thermal_zone0/temp", 0) / 1000.0;
    st->temp_c[1] = st->temp_c[0];
    st->temp_c[2] = st->temp_c[0];

    FILE *fp = fopen("/proc/meminfo", "r");
    if (fp) {
        char line[128];
        while (fgets(line, sizeof(line), fp)) {
            int val = 0;
            if (sscanf(line, "MemTotal: %d kB", &val) == 1) st->mem_total_kb = val;
            else if (sscanf(line, "MemFree: %d kB", &val) == 1) st->mem_free_kb = val;
            else if (sscanf(line, "MemAvailable: %d kB", &val) == 1) st->mem_avail_kb = val;
        }
        fclose(fp);
    }

    fp = fopen("/proc/loadavg", "r");
    if (fp) {
        if (fscanf(fp, "%lf %lf", &st->load_1m, &st->load_5m) != 2) {
            st->load_1m = st->load_5m = 0.0;
        }
        fclose(fp);
    }

    /* Real CPU % computed from /proc/stat jiffies delta (independent of D-state load average) */
    static pthread_mutex_t s_cpu_lock = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t s_prev_tot = 0, s_prev_idle = 0;
    static double s_last_cpu = 0.0;
    fp = fopen("/proc/stat", "r");
    if (fp) {
        unsigned long long u=0, ni=0, sy=0, id=0, io=0, irq=0, sirq=0, st_t=0;
        if (fscanf(fp, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &u, &ni, &sy, &id, &io, &irq, &sirq, &st_t) >= 4) {
            uint64_t idle_all = id + io;
            uint64_t tot_all = u + ni + sy + idle_all + irq + sirq + st_t;
            pthread_mutex_lock(&s_cpu_lock);
            if (s_prev_tot > 0 && tot_all > s_prev_tot) {
                uint64_t dt = tot_all - s_prev_tot;
                uint64_t di = (idle_all >= s_prev_idle) ? (idle_all - s_prev_idle) : 0;
                if (dt >= 20) {
                    s_last_cpu = (double)(dt - di) * 100.0 / (double)dt;
                    if (s_last_cpu < 0.0) s_last_cpu = 0.0;
                    if (s_last_cpu > 100.0) s_last_cpu = 100.0;
                    s_prev_tot = tot_all;
                    s_prev_idle = idle_all;
                }
            } else {
                s_prev_tot = tot_all;
                s_prev_idle = idle_all;
            }
            st->cpu_pct = s_last_cpu;
            pthread_mutex_unlock(&s_cpu_lock);
        }
        fclose(fp);
    }

    fp = fopen("/proc/uptime", "r");
    if (fp) {
        if (fscanf(fp, "%lf", &st->uptime_s) != 1) st->uptime_s = 0.0;
        fclose(fp);
    }

    fp = fopen("/proc/net/wireless", "r");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            if (strstr(line, "wlan0:")) {
                double link = 0, level = 0;
                char *c = strchr(line, ':');
                if (c && sscanf(c + 1, "%*d %lf %lf", &link, &level) == 2) {
                    st->wifi_link = (int)link;
                    st->wifi_rssi = (int)level;
                }
            }
        }
        fclose(fp);
    }

    /* Cache IP/MAC (30s), SD statvfs (15s), and PIDs (validated cheaply via kill(pid,0))
     * to avoid scanning /proc and hitting FAT32 metadata on every UI poll! */
    static pthread_mutex_t s_cache_lock = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t s_net_us = 0, s_sd_us = 0;
    static char s_ip[32] = {0}, s_mac[32] = {0};
    static uint64_t s_sd_tot = 0, s_sd_free = 0, s_sd_used = 0;
    static int s_sd_pct = 0;
    static char s_sd_fs[16] = "fuse";
    static int s_zrt_pid = 0, s_daemon_pid = 0;
    uint64_t now_us = monotonic_us();

    pthread_mutex_lock(&s_cache_lock);
    if (s_net_us == 0 || !s_ip[0] || (now_us - s_net_us >= 30000000ULL)) {
        s_net_us = now_us;
        s_ip[0] = s_mac[0] = '\0';
        get_iface_ip_mac("wlan0", s_ip, sizeof(s_ip), s_mac, sizeof(s_mac));
        if (!s_ip[0]) get_iface_ip_mac("eth0", s_ip, sizeof(s_ip), s_mac, sizeof(s_mac));
    }
    snprintf(st->ip_addr, sizeof(st->ip_addr), "%s", s_ip);
    snprintf(st->mac_addr, sizeof(st->mac_addr), "%s", s_mac);

    if (s_sd_us == 0 || (now_us - s_sd_us >= 15000000ULL)) {
        s_sd_us = now_us;
        struct statvfs vfs;
        if (statvfs("/media", &vfs) == 0 && vfs.f_blocks > 0) {
            uint64_t total = (uint64_t)vfs.f_blocks * (uint64_t)vfs.f_frsize;
            uint64_t avail = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
            uint64_t used = total > avail ? total - avail : 0;
            s_sd_tot  = total / (1024ULL * 1024ULL);
            s_sd_free = avail / (1024ULL * 1024ULL);
            s_sd_used = used  / (1024ULL * 1024ULL);
            s_sd_pct  = (int)((used * 100ULL) / total);
        }
        /* Detect whether /media is mounted via native kernel vfat or allwin_fuse */
        FILE *mf = fopen("/proc/mounts", "r");
        if (mf) {
            char ml[256];
            snprintf(s_sd_fs, sizeof(s_sd_fs), "fuse");
            while (fgets(ml, sizeof(ml), mf)) {
                char dev[64], mp[64], fstype[32];
                if (sscanf(ml, "%63s %63s %31s", dev, mp, fstype) == 3 && strcmp(mp, "/media") == 0) {
                    snprintf(s_sd_fs, sizeof(s_sd_fs), "%s",
                             strstr(fstype, "vfat") ? "vfat" :
                             (strstr(fstype, "fuse") ? "fuse" : fstype));
                }
            }
            fclose(mf);
        }
    }
    st->sd_total_mb = s_sd_tot;
    st->sd_free_mb  = s_sd_free;
    st->sd_used_mb  = s_sd_used;
    st->sd_used_pct = s_sd_pct;
    snprintf(st->sd_fs, sizeof(st->sd_fs), "%s", s_sd_fs);
    st->zrt_lean_mode = hw_get_zrt_lean_mode();

    if (s_zrt_pid <= 0 || kill(s_zrt_pid, 0) != 0) s_zrt_pid = find_pid_by_comm("zrt_app");
    if (s_daemon_pid <= 0 || kill(s_daemon_pid, 0) != 0) s_daemon_pid = find_pid_by_comm("Daemon_app");
    st->zrt_pid = s_zrt_pid;
    st->daemon_pid = s_daemon_pid;
    pthread_mutex_unlock(&s_cache_lock);

    stream_hub_get_active_file(st->active_file, sizeof(st->active_file), &st->active_file_bytes);
    pthread_mutex_lock(&g_mot_lock);
    snprintf(st->last_motion, sizeof(st->last_motion), "%s", g_last_motion_str);
    pthread_mutex_unlock(&g_mot_lock);
    st->motion_active = g_motion_active ? 1 : 0;
    st->motion_lens = g_motion_lens;
    st->motion_count = g_motion_count;
    st->siren_active = audio_siren_is_active();
    hw_ptz_get_position(&st->ptz_pan, &st->ptz_tilt, &st->ptz_moving, &st->ptz_calibrated);
    st->hook_connected = stream_hub_is_hook_active();
    snprintf(st->source_mode, sizeof(st->source_mode), "%s",
             st->hook_connected ? "live_hook" : "sd_tail");
}

int hw_cleanup_coredumps(uint64_t *freed_bytes) {
    uint64_t freed = 0;
    int count = 0;
    DIR *d = opendir("/media");
    if (!d) return -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "coredump", 8) == 0) {
            char p[300];
            snprintf(p, sizeof(p), "/media/%s", de->d_name);
            struct stat st;
            if (stat(p, &st) == 0) freed += (uint64_t)st.st_size;
            if (unlink(p) == 0) count++;
        }
    }
    closedir(d);
    if (freed_bytes) *freed_bytes = freed;
    return count;
}

int hw_cleanup_old_recordings(int target_pct, int *deleted_files) {
    if (target_pct <= 10 || target_pct >= 99) return 0;
    int del = 0;
    char active[128] = {0};
    stream_hub_get_active_file(active, sizeof(active), NULL);

    for (int pass = 0; pass < 32; pass++) {
        struct statvfs vfs;
        if (statvfs("/media", &vfs) != 0 || vfs.f_blocks == 0) break;
        int used_pct = (int)(((vfs.f_blocks - vfs.f_bavail) * 100ULL) / vfs.f_blocks);
        if (used_pct <= target_pct) break;

        /* Find lexicographically oldest /media/YYYY-MM-DD/file.264 */
        DIR *root = opendir("/media");
        if (!root) break;
        char oldest_rel[256] = {0};
        struct dirent *de;
        while ((de = readdir(root)) != NULL) {
            if (strncmp(de->d_name, "202", 3) != 0) continue;
            char dp[256];
            snprintf(dp, sizeof(dp), "/media/%s", de->d_name);
            DIR *sub = opendir(dp);
            if (!sub) continue;
            struct dirent *fe;
            while ((fe = readdir(sub)) != NULL) {
                size_t l = strlen(fe->d_name);
                if (l < 5 || strcmp(fe->d_name + l - 4, ".264") != 0) continue;
                char rel[256], full[300];
                snprintf(rel, sizeof(rel), "%s/%s", de->d_name, fe->d_name);
                snprintf(full, sizeof(full), "/media/%s", rel);
                if (strcmp(full, active) == 0) continue;
                if (!oldest_rel[0] || strcmp(rel, oldest_rel) < 0) {
                    snprintf(oldest_rel, sizeof(oldest_rel), "%s", rel);
                }
            }
            closedir(sub);
        }
        closedir(root);
        if (!oldest_rel[0]) break;
        char full[300];
        snprintf(full, sizeof(full), "/media/%s", oldest_rel);
        if (unlink(full) == 0) {
            del++;
            /* Also remove matching .idx if present */
            size_t fl = strlen(full);
            if (fl > 4) {
                memcpy(full + fl - 4, ".idx", 4);
                unlink(full);
            }
        } else {
            break;
        }
    }
    if (deleted_files) *deleted_files = del;
    return 0;
}

static int g_zrt_lean_cached = -1;
static uint64_t g_zrt_lean_checked_us = 0;
static zrt_image_cfg_t g_img_cfg_cached;
static uint64_t g_img_cfg_checked_us = 0;

typedef struct {
    const char *key;
    const char *val;
} cfg_kv_t;

/* Shared atomic /config/cfg.txt updater with one-time factory backup & exact .bak + md5sum sync */
static int cfg_txt_update_kv(const cfg_kv_t *kvs, size_t count) {
    struct stat bst;
    if (stat("/media/cfw/cfg.txt.stock", &bst) != 0) {
        if (system("cp /config/cfg.txt /media/cfw/cfg.txt.stock 2>/dev/null") != 0) {}
    }

    FILE *in = fopen("/config/cfg.txt", "r");
    if (!in) return -1;
    FILE *out = fopen("/config/cfg.txt.tmp", "w");
    if (!out) { fclose(in); return -1; }

    char line[512];
    while (fgets(line, sizeof(line), in)) {
        int replaced = 0;
        for (size_t i = 0; i < count; i++) {
            size_t kl = strlen(kvs[i].key);
            if (strncmp(line, kvs[i].key, kl) == 0 && (line[kl] == ' ' || line[kl] == '\t')) {
                int crlf = (strstr(line, "\r\n") != NULL);
                fprintf(out, "%s    %s%s", kvs[i].key, kvs[i].val, crlf ? "\r\n" : "\n");
                replaced = 1;
                break;
            }
        }
        if (!replaced) fputs(line, out);
    }
    fclose(in);
    fflush(out);
    fsync(fileno(out));
    fclose(out);

    if (rename("/config/cfg.txt.tmp", "/config/cfg.txt") != 0) {
        unlink("/config/cfg.txt.tmp");
        return -1;
    }
    if (system("chmod 755 /config/cfg.txt; cp /config/cfg.txt /config/cfg.txt.bak && "
               "md5sum /config/cfg.txt > /config/cfg.txt.md5 && "
               "cp /config/cfg.txt.md5 /config/cfg.txt.md5.bak && sync") != 0) {
        return -1;
    }
    g_zrt_lean_checked_us = 0;
    g_img_cfg_checked_us = 0;
    return 0;
}

int hw_get_zrt_lean_mode(void) {
    uint64_t now = monotonic_us();
    if (g_zrt_lean_cached >= 0 && (now - g_zrt_lean_checked_us) < 15000000ULL) {
        return g_zrt_lean_cached;
    }
    FILE *fp = fopen("/config/cfg.txt", "r");
    if (!fp) return 0;
    int mot = 1, cal = 1;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        int v = 0;
        if (sscanf(line, "alarm_mode.MotionEnable %d", &v) == 1) mot = v;
        else if (sscanf(line, "motor_calibrate.calibrate_enable %d", &v) == 1) cal = v;
    }
    fclose(fp);
    g_zrt_lean_cached = (mot == 0 && cal == 0) ? 1 : 0;
    g_zrt_lean_checked_us = now;
    return g_zrt_lean_cached;
}

int hw_set_zrt_lean_mode(int enable) {
    cfg_kv_t kvs[] = {
        { "alarm_mode.MotionEnable",                     enable ? "0"  : "1" },
        { "alarm_push.AiLabelSet",                       enable ? "0"  : "1" },
        { "alarm_suppression.enable",                    enable ? "0"  : "1" },
        { "motor_calibrate.calibrate_enable",            enable ? "0"  : "1" },
        { "alarmlinkagestate.auto_calibrate",            enable ? "0"  : "2" },
        { "super_Starlight_NightVision.limit_fps",       enable ? "15" : "5" },
        { "super_Starlight_NightVision.spot_light_state",enable ? "0"  : "1" },
        { "nightScenes.white_light_switch_when_alarmed", enable ? "0"  : "2" },
        { "nightScenes.new_night_cfg.alarm.W_light",     enable ? "0"  : "1" },
        { "nightScenes.new_night_cfg.alarm.Alarm_light", enable ? "0"  : "1" },
        { "led_info.LedMode",                            enable ? "0"  : "2" },
    };
    int rc = cfg_txt_update_kv(kvs, sizeof(kvs) / sizeof(kvs[0]));
    if (rc == 0) {
        g_zrt_lean_cached = enable ? 1 : 0;
        g_zrt_lean_checked_us = monotonic_us();
        cfw_log("[OPT] zrt_app lean mode %s in /config/cfg.txt (md5 & bak synced)",
                enable ? "ENABLED" : "DISABLED");
    }
    return rc;
}

void hw_get_image_cfg(zrt_image_cfg_t *out) {
    if (!out) return;
    uint64_t now = monotonic_us();
    if (g_img_cfg_checked_us > 0 && (now - g_img_cfg_checked_us) < 15000000ULL) {
        *out = g_img_cfg_cached;
        return;
    }
    memset(&g_img_cfg_cached, 0, sizeof(g_img_cfg_cached));
    g_img_cfg_cached.power_freq = 60;
    g_img_cfg_cached.mic_volume = 35;
    FILE *fp = fopen("/config/cfg.txt", "r");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            int v = 0;
            if (sscanf(line, "visual_angle.VisualAngle %d", &v) == 1) {
                g_img_cfg_cached.flip_180 = (v == 90) ? 1 : 0;
            } else if (sscanf(line, "m_industrial_freq.frequency %d", &v) == 1) {
                g_img_cfg_cached.power_freq = (v == 50) ? 50 : 60;
            } else if (sscanf(line, "back_light.switch_value %d", &v) == 1) {
                g_img_cfg_cached.wdr_backlight = v ? 1 : 0;
            } else if (sscanf(line, "audio_volume.MicVolume %d", &v) == 1) {
                g_img_cfg_cached.mic_volume = v;
            } else if (strncmp(line, "wifi.Ssid", 9) == 0 && (line[9] == ' ' || line[9] == '\t')) {
                const char *p = line + 9;
                while (*p == ' ' || *p == '\t') p++;
                size_t k = 0;
                while (*p && *p != '\r' && *p != '\n' && k + 1 < sizeof(g_img_cfg_cached.wifi_ssid)) {
                    g_img_cfg_cached.wifi_ssid[k++] = *p++;
                }
                g_img_cfg_cached.wifi_ssid[k] = '\0';
            }
        }
        fclose(fp);
    }
    g_img_cfg_checked_us = now;
    *out = g_img_cfg_cached;
}

int hw_set_image_cfg(int flip_180, int power_freq, int wdr_backlight, int mic_volume) {
    if (power_freq != 50) power_freq = 60;
    if (mic_volume < 0) mic_volume = 0;
    if (mic_volume > 100) mic_volume = 100;
    const char *ang = flip_180 ? "90" : "270";
    char fbuf[8], wbuf[4], mbuf[8];
    snprintf(fbuf, sizeof(fbuf), "%d", power_freq);
    snprintf(wbuf, sizeof(wbuf), "%d", wdr_backlight ? 1 : 0);
    snprintf(mbuf, sizeof(mbuf), "%d", mic_volume);

    cfg_kv_t kvs[] = {
        { "visual_angle.VisualAngle",       ang  },
        { "visual_angle.VisualAngleNew[0]", ang  },
        { "visual_angle.VisualAngleNew[1]", ang  },
        { "visual_angle.VisualAngleNew[2]", ang  },
        { "visual_angle.VisualAngleNew[3]", ang  },
        { "m_industrial_freq.frequency",    fbuf },
        { "back_light.switch_value",        wbuf },
        { "audio_volume.MicVolume",         mbuf },
    };
    int rc = cfg_txt_update_kv(kvs, sizeof(kvs) / sizeof(kvs[0]));
    if (rc == 0) {
        cfw_log("[IMG] Saved cfg.txt: flip180=%d freq=%dHz wdr=%d mic=%d",
                flip_180 ? 1 : 0, power_freq, wdr_backlight ? 1 : 0, mic_volume);
    }
    return rc;
}

int hw_set_wifi_cfg(const char *ssid, const char *key) {
    if (!ssid || !ssid[0] || !key) return -1;
    /* Reject control chars/newlines */
    for (const char *p = ssid; *p; p++) if ((unsigned char)*p < 0x20) return -1;
    for (const char *p = key; *p; p++) if ((unsigned char)*p < 0x20) return -1;
    cfg_kv_t kvs[] = {
        { "wifi.Ssid",  ssid },
        { "wifi.Key",   key  },
        { "wifi.Bssid", ""   },
    };
    int rc = cfg_txt_update_kv(kvs, sizeof(kvs) / sizeof(kvs[0]));
    if (rc == 0) cfw_log("[WIFI] Updated wifi.Ssid='%s' in /config/cfg.txt (reboot required)", ssid);
    return rc;
}

int hw_set_system_time(int64_t epoch_sec) {
    if (epoch_sec < 1700000000LL || epoch_sec > 2200000000LL) return -1;
    struct timeval tv;
    tv.tv_sec = (time_t)epoch_sec;
    tv.tv_usec = 0;
    if (settimeofday(&tv, NULL) != 0) return -1;
    cfw_log("[TIME] System clock synced to epoch=%lld", (long long)epoch_sec);
    return 0;
}

int hw_purge_recordings(int keep_today, int *deleted_files) {
    char active[128] = {0};
    stream_hub_get_active_file(active, sizeof(active), NULL);

    char today_dir[32] = {0};
    if (keep_today) {
        time_t now = time(NULL);
        struct tm tm_n;
        localtime_r(&now, &tm_n);
        strftime(today_dir, sizeof(today_dir), "%Y-%m-%d", &tm_n);
    }

    int del = 0;
    DIR *root = opendir("/media");
    if (!root) return -1;
    struct dirent *de;
    while ((de = readdir(root)) != NULL) {
        if (strncmp(de->d_name, "202", 3) != 0) continue;
        if (keep_today && today_dir[0] && strcmp(de->d_name, today_dir) == 0) continue;
        char dp[256];
        snprintf(dp, sizeof(dp), "/media/%s", de->d_name);
        DIR *sub = opendir(dp);
        if (!sub) continue;
        int remaining = 0;
        struct dirent *fe;
        while ((fe = readdir(sub)) != NULL) {
            if (fe->d_name[0] == '.') continue;
            size_t l = strlen(fe->d_name);
            int is_rec = (l > 4 && (strcmp(fe->d_name + l - 4, ".264") == 0 ||
                                    strcmp(fe->d_name + l - 4, ".idx") == 0));
            if (!is_rec) { remaining++; continue; }
            char full[320];
            snprintf(full, sizeof(full), "%s/%s", dp, fe->d_name);
            if (active[0] && strcmp(full, active) == 0) { remaining++; continue; }
            if (unlink(full) == 0) {
                if (strcmp(fe->d_name + l - 4, ".264") == 0) del++;
            } else {
                remaining++;
            }
        }
        closedir(sub);
        if (remaining == 0) rmdir(dp);
    }
    closedir(root);
    if (deleted_files) *deleted_files = del;
    cfw_log("[SD] Purged %d recording(s) (keep_today=%d)", del, keep_today);
    return 0;
}

int hw_optimize_ram(int *freed_kb_out) {
    hw_status_t before, after;
    hw_read_status(&before);
    /* Unload unused NFS kernel modules loaded by stock run.sh + drop kernel page caches */
    if (system("rmmod nfs_layout_nfsv41_files nfsv4 nfsv3 nfsv2 nfs lockd grace sunrpc 2>/dev/null; sync; echo 3 > /proc/sys/vm/drop_caches 2>/dev/null") != 0) {}
    usleep(100000);
    hw_read_status(&after);
    int diff = after.mem_avail_kb - before.mem_avail_kb;
    if (freed_kb_out) *freed_kb_out = diff > 0 ? diff : 0;
    cfw_log("[OPT] RAM optimized: %d KB -> %d KB avail (+%d KB)", before.mem_avail_kb, after.mem_avail_kb, diff);
    return 0;
}

/* Background thread: PTZ auto-stop timer + Auto Day/Night LDR hysteresis + SD retention */
static void *hw_worker_thread(void *arg) {
    (void)arg;
    int cur_night_state = -1; /* 0=day, 1=night */
    uint64_t last_ldr_us = 0;
    uint64_t last_sd_us = 0;
    uint64_t last_hist_us = 0;
    uint64_t last_patrol_us = monotonic_us();
    int patrol_idx = 0;

    while (g_running) {
        uint64_t now = monotonic_us();

        /* Motion auto-clear & auto-floodlight timer */
        if (g_motion_active && g_motion_until_us > 0 && now >= g_motion_until_us) {
            g_motion_active = 0;
            mqtt_publish_state_now();
        }
        if (g_floodlight_off_at_us > 0 && now >= g_floodlight_off_at_us) {
            g_floodlight_off_at_us = 0;
            hw_set_led(0);
            mqtt_publish_state_now();
            cfw_log("[MOTION] Auto-floodlight OFF");
        }

        /* PTZ Auto-Patrol */
        int pat_en = 0, pat_iv = 60;
        pthread_mutex_lock(&g_cfg_lock);
        pat_en = g_cfg.ptz_patrol_enabled;
        pat_iv = g_cfg.ptz_patrol_interval_s > 10 ? g_cfg.ptz_patrol_interval_s : 60;
        pthread_mutex_unlock(&g_cfg_lock);
        if (pat_en && !g_ptz_moving && !g_ptz_busy_goto && (now - last_patrol_us >= (uint64_t)pat_iv * 1000000ULL)) {
            last_patrol_us = now;
            ptz_preset_t ps[MAX_PTZ_PRESETS];
            hw_ptz_get_presets(ps, MAX_PTZ_PRESETS);
            for (int k = 0; k < MAX_PTZ_PRESETS; k++) {
                int slot = (patrol_idx + k) % MAX_PTZ_PRESETS;
                if (ps[slot].used) {
                    patrol_idx = (slot + 1) % MAX_PTZ_PRESETS;
                    cfw_log("[PTZ] Patrol -> preset %d (%s)", slot + 1, ps[slot].name);
                    hw_ptz_preset_goto(slot);
                    break;
                }
            }
        }

        /* 0. Sample telemetry history every 5 seconds (120 samples = 10 min rolling charts) */
        if (last_hist_us == 0 || (now - last_hist_us >= 5000000ULL)) {
            last_hist_us = now;
            hw_status_t st;
            hw_read_status(&st);
            double fps[3] = {0}, kbps[3] = {0};
            for (int i = 0; i < 3; i++) channel_get_stats(i, &fps[i], &kbps[i], NULL, NULL, NULL);
            hist_sample_t s;
            s.ts = (uint32_t)time(NULL);
            s.temp_c = (float)st.temp_c[0];
            s.fps0 = (float)fps[0];
            s.fps1 = (float)fps[1];
            s.fps2 = (float)fps[2];
            s.kbps_total = (float)(kbps[0] + kbps[1] + kbps[2]);
            s.ram_avail_mb = (float)((double)st.mem_avail_kb / 1024.0);
            s.load_1m = (float)st.load_1m;
            s.cpu_pct = (float)st.cpu_pct;
            s.ldr = st.ldr;
            pthread_mutex_lock(&g_hist_lock);
            g_hist[g_hist_head] = s;
            g_hist_head = (g_hist_head + 1) % HISTORY_LEN;
            if (g_hist_count < HISTORY_LEN) g_hist_count++;
            pthread_mutex_unlock(&g_hist_lock);
        }

        /* 1. High-precision PTZ stop & hardware-counter commit (every 20ms while moving) */
        if (g_ptz_moving && !g_ptz_busy_goto) {
            int done = (g_ptz_stop_at_us > 0 && now >= g_ptz_stop_at_us);
            if (!done) {
                pthread_mutex_lock(&g_spi_lock);
                if (g_run_active && ptz_read_live_exec_cyc_locked() >= g_run_req_cyc) done = 1;
                pthread_mutex_unlock(&g_spi_lock);
            }
            if (done) {
                pthread_mutex_lock(&g_spi_lock);
                ptz_stop_and_commit_locked(1);
                pthread_mutex_unlock(&g_spi_lock);
            }
        }

        /* 2. Enforce user LED target (blocks zrt_app from turning White LED back ON) + Auto Day/Night LDR every 2s */
        if (now - last_ldr_us >= 2000000ULL) {
            last_ldr_us = now;
            if (g_led_target_pct >= 0) {
                int en_now = read_int_file(PWM_BASE "/enable", 0);
                int per_now = read_int_file(PWM_BASE "/period", PWM_PERIOD_DEFAULT);
                int dut_now = read_int_file(PWM_BASE "/duty_cycle", 0);
                int cur_pct = (en_now && per_now > 0) ? ((dut_now * 100 + per_now / 2) / per_now) : 0;
                if (cur_pct != g_led_target_pct) {
                    hw_set_led(g_led_target_pct);
                }
            }
            char mode[16];
            int d2n, n2d, cled;
            pthread_mutex_lock(&g_cfg_lock);
            snprintf(mode, sizeof(mode), "%s", g_cfg.night_mode);
            d2n = g_cfg.ldr_day2night;
            n2d = g_cfg.ldr_night2day;
            cled = g_cfg.color_night_led;
            pthread_mutex_unlock(&g_cfg_lock);

            if (strcmp(mode, "auto") == 0 || strcmp(mode, "color_night") == 0) {
                int ldr = read_int_file("/sys/class/gpadc/data", -1);
                if (ldr >= 0) {
                    int want_night = cur_night_state;
                    if (ldr <= d2n) want_night = 1;
                    else if (ldr >= n2d) want_night = 0;

                    if (want_night != -1 && want_night != cur_night_state) {
                        cur_night_state = want_night;
                        if (want_night) {
                            if (strcmp(mode, "color_night") == 0) {
                                hw_set_ir(0);
                                hw_set_ircut(1);
                                hw_set_led(cled > 0 ? cled : 60);
                            } else {
                                hw_set_led(0);
                                hw_set_ircut(0);
                                hw_set_ir(1);
                            }
                            cfw_log("[LDR] Switched to NIGHT (%s, ldr=%d)", mode, ldr);
                        } else {
                            hw_set_ir(0);
                            hw_set_led(0);
                            hw_set_ircut(1);
                            cfw_log("[LDR] Switched to DAY (ldr=%d)", ldr);
                        }
                    }
                }
            } else {
                cur_night_state = -1;
            }
        }

        /* 3. SD retention & proactive low-RAM cache reclaim every 30-60 seconds */
        if (now - last_sd_us >= 30000000ULL) {
            last_sd_us = now;
            hw_status_t rst;
            hw_read_status(&rst);
            if (rst.mem_avail_kb > 0 && rst.mem_avail_kb < 3500) {
                if (system("echo 3 > /proc/sys/vm/drop_caches 2>/dev/null") != 0) {}
                cfw_log("[OPT] Auto drop_caches triggered (low RAM: %d KB avail)", rst.mem_avail_kb);
            }
            int max_pct = 0;
            pthread_mutex_lock(&g_cfg_lock);
            max_pct = g_cfg.sd_max_pct;
            pthread_mutex_unlock(&g_cfg_lock);
            if (max_pct >= 50 && max_pct <= 98) {
                int del = 0;
                hw_cleanup_old_recordings(max_pct, &del);
                if (del > 0) cfw_log("[SD] Auto-cleaned %d old recording(s) (limit %d%%)", del, max_pct);
            }
        }

        usleep(g_ptz_moving ? 20000 : 250000);
    }
    return NULL;
}

void hw_init(void) {
    /* Sync initial hook state files from config and load PTZ state & presets */
    hw_set_recording(g_cfg.recording_enabled);
    hw_set_block_cloud(g_cfg.block_cloud);
    ptz_state_load();
    presets_load();
}

void hw_start_threads(void) {
    pthread_create(&g_hw_thread, NULL, hw_worker_thread, NULL);
}
