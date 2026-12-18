#ifndef IPC365_COMMON_H
#define IPC365_COMMON_H

#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <pthread.h>

#define CFW_VERSION     "1.0.0"
#define CFW_AUTHOR      "Pedro Henrique (@pedruhb)"
#define CFW_GITHUB_REPO "pedruhb/ipc365-v851se-ha-bridge"
#define CFW_GITHUB_URL  "https://github.com/pedruhb/ipc365-v851se-ha-bridge"

#define NUM_VIDEO_CHANNELS 3
#define CH_AUDIO 3
#define TOTAL_CHANNELS 4

#define MAX_SUBSCRIBERS 12
#define SUB_QUEUE_SLOTS 24
#define MAX_FRAME_SIZE  (384 * 1024)
#define MAX_PARAM_SIZE  512
#define HISTORY_LEN     120
#define MAX_PTZ_PRESETS 12

#define LIVE_SOCK_PATH   "/tmp/ipc365_live.sock"
#define REC_STATE_PATH   "/tmp/ipc365_rec.state"
#define CLOUD_BLOCK_PATH "/tmp/ipc365_block_cloud"
#define PRESETS_PATH     "/media/cfw/presets.json"
#define PTZ_STATE_PATH   "/media/cfw/ptz_state.json"
#define PID_FILE_PATH    "/tmp/ipc365d.pid"
#define LOG_FILE_PATH    "/tmp/ipc365d.log"

typedef struct {
    int used;
    char name[32];
    int pan;
    int tilt;
} ptz_preset_t;

typedef struct {
    int http_port;
    int rtsp_port;
    int onvif_enabled;

    /* Web login & API security */
    int web_auth_enabled;
    char web_user[64];
    char web_pass[64];
    char api_token[64];

    /* RTSP authentication */
    char rtsp_user[64];
    char rtsp_pass[64];

    /* Hardware & night mode */
    char night_mode[16];     /* "manual", "auto", "day", "night", "color_night" */
    int ldr_day2night;       /* default 900 */
    int ldr_night2day;       /* default 1600 */
    int color_night_led;     /* brightness 0..100 when color_night triggers */

    /* Recording & privacy */
    int recording_enabled;   /* 1 = record to SD, 0 = live only (via hook) */
    int block_cloud;         /* 1 = block external IPs in zrt_app */
    int sd_max_pct;          /* auto-clean old .264 if SD usage > pct (0=off) */
    int speaker_volume;      /* 0..100 software gain for speaker/siren/talkback (default 80) */

    /* Motion detection & alarm automation */
    int motion_enabled;
    int motion_sensitivity;  /* 1..100 (default 55) */
    int motion_cooldown_s;   /* default 15 */
    int motion_floodlight;   /* auto white LED at night on motion */
    int motion_floodlight_s; /* duration seconds (default 30) */
    int motion_siren;        /* alarm armed: trigger speaker siren on motion */
    char motion_webhook[256];

    /* PTZ patrol */
    int ptz_patrol_enabled;
    int ptz_patrol_interval_s; /* default 60 */

    /* GitHub OTA Auto-Update (toggleable) */
    int auto_update_enabled;
    int auto_update_interval_h; /* default 12 */
    char github_repo[128];

    /* MQTT Home Assistant Auto-Discovery */
    int mqtt_enabled;
    char mqtt_host[128];
    int mqtt_port;
    char mqtt_user[64];
    char mqtt_pass[64];
    char mqtt_prefix[64];    /* default "ipc365_cfw" */
    char device_name[64];    /* default "Câmera 3 Lentes IPC365" */
    char config_path[256];
} cfw_config_t;

typedef struct {
    uint32_t ts;
    float temp_c;
    float fps0;
    float fps1;
    float fps2;
    float kbps_total;
    float ram_avail_mb;
    float load_1m;
    float cpu_pct;
    int ldr;
} hist_sample_t;

