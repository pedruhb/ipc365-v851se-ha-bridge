#include "ipc365_common.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

volatile int g_running = 1;
cfw_config_t g_cfg;
pthread_mutex_t g_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

uint64_t monotonic_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

void cfw_log(const char *fmt, ...) {
    pthread_mutex_lock(&g_log_lock);
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char tbuf[32];
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tm_now);

    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[%s] ", tbuf);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    fflush(stderr);
    va_end(ap);

    FILE *fp = fopen(LOG_FILE_PATH, "a");
    if (fp) {
        fseek(fp, 0, SEEK_END);
        if (ftell(fp) > 262144L) {
            fclose(fp);
            fp = fopen(LOG_FILE_PATH, "w");
        }
        if (fp) {
            va_start(ap, fmt);
            fprintf(fp, "[%s] ", tbuf);
            vfprintf(fp, fmt, ap);
            fprintf(fp, "\n");
            va_end(ap);
            fclose(fp);
        }
    }
    pthread_mutex_unlock(&g_log_lock);
}

size_t base64_encode(const uint8_t *in, size_t len, char *out, size_t out_cap) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0, o = 0;
    while (i < len && o + 4 < out_cap) {
        uint32_t a = in[i++];
        uint32_t b = (i < len) ? in[i++] : 0;
        uint32_t c = (i < len) ? in[i++] : 0;
        size_t rem = len - (i - ((i <= len) ? 0 : 0));
        (void)rem;
        uint32_t triple = (a << 16) | (b << 8) | c;
        out[o++] = tbl[(triple >> 18) & 0x3F];
        out[o++] = tbl[(triple >> 12) & 0x3F];
        out[o++] = tbl[(triple >> 6) & 0x3F];
        out[o++] = tbl[triple & 0x3F];
    }
    size_t mod = len % 3;
    if (mod == 1 && o >= 2) { out[o - 1] = '='; out[o - 2] = '='; }
    else if (mod == 2 && o >= 1) { out[o - 1] = '='; }
    if (o < out_cap) out[o] = '\0';
    return o;
}

void gen_random_hex(char *out, size_t bytes) {
    static const char hx[] = "0123456789abcdef";
    uint8_t buf[32];
    if (bytes > sizeof(buf)) bytes = sizeof(buf);
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        if (read(fd, buf, bytes) != (ssize_t)bytes) {
            for (size_t i = 0; i < bytes; i++) buf[i] = (uint8_t)(rand() & 0xFF);
        }
        close(fd);
    } else {
        srand((unsigned int)(time(NULL) ^ getpid()));
        for (size_t i = 0; i < bytes; i++) buf[i] = (uint8_t)(rand() & 0xFF);
    }
    for (size_t i = 0; i < bytes; i++) {
        out[i * 2]     = hx[(buf[i] >> 4) & 0x0F];
        out[i * 2 + 1] = hx[buf[i] & 0x0F];
    }
    out[bytes * 2] = '\0';
}

void config_set_defaults(cfw_config_t *c, const char *path) {
    memset(c, 0, sizeof(*c));
    c->http_port = 80;
    c->rtsp_port = 554;
    c->onvif_enabled = 1;
    c->web_auth_enabled = 1;
    snprintf(c->web_user, sizeof(c->web_user), "admin");
    snprintf(c->web_pass, sizeof(c->web_pass), "ipc365");
    gen_random_hex(c->api_token, 16);
    snprintf(c->night_mode, sizeof(c->night_mode), "manual");
    c->ldr_day2night = 900;
    c->ldr_night2day = 1600;
    c->color_night_led = 60;
    c->recording_enabled = 1;
    c->block_cloud = 0;
    c->sd_max_pct = 90;
    c->speaker_volume = 80;
    c->motion_enabled = 1;
    c->motion_sensitivity = 55;
    c->motion_cooldown_s = 15;
    c->motion_floodlight = 0;
    c->motion_floodlight_s = 30;
    c->motion_siren = 0;
    c->ptz_patrol_enabled = 0;
    c->ptz_patrol_interval_s = 60;
    c->auto_update_enabled = 1;
    c->auto_update_interval_h = 12;
    snprintf(c->github_repo, sizeof(c->github_repo), "%s", CFW_GITHUB_REPO);
    c->mqtt_enabled = 0;
    c->mqtt_port = 1883;
    snprintf(c->mqtt_prefix, sizeof(c->mqtt_prefix), "ipc365_cfw");
    snprintf(c->device_name, sizeof(c->device_name), "Câmera 3 Lentes IPC365");
    snprintf(c->config_path, sizeof(c->config_path), "%s", path ? path : "/media/cfw/config.json");
}

static void cfg_parse_str(const char *buf, const char *key, char *out, size_t cap) {
    char pat[80];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(buf, pat);
    if (!p) return;
    p = strchr(p + strlen(pat), ':');
    if (!p) return;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < cap) {
        if (*p == '\\' && p[1]) p++;
        out[i++] = *p++;
    }
    out[i] = '\0';
}