typedef struct {
    uint8_t *data;
    size_t len;
    uint32_t cam_ts;
    uint64_t mono_us;
    uint8_t is_keyframe;
    uint8_t channel;
} frame_pkt_t;

typedef struct {
    int active;
    int channel;
    int wait_kf;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    frame_pkt_t slots[SUB_QUEUE_SLOTS];
    int head;
    int tail;
    int count;
    int dropped;
} stream_sub_t;

typedef struct {
    int ch;
    pthread_mutex_t lock;

    /* Cached SPS / PPS for RTSP SDP */
    uint8_t sps[MAX_PARAM_SIZE];
    size_t sps_len;
    uint8_t pps[MAX_PARAM_SIZE];
    size_t pps_len;

    /* Cached last keyframe (Annex-B SPS+PPS+IDR) for instant join */
    uint8_t *last_kf;
    size_t last_kf_len;
    size_t last_kf_cap;
    uint32_t last_kf_ts;
    uint64_t last_kf_us;

    /* Stats */
    uint64_t total_frames;
    uint64_t total_keyframes;
    uint64_t last_frame_us;
    uint32_t last_cam_ts;

    /* Sliding window for FPS/kbps (1-second buckets, 5s window) */
    uint32_t win_frames[5];
    uint32_t win_bytes[5];
    uint64_t win_sec[5];
    double fps;
    double kbps;

    stream_sub_t *subs[MAX_SUBSCRIBERS];
} channel_hub_t;

typedef struct {
    int ldr;
    int pwm_enable;
    int pwm_duty;
    int pwm_period;
    int led_pct;
    int ir_on;
    int ircut_day; /* 1=day, 0=night, -1=unknown */
    double temp_c[3];
    int mem_total_kb;
    int mem_free_kb;
    int mem_avail_kb;
    double load_1m;
    double load_5m;
    double cpu_pct;
    double uptime_s;
    int wifi_rssi;
    int wifi_link;
    char ip_addr[32];
    char mac_addr[32];
    uint64_t sd_total_mb;
    uint64_t sd_used_mb;
    uint64_t sd_free_mb;
    int sd_used_pct;
    char sd_fs[16]; /* "vfat" or "fuse" */
    int zrt_lean_mode;
    char active_file[128];
    uint64_t active_file_bytes;
    char last_motion[128];
    int motion_active;
    int motion_lens;
    uint32_t motion_count;
    int siren_active;
    int ptz_pan;
    int ptz_tilt;
    int ptz_moving;
    int ptz_calibrated;
    int zrt_pid;
    int daemon_pid;
    int hook_connected;
    char source_mode[24]; /* "live_hook" or "sd_tail" */
} hw_status_t;

/* Global state */
extern volatile int g_running;
extern cfw_config_t g_cfg;
extern pthread_mutex_t g_cfg_lock;
extern channel_hub_t g_channels[TOTAL_CHANNELS];

/* Utility */
uint64_t monotonic_us(void);
void cfw_log(const char *fmt, ...);
void gen_random_hex(char *out, size_t bytes);
void config_set_defaults(cfw_config_t *c, const char *path);
int config_load(cfw_config_t *c, const char *path);
int config_save(const cfw_config_t *c);
size_t base64_encode(const uint8_t *in, size_t len, char *out, size_t out_cap);

/* Stream hub */
void stream_hub_init(void);
void stream_hub_start(void);
void stream_hub_stop(void);
stream_sub_t *stream_subscribe(int ch);
void stream_unsubscribe(stream_sub_t *sub);
int stream_sub_pop(stream_sub_t *sub, frame_pkt_t *out, int timeout_ms);
int stream_hub_is_hook_active(void);
void stream_hub_get_active_file(char *out, size_t cap, uint64_t *bytes_out);
int channel_get_sps_pps_b64(int ch, char *sps_b64, size_t sps_cap, char *pps_b64, size_t pps_cap, char *profile_hex, size_t prof_cap);
int channel_get_stats(int ch, double *fps, double *kbps, uint64_t *frames, uint64_t *kfs, int *clients);