static void cfg_parse_int(const char *buf, const char *key, int *out) {
    char pat[80];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(buf, pat);
    if (!p) return;
    p = strchr(p + strlen(pat), ':');
    if (!p) return;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, "true", 4) == 0) { *out = 1; return; }
    if (strncmp(p, "false", 5) == 0) { *out = 0; return; }
    if (*p == '-' || isdigit((unsigned char)*p)) *out = atoi(p);
}

int config_load(cfw_config_t *c, const char *path) {
    config_set_defaults(c, path);
    FILE *fp = fopen(c->config_path, "r");
    if (!fp) return -1;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = '\0';

    cfg_parse_int(buf, "http_port", &c->http_port);
    cfg_parse_int(buf, "rtsp_port", &c->rtsp_port);
    cfg_parse_int(buf, "onvif_enabled", &c->onvif_enabled);
    cfg_parse_int(buf, "web_auth_enabled", &c->web_auth_enabled);
    cfg_parse_str(buf, "web_user", c->web_user, sizeof(c->web_user));
    cfg_parse_str(buf, "web_pass", c->web_pass, sizeof(c->web_pass));
    cfg_parse_str(buf, "api_token", c->api_token, sizeof(c->api_token));
    if (!c->api_token[0]) gen_random_hex(c->api_token, 16);
    cfg_parse_str(buf, "rtsp_user", c->rtsp_user, sizeof(c->rtsp_user));
    cfg_parse_str(buf, "rtsp_pass", c->rtsp_pass, sizeof(c->rtsp_pass));
    cfg_parse_str(buf, "night_mode", c->night_mode, sizeof(c->night_mode));
    cfg_parse_int(buf, "ldr_day2night", &c->ldr_day2night);
    cfg_parse_int(buf, "ldr_night2day", &c->ldr_night2day);
    cfg_parse_int(buf, "color_night_led", &c->color_night_led);
    cfg_parse_int(buf, "recording_enabled", &c->recording_enabled);
    cfg_parse_int(buf, "block_cloud", &c->block_cloud);
    cfg_parse_int(buf, "sd_max_pct", &c->sd_max_pct);
    cfg_parse_int(buf, "speaker_volume", &c->speaker_volume);
    if (c->speaker_volume < 0) c->speaker_volume = 0;
    if (c->speaker_volume > 100) c->speaker_volume = 100;
    cfg_parse_int(buf, "motion_enabled", &c->motion_enabled);
    cfg_parse_int(buf, "motion_sensitivity", &c->motion_sensitivity);
    cfg_parse_int(buf, "motion_cooldown_s", &c->motion_cooldown_s);
    cfg_parse_int(buf, "motion_floodlight", &c->motion_floodlight);
    cfg_parse_int(buf, "motion_floodlight_s", &c->motion_floodlight_s);
    cfg_parse_int(buf, "motion_siren", &c->motion_siren);
    cfg_parse_str(buf, "motion_webhook", c->motion_webhook, sizeof(c->motion_webhook));
    cfg_parse_int(buf, "ptz_patrol_enabled", &c->ptz_patrol_enabled);
    cfg_parse_int(buf, "ptz_patrol_interval_s", &c->ptz_patrol_interval_s);
    cfg_parse_int(buf, "auto_update_enabled", &c->auto_update_enabled);
    cfg_parse_int(buf, "auto_update_interval_h", &c->auto_update_interval_h);
    cfg_parse_str(buf, "github_repo", c->github_repo, sizeof(c->github_repo));
    if (!c->github_repo[0]) snprintf(c->github_repo, sizeof(c->github_repo), "%s", CFW_GITHUB_REPO);
    cfg_parse_int(buf, "mqtt_enabled", &c->mqtt_enabled);
    cfg_parse_str(buf, "mqtt_host", c->mqtt_host, sizeof(c->mqtt_host));
    cfg_parse_int(buf, "mqtt_port", &c->mqtt_port);
    cfg_parse_str(buf, "mqtt_user", c->mqtt_user, sizeof(c->mqtt_user));
    cfg_parse_str(buf, "mqtt_pass", c->mqtt_pass, sizeof(c->mqtt_pass));
    cfg_parse_str(buf, "mqtt_prefix", c->mqtt_prefix, sizeof(c->mqtt_prefix));
    cfg_parse_str(buf, "device_name", c->device_name, sizeof(c->device_name));
    return 0;
}

int config_save(const cfw_config_t *c) {
    /* Note: allwin_fuse on /media does not support atomic rename() over existing/new files;
     * write directly and fsync() so settings persist cleanly on FAT32/FUSE. */
    FILE *fp = fopen(c->config_path, "w");
    if (!fp) return -1;
    fprintf(fp,
        "{\n"
        "  \"http_port\": %d,\n"
        "  \"rtsp_port\": %d,\n"
        "  \"onvif_enabled\": %d,\n"
        "  \"web_auth_enabled\": %d,\n"
        "  \"web_user\": \"%s\",\n"
        "  \"web_pass\": \"%s\",\n"
        "  \"api_token\": \"%s\",\n"
        "  \"rtsp_user\": \"%s\",\n"
        "  \"rtsp_pass\": \"%s\",\n"
        "  \"night_mode\": \"%s\",\n"
        "  \"ldr_day2night\": %d,\n"
        "  \"ldr_night2day\": %d,\n"
        "  \"color_night_led\": %d,\n"
        "  \"recording_enabled\": %d,\n"
        "  \"block_cloud\": %d,\n"
        "  \"sd_max_pct\": %d,\n"
        "  \"speaker_volume\": %d,\n"
        "  \"motion_enabled\": %d,\n"
        "  \"motion_sensitivity\": %d,\n"
        "  \"motion_cooldown_s\": %d,\n"
        "  \"motion_floodlight\": %d,\n"
        "  \"motion_floodlight_s\": %d,\n"
        "  \"motion_siren\": %d,\n"
        "  \"motion_webhook\": \"%s\",\n"
        "  \"ptz_patrol_enabled\": %d,\n"
        "  \"ptz_patrol_interval_s\": %d,\n"
        "  \"auto_update_enabled\": %d,\n"
        "  \"auto_update_interval_h\": %d,\n"
        "  \"github_repo\": \"%s\",\n"
        "  \"mqtt_enabled\": %d,\n"
        "  \"mqtt_host\": \"%s\",\n"
        "  \"mqtt_port\": %d,\n"
        "  \"mqtt_user\": \"%s\",\n"
        "  \"mqtt_pass\": \"%s\",\n"
        "  \"mqtt_prefix\": \"%s\",\n"
        "  \"device_name\": \"%s\"\n"
        "}\n",
        c->http_port, c->rtsp_port, c->onvif_enabled,
        c->web_auth_enabled, c->web_user, c->web_pass, c->api_token,
        c->rtsp_user, c->rtsp_pass,
        c->night_mode, c->ldr_day2night, c->ldr_night2day, c->color_night_led,
        c->recording_enabled, c->block_cloud, c->sd_max_pct, c->speaker_volume,
        c->motion_enabled, c->motion_sensitivity, c->motion_cooldown_s,
        c->motion_floodlight, c->motion_floodlight_s, c->motion_siren, c->motion_webhook,
        c->ptz_patrol_enabled, c->ptz_patrol_interval_s,
        c->auto_update_enabled, c->auto_update_interval_h, c->github_repo,
        c->mqtt_enabled, c->mqtt_host, c->mqtt_port, c->mqtt_user, c->mqtt_pass,
        c->mqtt_prefix, c->device_name);
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    return 0;
}

static void on_signal(int sig) {
    (void)sig;
    g_running = 0;
}

int main(int argc, char **argv) {
    const char *cfg_path = "/media/cfw/config.json";
    int http_override = 0, rtsp_override = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) cfg_path = argv[++i];
        else if (strcmp(argv[i], "--http-port") == 0 && i + 1 < argc) http_override = atoi(argv[++i]);
        else if (strcmp(argv[i], "--rtsp-port") == 0 && i + 1 < argc) rtsp_override = atoi(argv[++i]);
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    FILE *pf = fopen(PID_FILE_PATH, "w");
    if (pf) { fprintf(pf, "%d\n", (int)getpid()); fclose(pf); }
    /* Always keep ipc365d lower priority than zrt_app for Linux OOM killer (even after OTA restarts) */
    FILE *of = fopen("/proc/self/oom_score_adj", "w");
    if (of) { fprintf(of, "500\n"); fclose(of); }

    if (config_load(&g_cfg, cfg_path) != 0) {
        cfw_log("[CFW] Config not found at %s, creating defaults", cfg_path);
        config_save(&g_cfg);
    }
    if (http_override > 0) g_cfg.http_port = http_override;
    if (rtsp_override > 0) g_cfg.rtsp_port = rtsp_override;

    cfw_log("=== IPC365-CFW v%s starting (HTTP :%d | RTSP :%d) ===",
            CFW_VERSION, g_cfg.http_port, g_cfg.rtsp_port);

    stream_hub_init();
    hw_init();
    audio_init();

    stream_hub_start();
    hw_start_threads();
    rtsp_server_start(g_cfg.rtsp_port);
    http_server_start(g_cfg.http_port);
    onvif_discovery_start();
    mqtt_client_start();
    ota_github_start();

    while (g_running) {
        sleep(1);
    }

    cfw_log("[CFW] Shutting down cleanly...");
    hw_ptz_stop();
    unlink(PID_FILE_PATH);
    return 0;
}