/* Hardware control, PTZ presets, motion, & telemetry history */
void hw_init(void);
void hw_start_threads(void);
int hw_ptz_move(const char *dir, int steps, int speed, int hold);
int hw_ptz_stop(void);
void hw_ptz_set_home(void);
void hw_ptz_get_position(int *pan, int *tilt, int *moving, int *calibrated);
int hw_ptz_get_presets(ptz_preset_t *out, int max_out);
int hw_ptz_preset_find_by_name(const char *name);
int hw_ptz_preset_save(int slot, const char *name);
int hw_ptz_preset_save_ex(int slot, const char *name, int use_custom, int pan, int tilt);
int hw_ptz_preset_goto(int slot);
int hw_ptz_preset_goto_ex(int slot, int speed);
int hw_ptz_preset_delete(int slot);
int hw_ptz_goto_abs(int pan, int tilt, int speed);
int hw_ptz_goto_home(void);
int hw_ptz_calibrate(void);
int hw_set_led(int pct);
int hw_set_ir(int on);
int hw_set_ircut(int day);
int hw_set_recording(int enabled);
int hw_set_block_cloud(int enabled);
int hw_get_recording(void);
int hw_get_block_cloud(void);
void hw_read_status(hw_status_t *st);
int hw_get_history(hist_sample_t *out, int max_out);
int hw_cleanup_coredumps(uint64_t *freed_bytes);
int hw_cleanup_old_recordings(int target_pct, int *deleted_files);
typedef struct {
    int flip_180;      /* 1 = VisualAngle 90 (ceiling), 0 = VisualAngle 270 (normal) */
    int power_freq;    /* 60 (Brazil/US) or 50 (EU) */
    int wdr_backlight; /* 0 or 1 */
    int mic_volume;    /* 0..100 */
    char wifi_ssid[64];
} zrt_image_cfg_t;

int hw_optimize_ram(int *freed_kb_out);
int hw_get_zrt_lean_mode(void);
int hw_set_zrt_lean_mode(int enable);
void hw_get_image_cfg(zrt_image_cfg_t *out);
int hw_set_image_cfg(int flip_180, int power_freq, int wdr_backlight, int mic_volume);
int hw_set_wifi_cfg(const char *ssid, const char *key);
int hw_set_system_time(int64_t epoch_sec);
int hw_purge_recordings(int keep_today, int *deleted_files);
void hw_notify_frame_size(int ch, size_t len, int is_kf);

/* Audio speaker / siren / TTS */
void audio_init(void);
int audio_siren_set(int on, int duration_s);
int audio_siren_is_active(void);
int audio_play_builtin(const char *name);
int audio_play_wav_bytes(const uint8_t *data, size_t len);

/* Snapshot raw keyframe helper */
int stream_get_last_keyframe(int ch, uint8_t *out, size_t cap);

/* Zero-transcode Fragmented MP4 muxer (live + recordings) */
void mp4_serve_live(int sock, int ch);
void mp4_serve_recording(int sock, const char *rel_path, int ch, int pos_pct, int as_download);

typedef struct {
    char latest_ver[32];
    char download_url[512];
    char state[24];
    char msg[192];
    int update_available;
    uint32_t last_check_ts;
} ota_status_t;

/* GitHub HTTPS OTA auto-updater */
void ota_github_start(void);
int ota_github_check(int allow_auto_install);
int ota_github_install(void);
void ota_github_get_status(ota_status_t *out);

/* ONVIF Profile S + PTZ + WS-Discovery */
int onvif_discovery_start(void);
int onvif_handle_http(int sock, const char *path, const char *body, const char *host_hdr);

/* Servers */
int rtsp_server_start(int port);
int http_server_start(int port);
int mqtt_client_start(void);
void mqtt_trigger_reconnect(void);
void mqtt_publish_state_now(void);

#endif /* IPC365_COMMON_H */
