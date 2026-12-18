#include "ipc365_common.h"
#include "web_ui.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int g_http_port = 80;
static pthread_t g_http_thread;

/* Lightweight in-memory session table (up to 8 concurrent browser logins) */
#define MAX_SESSIONS 8
typedef struct {
    char token[40];
    time_t expires;
} web_session_t;

static pthread_mutex_t g_sess_lock = PTHREAD_MUTEX_INITIALIZER;
static web_session_t g_sessions[MAX_SESSIONS];

static void session_create(char *out_tok, size_t cap) {
    char tok[40];
    gen_random_hex(tok, 16);
    time_t now = time(NULL);
    pthread_mutex_lock(&g_sess_lock);
    int slot = 0;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (!g_sessions[i].token[0] || g_sessions[i].expires < now) { slot = i; break; }
        if (g_sessions[i].expires < g_sessions[slot].expires) slot = i;
    }
    snprintf(g_sessions[slot].token, sizeof(g_sessions[slot].token), "%s", tok);
    g_sessions[slot].expires = now + 7 * 86400;
    pthread_mutex_unlock(&g_sess_lock);
    snprintf(out_tok, cap, "%s", tok);
}

static int session_valid(const char *tok) {
    if (!tok || strlen(tok) < 16) return 0;
    time_t now = time(NULL);
    int ok = 0;
    pthread_mutex_lock(&g_sess_lock);
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (g_sessions[i].token[0] && g_sessions[i].expires >= now &&
            strcmp(g_sessions[i].token, tok) == 0) {
            ok = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_sess_lock);
    return ok;
}

static void session_destroy(const char *tok) {
    if (!tok || !tok[0]) return;
    pthread_mutex_lock(&g_sess_lock);
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (strcmp(g_sessions[i].token, tok) == 0) {
            g_sessions[i].token[0] = '\0';
            g_sessions[i].expires = 0;
        }
    }
    pthread_mutex_unlock(&g_sess_lock);
}

static void session_clear_all(void) {
    pthread_mutex_lock(&g_sess_lock);
    memset(g_sessions, 0, sizeof(g_sessions));
    pthread_mutex_unlock(&g_sess_lock);
}

static int http_send_all(int sock, const uint8_t *buf, size_t len, int timeout_ms) {
    size_t sent = 0;
    while (sent < len && g_running) {
        struct pollfd pfd = { .fd = sock, .events = POLLOUT };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr <= 0) {
            if (pr < 0 && errno == EINTR) continue;
            return -1;
        }
        ssize_t n = send(sock, buf + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)n;
    }
    return (sent == len) ? 0 : -1;
}

static void http_send_resp_extra(int sock, int code, const char *status, const char *ctype,
                                 const char *extra_hdr, const char *body, size_t blen) {
    char hdr[768];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Cache-Control: no-store\r\n"
        "%s"
        "Connection: close\r\n\r\n",
        code, status, ctype, blen, extra_hdr ? extra_hdr : "");
    http_send_all(sock, (uint8_t *)hdr, (size_t)hlen, 2000);
    if (body && blen > 0) http_send_all(sock, (const uint8_t *)body, blen, 4000);
}

static void http_send_resp(int sock, int code, const char *status, const char *ctype,
                           const char *body, size_t blen) {
    http_send_resp_extra(sock, code, status, ctype, NULL, body, blen);
}

static void http_send_json(int sock, int code, const char *json) {
    http_send_resp(sock, code, code == 200 ? "OK" : (code == 401 ? "Unauthorized" : "Error"),
                   "application/json; charset=utf-8", json, strlen(json));
}

static int get_http_header(const char *req, const char *name, char *out, size_t cap) {
    size_t nlen = strlen(name);
    const char *p = req;
    const char *hend = strstr(req, "\r\n\r\n");
    while (p && (!hend || p < hend)) {
        if (strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char *v = p + nlen + 1;
            while (*v == ' ' || *v == '\t') v++;
            const char *eol = strstr(v, "\r\n");
            size_t len = eol ? (size_t)(eol - v) : strlen(v);
            if (len >= cap) len = cap - 1;
            memcpy(out, v, len);
            out[len] = '\0';
            return 1;
        }
        const char *next = strstr(p, "\r\n");
        if (!next) break;
        p = next + 2;
    }
    return 0;
}

static int extract_cookie_sid(const char *req, char *out, size_t cap) {
    char ck[512];
    if (!get_http_header(req, "Cookie", ck, sizeof(ck))) return 0;
    const char *p = strstr(ck, "cfw_sid=");
    if (!p) return 0;
    p += 8;
    size_t i = 0;
    while (*p && *p != ';' && *p != ' ' && i + 1 < cap) out[i++] = *p++;
    out[i] = '\0';
    return i > 0;
}

static int check_http_auth(const char *req, const char *query) {
    cfw_config_t c;
    pthread_mutex_lock(&g_cfg_lock);
    c = g_cfg;
    pthread_mutex_unlock(&g_cfg_lock);

    if (!c.web_auth_enabled) return 1;

    /* 1. Session cookie */
    char sid[48];
    if (extract_cookie_sid(req, sid, sizeof(sid)) && session_valid(sid)) return 1;

    /* 2. X-API-Key header */
    char key[128];
    if (get_http_header(req, "X-API-Key", key, sizeof(key)) && c.api_token[0] &&
        strcmp(key, c.api_token) == 0) {
        return 1;
    }

    /* 3. ?token= query param */
    if (query && c.api_token[0]) {
        const char *tp = strstr(query, "token=");
        if (tp) {
            tp += 6;
            size_t tl = strlen(c.api_token);
            if (strncmp(tp, c.api_token, tl) == 0 && (tp[tl] == '\0' || tp[tl] == '&')) {
                return 1;
            }
        }
    }

    /* 4. HTTP Basic Authorization */
    char auth[256];
    if (get_http_header(req, "Authorization", auth, sizeof(auth)) &&
        strncasecmp(auth, "Basic ", 6) == 0) {
        char raw[140], exp[256];
        snprintf(raw, sizeof(raw), "%s:%s", c.web_user, c.web_pass);
        base64_encode((const uint8_t *)raw, strlen(raw), exp, sizeof(exp));
        if (strcmp(auth + 6, exp) == 0) return 1;
    }

    return 0;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static int get_query_param(const char *query, const char *key, char *out, size_t cap) {
    if (!query || !key || !out || cap == 0) return 0;
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *v = p + klen + 1;
            size_t i = 0;
            while (*v && *v != '&' && i + 1 < cap) {
                if (*v == '%' && v[1] && v[2]) {
                    int h1 = hex_val(v[1]), h2 = hex_val(v[2]);
                    if (h1 >= 0 && h2 >= 0) {
                        out[i++] = (char)((h1 << 4) | h2);
                        v += 3;
                        continue;
                    }
                } else if (*v == '+') {
                    out[i++] = ' ';
                    v++;
                    continue;
                }
                out[i++] = *v++;
            }
            out[i] = '\0';
            return 1;
        }
        const char *amp = strchr(p, '&');
        if (!amp) break;
        p = amp + 1;
    }
    return 0;
}

/* Tiny JSON extractors */
static int json_get_str(const char *json, const char *key, char *out, size_t cap) {
    char pat[80];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p = strchr(p + strlen(pat), ':');
    if (!p) return 0;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return 0;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < cap) {
        if (*p == '\\' && p[1]) p++;
        out[i++] = *p++;
    }
    out[i] = '\0';
    return 1;
}

static int json_get_int(const char *json, const char *key, int *out) {
    char pat[80];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p = strchr(p + strlen(pat), ':');
    if (!p) return 0;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, "true", 4) == 0) { *out = 1; return 1; }
    if (strncmp(p, "false", 5) == 0) { *out = 0; return 1; }
    if (*p != '-' && !isdigit((unsigned char)*p)) return 0;
    *out = atoi(p);
    return 1;
}

/* ---- Lightweight MPEG-TS muxer in C for /stream/camX.ts ---- */
typedef struct {
    uint8_t cc_pat;
    uint8_t cc_pmt;
    uint8_t cc_vid;
    uint64_t pts;
    uint64_t last_pat_us;
} ts_state_t;

static uint32_t mpeg_crc32(const uint8_t *d, size_t len) {
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)d[i] << 24;
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x80000000U) ? ((crc << 1) ^ 0x04C11DB7U) : (crc << 1);
        }
    }
    return crc;
}

static int ts_send_pat_pmt(int sock, ts_state_t *ts) {
    uint8_t pkt[188 * 2];
    memset(pkt, 0xFF, sizeof(pkt));

    uint8_t *p = pkt;
    p[0] = 0x47; p[1] = 0x40; p[2] = 0x00; p[3] = (uint8_t)(0x10 | (ts->cc_pat++ & 0x0F));
    p[4] = 0x00;
    uint8_t pat_sec[12] = {0x00, 0xB0, 0x0D, 0x00, 0x01, 0xC1, 0x00, 0x00, 0x00, 0x01, 0xF0, 0x00};
    memcpy(p + 5, pat_sec, 12);
    uint32_t crc = mpeg_crc32(pat_sec, 12);
    p[17] = (uint8_t)(crc >> 24); p[18] = (uint8_t)(crc >> 16);
    p[19] = (uint8_t)(crc >> 8);  p[20] = (uint8_t)(crc & 0xFF);

    uint8_t *m = pkt + 188;
    m[0] = 0x47; m[1] = 0x50; m[2] = 0x00; m[3] = (uint8_t)(0x10 | (ts->cc_pmt++ & 0x0F));
    m[4] = 0x00;
    uint8_t pmt_sec[17] = {0x02, 0xB0, 0x12, 0x00, 0x01, 0xC1, 0x00, 0x00,
                           0xE1, 0x00, 0xF0, 0x00, 0x1B, 0xE1, 0x00, 0xF0, 0x00};
    memcpy(m + 5, pmt_sec, 17);
    crc = mpeg_crc32(pmt_sec, 17);
    m[22] = (uint8_t)(crc >> 24); m[23] = (uint8_t)(crc >> 16);
    m[24] = (uint8_t)(crc >> 8);  m[25] = (uint8_t)(crc & 0xFF);

    return http_send_all(sock, pkt, sizeof(pkt), 2500);
}

static int ts_send_video_frame(int sock, ts_state_t *ts, const frame_pkt_t *f) {
    uint64_t now = monotonic_us();
    if (f->is_keyframe || (now - ts->last_pat_us >= 500000ULL)) {
        if (ts_send_pat_pmt(sock, ts) != 0) return -1;
        ts->last_pat_us = now;
    }

    uint64_t pts = ts->pts;
    ts->pts += 6000ULL;
    uint8_t pes[20];
    pes[0] = 0x00; pes[1] = 0x00; pes[2] = 0x01; pes[3] = 0xE0;
    pes[4] = 0x00; pes[5] = 0x00;
    pes[6] = 0x80; pes[7] = 0x80;
    pes[8] = 0x05;
    pes[9]  = (uint8_t)(0x21 | (((pts >> 30) & 0x07) << 1));
    pes[10] = (uint8_t)((pts >> 22) & 0xFF);
    pes[11] = (uint8_t)(0x01 | (((pts >> 15) & 0x7F) << 1));
    pes[12] = (uint8_t)((pts >> 7) & 0xFF);
    pes[13] = (uint8_t)(0x01 | ((pts & 0x7F) << 1));
    pes[14] = 0x00; pes[15] = 0x00; pes[16] = 0x00; pes[17] = 0x01; pes[18] = 0x09; pes[19] = 0xF0;

    size_t total = sizeof(pes) + f->len;
    size_t off = 0;
    int first = 1;
    uint8_t out[188 * 16];
    size_t out_used = 0;

    while (off < total) {
        uint8_t *p = out + out_used;
        size_t rem = total - off;
        int need_pcr = first;
        size_t af_len = need_pcr ? 8 : 0;
        size_t max_pay = 188 - 4 - af_len;
        size_t take = (rem < max_pay) ? rem : max_pay;
        size_t pad = max_pay - take;

        p[0] = 0x47;
        p[1] = (uint8_t)(first ? 0x41 : 0x01);
        p[2] = 0x00;
        int has_af = (af_len > 0 || pad > 0);
        p[3] = (uint8_t)((has_af ? 0x30 : 0x10) | (ts->cc_vid++ & 0x0F));
        size_t pos = 4;

        if (has_af) {
            size_t total_af = af_len + pad;
            if (total_af == 1) {
                p[pos++] = 0;
            } else {
                p[pos++] = (uint8_t)(total_af - 1);
                p[pos++] = (uint8_t)((need_pcr ? 0x10 : 0x00) | ((first && f->is_keyframe) ? 0x40 : 0x00));
                if (need_pcr) {
                    uint64_t pcr = (pts > 3000) ? (pts - 3000) : 0;
                    p[pos++] = (uint8_t)((pcr >> 25) & 0xFF);
                    p[pos++] = (uint8_t)((pcr >> 17) & 0xFF);
                    p[pos++] = (uint8_t)((pcr >> 9) & 0xFF);
                    p[pos++] = (uint8_t)((pcr >> 1) & 0xFF);
                    p[pos++] = (uint8_t)(((pcr & 1) << 7) | 0x7E);
                    p[pos++] = 0x00;
                }
                size_t stuff = (4 + total_af) - pos;
                if (stuff > 0) { memset(p + pos, 0xFF, stuff); pos += stuff; }
            }
        }

        size_t copied = 0;
        while (copied < take) {
            if (off < sizeof(pes)) {
                size_t c = sizeof(pes) - off;
                if (c > take - copied) c = take - copied;
                memcpy(p + pos + copied, pes + off, c);
                off += c; copied += c;
            } else {
                size_t foff = off - sizeof(pes);
                size_t c = take - copied;
                memcpy(p + pos + copied, f->data + foff, c);
                off += c; copied += c;
            }
        }

        first = 0;
        out_used += 188;
        if (out_used == sizeof(out)) {
            if (http_send_all(sock, out, out_used, 2500) != 0) return -1;
            out_used = 0;
        }
    }
    if (out_used > 0 && http_send_all(sock, out, out_used, 2500) != 0) return -1;
    return 0;
}

static void serve_h264_stream(int sock, int ch, int as_ts) {
    const char *hdr = as_ts
        ? "HTTP/1.1 200 OK\r\nContent-Type: video/mp2t\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"
        : "HTTP/1.1 200 OK\r\nContent-Type: video/h264\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
    if (http_send_all(sock, (const uint8_t *)hdr, strlen(hdr), 2000) != 0) return;

    stream_sub_t *sub = stream_subscribe(ch);
    if (!sub) return;

    static const uint8_t aud[6] = {0x00, 0x00, 0x00, 0x01, 0x09, 0xF0};
    ts_state_t ts;
    memset(&ts, 0, sizeof(ts));
    ts.pts = 90000ULL;

    while (g_running) {
        frame_pkt_t pkt;
        int rc = stream_sub_pop(sub, &pkt, 1000);
        if (rc == 1) {
            int s = as_ts ? ts_send_video_frame(sock, &ts, &pkt)
                          : (http_send_all(sock, pkt.data, pkt.len, 2500) == 0 &&
                             http_send_all(sock, aud, sizeof(aud), 2500) == 0 ? 0 : -1);
            free(pkt.data);
            if (s != 0) break;
        } else {
            struct pollfd pfd = { .fd = sock, .events = POLLIN };
            if (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLIN))) {
                char tmp[8];
                if (recv(sock, tmp, sizeof(tmp), MSG_DONTWAIT) <= 0) break;
            }
        }
    }
    stream_unsubscribe(sub);
}

static void serve_audio_alaw_stream(int sock) {
    const char *hdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: audio/x-alaw-basic\r\n"
        "Cache-Control: no-store\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n\r\n";
    if (http_send_all(sock, (const uint8_t *)hdr, strlen(hdr), 2000) != 0) return;

    stream_sub_t *sub = stream_subscribe(CH_AUDIO);
    if (!sub) return;
    while (g_running) {
        frame_pkt_t pkt;
        int rc = stream_sub_pop(sub, &pkt, 1000);
        if (rc == 1) {
            int s = http_send_all(sock, pkt.data, pkt.len, 2500);
            free(pkt.data);
            if (s != 0) break;
        } else {
            struct pollfd pfd = { .fd = sock, .events = POLLIN };
            if (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLIN))) {
                char tmp[8];
                if (recv(sock, tmp, sizeof(tmp), MSG_DONTWAIT) <= 0) break;
            }
        }
    }
    stream_unsubscribe(sub);
}

static void serve_history_json(int sock) {
    hist_sample_t arr[HISTORY_LEN];
    int n = hw_get_history(arr, HISTORY_LEN);
    char *buf = (char *)malloc(24576);
    if (!buf) { http_send_json(sock, 500, "{\"ok\":false}"); return; }
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, 24576 - pos, "{\"ok\":true,\"samples\":[");
    for (int i = 0; i < n; i++) {
        if (pos + 180 >= 24576) break;
        pos += (size_t)snprintf(buf + pos, 24576 - pos,
            "%s{\"ts\":%u,\"t\":%.1f,\"f0\":%.1f,\"f1\":%.1f,\"f2\":%.1f,\"kb\":%.0f,\"ram\":%.1f,\"ld\":%.2f,\"cpu\":%.1f,\"ldr\":%d}",
            i ? "," : "", arr[i].ts, arr[i].temp_c, arr[i].fps0, arr[i].fps1, arr[i].fps2,
            arr[i].kbps_total, arr[i].ram_avail_mb, arr[i].load_1m, arr[i].cpu_pct, arr[i].ldr);
    }
    pos += (size_t)snprintf(buf + pos, 24576 - pos, "]}");
    http_send_json(sock, 200, buf);
    free(buf);
}

static void serve_logs_text(int sock) {
    char *buf = (char *)malloc(8192);
    if (!buf) { http_send_resp(sock, 500, "Err", "text/plain", "", 0); return; }
    size_t pos = 0;
    const char *files[2] = { "/tmp/cfw_boot.log", LOG_FILE_PATH };
    for (int f = 0; f < 2; f++) {
        FILE *fp = fopen(files[f], "r");
        if (!fp) continue;
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        long start = sz > 3500 ? sz - 3500 : 0;
        fseek(fp, start, SEEK_SET);
        pos += (size_t)snprintf(buf + pos, 8192 - pos, "=== %s ===\n", files[f]);
        size_t r = fread(buf + pos, 1, 8192 - pos - 2, fp);
        pos += r;
        buf[pos++] = '\n';
        fclose(fp);
    }
    buf[pos] = '\0';
    http_send_resp(sock, 200, "OK", "text/plain; charset=utf-8", buf, pos);
    free(buf);
}

typedef struct {
    char path[64];
    uint32_t kb;
} rec_entry_t;

static int cmp_rec_desc(const void *a, const void *b) {
    const rec_entry_t *ra = (const rec_entry_t *)a;
    const rec_entry_t *rb = (const rec_entry_t *)b;
    return strcmp(rb->path, ra->path); /* newest YYYY-MM-DD/HH-MM-SS first */
}

static void serve_recordings_list(int sock) {
    size_t cap = 128, count = 0;
    rec_entry_t *list = (rec_entry_t *)malloc(cap * sizeof(rec_entry_t));
    if (!list) { http_send_json(sock, 500, "{\"ok\":false}"); return; }

    DIR *root = opendir("/media");
    if (root) {
        struct dirent *de;
        while ((de = readdir(root)) != NULL && count < 2000) {
            if (strncmp(de->d_name, "202", 3) != 0) continue;
            char dp[300];
            snprintf(dp, sizeof(dp), "/media/%.255s", de->d_name);
            DIR *sub = opendir(dp);
            if (!sub) continue;
            struct dirent *fe;
            while ((fe = readdir(sub)) != NULL && count < 2000) {
                size_t l = strlen(fe->d_name);
                if (l < 5 || strcmp(fe->d_name + l - 4, ".264") != 0) continue;
                if (count >= cap) {
                    size_t ncap = cap * 2;
                    if (ncap > 2000) ncap = 2000;
                    rec_entry_t *nl = (rec_entry_t *)realloc(list, ncap * sizeof(rec_entry_t));
                    if (!nl) break;
                    list = nl;
                    cap = ncap;
                }
                char full[560];
                snprintf(full, sizeof(full), "/media/%.255s/%.255s", de->d_name, fe->d_name);
                struct stat st;
                uint32_t kb = (stat(full, &st) == 0 && st.st_size > 0) ? (uint32_t)(st.st_size / 1024) : 0;
                snprintf(list[count].path, sizeof(list[count].path), "%.20s/%.42s", de->d_name, fe->d_name);
                list[count].kb = kb;
                count++;
            }
            closedir(sub);
        }
        closedir(root);
    }

    if (count > 1) qsort(list, count, sizeof(rec_entry_t), cmp_rec_desc);

    size_t bcap = count * 96 + 128;
    char *buf = (char *)malloc(bcap);
    if (!buf) { free(list); http_send_json(sock, 500, "{\"ok\":false}"); return; }
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, bcap - pos, "{\"ok\":true,\"total\":%zu,\"files\":[", count);
    for (size_t i = 0; i < count; i++) {
        if (pos + 110 >= bcap) break;
        pos += (size_t)snprintf(buf + pos, bcap - pos,
            "%s{\"path\":\"%s\",\"mb\":%.1f}",
            i ? "," : "", list[i].path, (double)list[i].kb / 1024.0);
    }
    pos += (size_t)snprintf(buf + pos, bcap - pos, "]}");
    free(list);
    http_send_resp(sock, 200, "OK", "application/json; charset=utf-8", buf, pos);
    free(buf);
}

static int is_safe_rec_relpath(const char *rel) {
    if (!rel || !rel[0] || rel[0] == '/') return 0;
    if (strstr(rel, "..")) return 0;
    if (strncmp(rel, "202", 3) != 0) return 0;
    size_t l = strlen(rel);
    if (l < 8 || strcmp(rel + l - 4, ".264") != 0) return 0;
    return 1;
}

static void serve_recording_download(int sock, const char *rel) {
    if (!is_safe_rec_relpath(rel)) {
        http_send_json(sock, 400, "{\"ok\":false,\"msg\":\"Caminho inválido\"}");
        return;
    }
    char full[300];
    snprintf(full, sizeof(full), "/media/%s", rel);
    int fd = open(full, O_RDONLY);
    if (fd < 0) {
        http_send_json(sock, 404, "{\"ok\":false,\"msg\":\"Arquivo não encontrado\"}");
        return;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); http_send_json(sock, 500, "{\"ok\":false}"); return; }
    char hdr[384];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
        "Content-Length: %lld\r\nConnection: close\r\n\r\n", (long long)st.st_size);
    if (http_send_all(sock, (uint8_t *)hdr, (size_t)hlen, 2000) == 0) {
        uint8_t buf[32768];
        ssize_t n;
        while ((n = read(fd, buf, sizeof(buf))) > 0 && g_running) {
            if (http_send_all(sock, buf, (size_t)n, 5000) != 0) break;
        }
    }
    close(fd);
}

static void serve_status_json(int sock) {
    hw_status_t st;
    hw_read_status(&st);

    double fps[3], kbps[3];
    uint64_t frames[3], kfs[3];
    int cli[3];
    for (int i = 0; i < 3; i++) {
        channel_get_stats(i, &fps[i], &kbps[i], &frames[i], &kfs[i], &cli[i]);
    }

    cfw_config_t c;
    pthread_mutex_lock(&g_cfg_lock);
    c = g_cfg;
    pthread_mutex_unlock(&g_cfg_lock);

    ota_status_t ota;
    ota_github_get_status(&ota);

    zrt_image_cfg_t icfg;
    hw_get_image_cfg(&icfg);
    time_t now_t = time(NULL);
    struct tm tm_n;
    localtime_r(&now_t, &tm_n);
    char cam_time[32];
    strftime(cam_time, sizeof(cam_time), "%d/%m/%Y %H:%M:%S", &tm_n);

    char out[4864];
    snprintf(out, sizeof(out),
        "{\"ok\":true,\"version\":\"%s\",\"author\":\"%s\",\"github_url\":\"%s\",\"ip\":\"%s\",\"mac\":\"%s\","
        "\"auto_update_enabled\":%s,\"auto_update_interval_h\":%d,\"github_repo\":\"%s\","
        "\"ota_state\":\"%s\",\"ota_latest_ver\":\"%s\",\"ota_update_available\":%s,\"ota_msg\":\"%s\","
        "\"rtsp_port\":%d,\"http_port\":%d,\"onvif_enabled\":%s,"
        "\"web_auth_enabled\":%s,\"web_user\":\"%s\",\"api_token\":\"%s\","
        "\"rtsp_auth_enabled\":%s,\"rtsp_user\":\"%s\","
        "\"source_mode\":\"%s\",\"recording\":%s,\"block_cloud\":%s,\"sd_max_pct\":%d,\"speaker_volume\":%d,"
        "\"cam_time\":\"%s\",\"flip_180\":%s,\"power_freq\":%d,\"wdr_backlight\":%s,\"mic_volume\":%d,\"wifi_ssid\":\"%s\","
        "\"siren_active\":%s,\"motion_active\":%s,\"motion_lens\":%d,\"motion_count\":%u,\"last_motion\":\"%s\","
        "\"motion_enabled\":%s,\"motion_sensitivity\":%d,\"motion_cooldown_s\":%d,"
        "\"motion_floodlight\":%s,\"motion_floodlight_s\":%d,\"motion_siren\":%s,\"motion_webhook\":\"%s\","
        "\"ptz_pan\":%d,\"ptz_tilt\":%d,\"ptz_moving\":%s,\"ptz_calibrated\":%s,\"ptz_patrol_enabled\":%s,\"ptz_patrol_interval_s\":%d,"
        "\"ldr\":%d,\"led_pct\":%d,\"ir_on\":%s,\"ircut\":\"%s\","
        "\"night_mode\":\"%s\",\"ldr_day2night\":%d,\"ldr_night2day\":%d,\"color_night_led\":%d,"
        "\"temp_c\":%.1f,\"cpu_pct\":%.1f,\"ram_avail_mb\":%.1f,\"ram_total_mb\":%.1f,"
        "\"load_1m\":%.2f,\"load_5m\":%.2f,\"uptime_s\":%.0f,"
        "\"wifi_rssi\":%d,\"wifi_link\":%d,"
        "\"sd_used_mb\":%llu,\"sd_total_mb\":%llu,\"sd_pct\":%d,\"sd_fs\":\"%s\",\"zrt_lean_mode\":%s,"
        "\"zrt_pid\":%d,\"daemon_pid\":%d,\"active_file\":\"%s\","
        "\"mqtt_enabled\":%s,\"mqtt_host\":\"%s\",\"mqtt_port\":%d,"
        "\"mqtt_user\":\"%s\",\"mqtt_prefix\":\"%s\",\"device_name\":\"%s\","
        "\"channels\":["
        "{\"id\":0,\"fps\":%.1f,\"kbps\":%.1f,\"frames\":%llu,\"kf\":%llu,\"clients\":%d},"
        "{\"id\":1,\"fps\":%.1f,\"kbps\":%.1f,\"frames\":%llu,\"kf\":%llu,\"clients\":%d},"
        "{\"id\":2,\"fps\":%.1f,\"kbps\":%.1f,\"frames\":%llu,\"kf\":%llu,\"clients\":%d}"
        "]}",
        CFW_VERSION, CFW_AUTHOR, CFW_GITHUB_URL, st.ip_addr, st.mac_addr,
        c.auto_update_enabled ? "true" : "false", c.auto_update_interval_h, c.github_repo,
        ota.state, ota.latest_ver, ota.update_available ? "true" : "false", ota.msg,
        c.rtsp_port, c.http_port, c.onvif_enabled ? "true" : "false",
        c.web_auth_enabled ? "true" : "false", c.web_user, c.api_token,
        c.rtsp_user[0] ? "true" : "false", c.rtsp_user,
        st.source_mode,
        hw_get_recording() ? "true" : "false",
        hw_get_block_cloud() ? "true" : "false", c.sd_max_pct, c.speaker_volume,
        cam_time, icfg.flip_180 ? "true" : "false", icfg.power_freq,
        icfg.wdr_backlight ? "true" : "false", icfg.mic_volume, icfg.wifi_ssid,
        st.siren_active ? "true" : "false",
        st.motion_active ? "true" : "false", st.motion_lens, (unsigned int)st.motion_count, st.last_motion,
        c.motion_enabled ? "true" : "false", c.motion_sensitivity, c.motion_cooldown_s,
        c.motion_floodlight ? "true" : "false", c.motion_floodlight_s,
        c.motion_siren ? "true" : "false", c.motion_webhook,
        st.ptz_pan, st.ptz_tilt, st.ptz_moving ? "true" : "false", st.ptz_calibrated ? "true" : "false",
        c.ptz_patrol_enabled ? "true" : "false", c.ptz_patrol_interval_s,
        st.ldr, st.led_pct, st.ir_on ? "true" : "false",
        st.ircut_day == 0 ? "night" : "day",
        c.night_mode, c.ldr_day2night, c.ldr_night2day, c.color_night_led,
        st.temp_c[0], st.cpu_pct, (double)st.mem_avail_kb / 1024.0, (double)st.mem_total_kb / 1024.0,
        st.load_1m, st.load_5m, st.uptime_s,
        st.wifi_rssi, st.wifi_link,
        (unsigned long long)st.sd_used_mb, (unsigned long long)st.sd_total_mb, st.sd_used_pct,
        st.sd_fs, st.zrt_lean_mode ? "true" : "false",
        st.zrt_pid, st.daemon_pid, st.active_file,
        c.mqtt_enabled ? "true" : "false", c.mqtt_host, c.mqtt_port,
        c.mqtt_user, c.mqtt_prefix, c.device_name,
        fps[0], kbps[0], (unsigned long long)frames[0], (unsigned long long)kfs[0], cli[0],
        fps[1], kbps[1], (unsigned long long)frames[1], (unsigned long long)kfs[1], cli[1],
        fps[2], kbps[2], (unsigned long long)frames[2], (unsigned long long)kfs[2], cli[2]);
    http_send_json(sock, 200, out);
}

static uint8_t *read_full_binary_body(int sock, const char *req, size_t rlen, size_t hdr_sz,
                                      size_t clen, size_t max_len, size_t *out_len) {
    if (clen == 0 || clen > max_len) return NULL;
    uint8_t *buf = (uint8_t *)malloc(clen + 1);
    if (!buf) return NULL;
    size_t have = (rlen > hdr_sz) ? (rlen - hdr_sz) : 0;
    if (have > clen) have = clen;
    if (have > 0) memcpy(buf, req + hdr_sz, have);
    while (have < clen && g_running) {
        struct pollfd pfd = { .fd = sock, .events = POLLIN };
        if (poll(&pfd, 1, 5000) <= 0) break;
        ssize_t n = recv(sock, buf + have, clen - have, 0);
        if (n <= 0) break;
        have += (size_t)n;
    }
    buf[have] = '\0';
    *out_len = have;
    return buf;
}

static void serve_presets_json(int sock) {
    ptz_preset_t ps[MAX_PTZ_PRESETS];
    hw_ptz_get_presets(ps, MAX_PTZ_PRESETS);
    int pan = 0, tilt = 0, moving = 0, calibrated = 0;
    hw_ptz_get_position(&pan, &tilt, &moving, &calibrated);
    int used_cnt = 0;
    for (int i = 0; i < MAX_PTZ_PRESETS; i++) if (ps[i].used) used_cnt++;
    char buf[2560];
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos,
        "{\"ok\":true,\"pan\":%d,\"tilt\":%d,\"moving\":%s,\"calibrated\":%s,"
        "\"max_presets\":%d,\"count\":%d,\"presets\":[",
        pan, tilt, moving ? "true" : "false", calibrated ? "true" : "false",
        MAX_PTZ_PRESETS, used_cnt);
    for (int i = 0; i < MAX_PTZ_PRESETS; i++) {
        pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos,
            "%s{\"slot\":%d,\"used\":%s,\"name\":\"%s\",\"pan\":%d,\"tilt\":%d}",
            i ? "," : "", i, ps[i].used ? "true" : "false", ps[i].name, ps[i].pan, ps[i].tilt);
    }
    pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "]}");
    http_send_json(sock, 200, buf);
}

static void handle_preset_save(int sock, const char *body) {
    int slot = -1;
    char name[32] = "Posição";
    int pan = 0, tilt = 0;
    int has_pan = json_get_int(body, "pan", &pan);
    int has_tilt = json_get_int(body, "tilt", &tilt);
    json_get_int(body, "slot", &slot);
    json_get_str(body, "name", name, sizeof(name));
    int saved_slot = hw_ptz_preset_save_ex(slot, name, (has_pan && has_tilt) ? 1 : 0, pan, tilt);
    if (saved_slot >= 0) {
        ptz_preset_t ps[MAX_PTZ_PRESETS];
        hw_ptz_get_presets(ps, MAX_PTZ_PRESETS);
        char resp[256];
        snprintf(resp, sizeof(resp),
            "{\"ok\":true,\"slot\":%d,\"name\":\"%s\",\"pan\":%d,\"tilt\":%d,\"msg\":\"Preset '%s' salvo (slot %d)!\"}",
            saved_slot, ps[saved_slot].name, ps[saved_slot].pan, ps[saved_slot].tilt,
            ps[saved_slot].name, saved_slot);
        http_send_json(sock, 200, resp);
    } else {
        http_send_json(sock, 400, "{\"ok\":false,\"msg\":\"Slot inválido ou limite de 12 presets atingido\"}");
    }
}

static void handle_preset_goto(int sock, const char *body, const char *query) {
    int slot = -1, speed = 5;
    char name[32] = "";
    char qval[64] = "";
    if (get_query_param(query, "slot", qval, sizeof(qval))) slot = atoi(qval);
    if (get_query_param(query, "name", qval, sizeof(qval))) snprintf(name, sizeof(name), "%s", qval);
    if (get_query_param(query, "speed", qval, sizeof(qval))) speed = atoi(qval);
    json_get_int(body, "slot", &slot);
    json_get_str(body, "name", name, sizeof(name));
    json_get_int(body, "speed", &speed);

    if (slot < 0 && name[0]) slot = hw_ptz_preset_find_by_name(name);
    int rc = (slot >= 0) ? hw_ptz_preset_goto_ex(slot, speed) : -1;
    if (rc == 0) {
        ptz_preset_t ps[MAX_PTZ_PRESETS];
        hw_ptz_get_presets(ps, MAX_PTZ_PRESETS);
        char resp[256];
        snprintf(resp, sizeof(resp),
            "{\"ok\":true,\"slot\":%d,\"name\":\"%s\",\"target_pan\":%d,\"target_tilt\":%d,\"msg\":\"Movendo para preset '%s'...\"}",
            slot, ps[slot].name, ps[slot].pan, ps[slot].tilt, ps[slot].name);
        http_send_json(sock, 200, resp);
    } else {
        http_send_json(sock, 404, "{\"ok\":false,\"msg\":\"Preset não encontrado ou vazio\"}");
    }
}

static void serve_snapshot_h264(int sock, int ch) {
    uint8_t *kf = (uint8_t *)malloc(MAX_FRAME_SIZE);
    if (!kf) { http_send_json(sock, 500, "{\"ok\":false}"); return; }
    int n = stream_get_last_keyframe(ch, kf, MAX_FRAME_SIZE);
    if (n <= 0) {
        free(kf);
        http_send_json(sock, 503, "{\"ok\":false,\"msg\":\"Sem keyframe ainda\"}");
        return;
    }
    http_send_resp(sock, 200, "OK", "video/h264", (const char *)kf, (size_t)n);
    free(kf);
}

static void *http_client_thread(void *arg) {
    int sock = *(int *)arg;
    free(arg);

    int one = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    char req[8192];
    size_t rlen = 0, hdr_sz = 0;
    int clen = 0;
    struct pollfd pfd = { .fd = sock, .events = POLLIN };
    while (rlen < sizeof(req) - 1) {
        if (poll(&pfd, 1, 3000) <= 0) break;
        ssize_t n = recv(sock, req + rlen, sizeof(req) - 1 - rlen, 0);
        if (n <= 0) break;
        rlen += (size_t)n;
        req[rlen] = '\0';
        char *hdr_end = strstr(req, "\r\n\r\n");
        if (hdr_end) {
            hdr_sz = (size_t)(hdr_end - req) + 4;
            const char *cl = strcasestr(req, "Content-Length:");
            if (cl && cl < hdr_end) clen = atoi(cl + 15);
            /* Large binary uploads (OTA / WAV) are read in full by their handlers */
            if (clen <= 0 || clen > 4096 || rlen >= hdr_sz + (size_t)clen) break;
        }
    }
    if (rlen < 10) { close(sock); return NULL; }

    char method[16] = {0}, path[256] = {0};
    if (sscanf(req, "%15s %255s", method, path) != 2) { close(sock); return NULL; }

    char *query = strchr(path, '?');
    if (query) { *query = '\0'; query++; }

    const char *body = strstr(req, "\r\n\r\n");
    body = body ? (body + 4) : "";

    char host_hdr[128] = {0};
    get_http_header(req, "Host", host_hdr, sizeof(host_hdr));

    if (strcmp(method, "OPTIONS") == 0) {
        const char *ok = "HTTP/1.1 204 No Content\r\nAccess-Control-Allow-Origin: *\r\n"
                         "Access-Control-Allow-Methods: GET,POST,OPTIONS\r\n"
                         "Access-Control-Allow-Headers: Content-Type,X-API-Key,Authorization\r\nConnection: close\r\n\r\n";
        http_send_all(sock, (const uint8_t *)ok, strlen(ok), 1000);
        close(sock);
        return NULL;
    }

    /* Public routes: HTML shell (handles its own login gate), ONVIF SOAP, login/logout/auth_check */
    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        http_send_resp(sock, 200, "OK", "text/html; charset=utf-8", WEB_UI_HTML, sizeof(WEB_UI_HTML) - 1);
        close(sock);
        return NULL;
    }

    if (strncmp(path, "/onvif/", 7) == 0) {
        pthread_mutex_lock(&g_cfg_lock);
        int onvif_en = g_cfg.onvif_enabled;
        pthread_mutex_unlock(&g_cfg_lock);
        if (!onvif_en) {
            http_send_json(sock, 403, "{\"ok\":false,\"msg\":\"ONVIF desativado\"}");
        } else {
            onvif_handle_http(sock, path, body, host_hdr);
        }
        close(sock);
        return NULL;
    }

    if (strcmp(path, "/api/auth_check") == 0) {
        int auth_ok = check_http_auth(req, query);
        pthread_mutex_lock(&g_cfg_lock);
        int en = g_cfg.web_auth_enabled;
        char u[64];
        snprintf(u, sizeof(u), "%s", g_cfg.web_user);
        pthread_mutex_unlock(&g_cfg_lock);
        char out[256];
        snprintf(out, sizeof(out), "{\"authenticated\":%s,\"auth_enabled\":%s,\"user\":\"%s\",\"version\":\"%s\"}",
                 auth_ok ? "true" : "false", en ? "true" : "false", u, CFW_VERSION);
        http_send_json(sock, 200, out);
        close(sock);
        return NULL;
    }

    if (strcmp(path, "/api/login") == 0) {
        char u[64] = {0}, p[64] = {0};
        json_get_str(body, "user", u, sizeof(u));
        json_get_str(body, "pass", p, sizeof(p));
        pthread_mutex_lock(&g_cfg_lock);
        int ok = (strcmp(u, g_cfg.web_user) == 0 && strcmp(p, g_cfg.web_pass) == 0);
        pthread_mutex_unlock(&g_cfg_lock);
        if (ok) {
            char tok[40];
            session_create(tok, sizeof(tok));
            char ck[160];
            snprintf(ck, sizeof(ck), "Set-Cookie: cfw_sid=%s; Path=/; HttpOnly; SameSite=Lax; Max-Age=604800\r\n", tok);
            const char *res = "{\"ok\":true,\"msg\":\"Login efetuado\"}";
            http_send_resp_extra(sock, 200, "OK", "application/json; charset=utf-8", ck, res, strlen(res));
        } else {
            http_send_json(sock, 401, "{\"ok\":false,\"msg\":\"Usuário ou senha inválidos\"}");
        }
        close(sock);
        return NULL;
    }

    if (strcmp(path, "/api/logout") == 0) {
        char sid[48];
        if (extract_cookie_sid(req, sid, sizeof(sid))) session_destroy(sid);
        const char *ck = "Set-Cookie: cfw_sid=; Path=/; HttpOnly; Max-Age=0\r\n";
        const char *res = "{\"ok\":true,\"msg\":\"Sessão encerrada\"}";
        http_send_resp_extra(sock, 200, "OK", "application/json; charset=utf-8", ck, res, strlen(res));
        close(sock);
        return NULL;
    }

    /* Protected routes */
    if (!check_http_auth(req, query)) {
        http_send_json(sock, 401, "{\"ok\":false,\"error\":\"unauthorized\",\"msg\":\"Autenticação necessária\"}");
        close(sock);
        return NULL;
    }

    if (strcmp(path, "/api/status") == 0) {
        serve_status_json(sock);
    } else if (strcmp(path, "/api/history") == 0) {
        serve_history_json(sock);
    } else if (strcmp(path, "/api/logs") == 0) {
        serve_logs_text(sock);
    } else if (strcmp(path, "/stream/cam0.h264") == 0) {
        serve_h264_stream(sock, 0, 0);
    } else if (strcmp(path, "/stream/cam1.h264") == 0) {
        serve_h264_stream(sock, 1, 0);
    } else if (strcmp(path, "/stream/cam2.h264") == 0) {
        serve_h264_stream(sock, 2, 0);
    } else if (strcmp(path, "/stream/cam0.ts") == 0) {
        serve_h264_stream(sock, 0, 1);
    } else if (strcmp(path, "/stream/cam1.ts") == 0) {
        serve_h264_stream(sock, 1, 1);
    } else if (strcmp(path, "/stream/cam2.ts") == 0) {
        serve_h264_stream(sock, 2, 1);
    } else if (strcmp(path, "/stream/cam0.mp4") == 0) {
        mp4_serve_live(sock, 0);
    } else if (strcmp(path, "/stream/cam1.mp4") == 0) {
        mp4_serve_live(sock, 1);
    } else if (strcmp(path, "/stream/cam2.mp4") == 0) {
        mp4_serve_live(sock, 2);
    } else if (strcmp(path, "/stream/audio.alaw") == 0) {
        serve_audio_alaw_stream(sock);
    } else if (strcmp(path, "/api/play") == 0) {
        char rel[256] = {0}, ch_s[16] = "0", pos_s[16] = "0", dl_s[8] = "0";
        get_query_param(query, "path", rel, sizeof(rel));
        get_query_param(query, "ch", ch_s, sizeof(ch_s));
        get_query_param(query, "pos", pos_s, sizeof(pos_s));
        get_query_param(query, "dl", dl_s, sizeof(dl_s));
        if (!is_safe_rec_relpath(rel)) {
            http_send_json(sock, 400, "{\"ok\":false,\"msg\":\"Arquivo inválido\"}");
        } else {
            mp4_serve_recording(sock, rel, atoi(ch_s), atoi(pos_s), atoi(dl_s) ? 1 : 0);
        }
    } else if (strcmp(path, "/api/optimize") == 0) {
        int freed_kb = 0;
        hw_optimize_ram(&freed_kb);
        char resp[160];
        snprintf(resp, sizeof(resp), "{\"ok\":true,\"msg\":\"Otimizado! Módulos NFS removidos e cache limpo (+%.1f MB livres)\"}",
                 (double)freed_kb / 1024.0);
        http_send_json(sock, 200, resp);
    } else if (strcmp(path, "/api/zrt_lean") == 0) {
        int en = 1, restart_v = 0;
        json_get_int(body, "enabled", &en);
        json_get_int(body, "restart_video", &restart_v);
        int rc = hw_set_zrt_lean_mode(en ? 1 : 0);
        if (rc == 0) {
            if (restart_v) {
                if (system("(sleep 1; killall -9 zrt_app 2>/dev/null) &") != 0) {}
                http_send_json(sock, 200, en
                    ? "{\"ok\":true,\"msg\":\"Modo Enxuto zrt_app ATIVADO! Reiniciando vídeo para aplicar...\"}"
                    : "{\"ok\":true,\"msg\":\"Modo original zrt_app restaurado! Reiniciando vídeo...\"}");
            } else {
                http_send_json(sock, 200, en
                    ? "{\"ok\":true,\"msg\":\"Modo Enxuto zrt_app salvo (/config/cfg.txt)! Clique em 'Reiniciar Vídeo' para aplicar.\"}"
                    : "{\"ok\":true,\"msg\":\"Padrão zrt_app restaurado em /config/cfg.txt! Reinicie o vídeo para aplicar.\"}");
            }
        } else {
            http_send_json(sock, 500, "{\"ok\":false,\"msg\":\"Falha ao gravar /config/cfg.txt\"}");
        }
    } else if (strcmp(path, "/api/siren") == 0) {
        int on = 0, dur = 15;
        json_get_int(body, "on", &on);
        json_get_int(body, "duration", &dur);
        audio_siren_set(on, dur);
        http_send_json(sock, 200, on ? "{\"ok\":true,\"msg\":\"Sirene ativada!\"}"
                                     : "{\"ok\":true,\"msg\":\"Sirene desligada\"}");
    } else if (strcmp(path, "/api/audio/volume") == 0) {
        int vol = 80;
        json_get_int(body, "volume", &vol);
        if (vol < 0) vol = 0;
        if (vol > 100) vol = 100;
        pthread_mutex_lock(&g_cfg_lock);
        g_cfg.speaker_volume = vol;
        config_save(&g_cfg);
        pthread_mutex_unlock(&g_cfg_lock);
        char resp[128];
        snprintf(resp, sizeof(resp), "{\"ok\":true,\"volume\":%d,\"msg\":\"Volume do alto-falante: %d%%\"}", vol, vol);
        http_send_json(sock, 200, resp);
    } else if (strcmp(path, "/api/image_cfg") == 0) {
        zrt_image_cfg_t cur;
        hw_get_image_cfg(&cur);
        int flip = cur.flip_180, freq = cur.power_freq, wdr = cur.wdr_backlight, mic = cur.mic_volume, rst = 0;
        json_get_int(body, "flip_180", &flip);
        json_get_int(body, "power_freq", &freq);
        json_get_int(body, "wdr_backlight", &wdr);
        json_get_int(body, "mic_volume", &mic);
        json_get_int(body, "restart_video", &rst);
        int rc = hw_set_image_cfg(flip, freq, wdr, mic);
        if (rc == 0) {
            if (rst) {
                if (system("(sleep 1; killall -9 zrt_app 2>/dev/null) &") != 0) {}
                http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"Imagem salva! Reiniciando vídeo (~8s) para aplicar...\"}");
            } else {
                http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"Imagem salva em /config/cfg.txt! Reinicie o vídeo para aplicar.\"}");
            }
        } else {
            http_send_json(sock, 500, "{\"ok\":false,\"msg\":\"Falha ao salvar imagem em /config/cfg.txt\"}");
        }
    } else if (strcmp(path, "/api/time") == 0) {
        char ep_s[32] = "";
        int64_t ep = 0;
        const char *p = strstr(body, "\"epoch\"");
        if (p) {
            p = strchr(p, ':');
            if (p) ep = atoll(p + 1);
        }
        (void)ep_s;
        int rc = hw_set_system_time(ep);
        http_send_json(sock, rc == 0 ? 200 : 400,
            rc == 0 ? "{\"ok\":true,\"msg\":\"Relógio da câmera sincronizado!\"}"
                    : "{\"ok\":false,\"msg\":\"Timestamp inválido\"}");
    } else if (strcmp(path, "/api/wifi") == 0) {
        char ssid[64] = "", key[64] = "";
        int reboot_now = 0;
        json_get_str(body, "ssid", ssid, sizeof(ssid));
        json_get_str(body, "key", key, sizeof(key));
        json_get_int(body, "reboot", &reboot_now);
        if (!ssid[0]) {
            http_send_json(sock, 400, "{\"ok\":false,\"msg\":\"Informe o nome da rede Wi-Fi (SSID)\"}");
        } else if (hw_set_wifi_cfg(ssid, key) == 0) {
            if (reboot_now) {
                if (system("(sleep 2; reboot) &") != 0) {}
                http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"Wi-Fi salvo! Reiniciando câmera para conectar...\"}");
            } else {
                http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"Wi-Fi salvo em /config/cfg.txt! Reinicie a câmera para conectar na nova rede.\"}");
            }
        } else {
            http_send_json(sock, 500, "{\"ok\":false,\"msg\":\"Erro ao salvar Wi-Fi\"}");
        }
    } else if (strcmp(path, "/api/recordings/purge") == 0) {
        char mode[32] = "keep_today";
        json_get_str(body, "mode", mode, sizeof(mode));
        int keep_today = (strcmp(mode, "all") == 0) ? 0 : 1;
        int del = 0;
        hw_purge_recordings(keep_today, &del);
        char resp[160];
        snprintf(resp, sizeof(resp), "{\"ok\":true,\"deleted\":%d,\"msg\":\"Limpeza concluída: %d gravação(ões) apagada(s) (CFW intacto)!\"}", del, del);
        http_send_json(sock, 200, resp);
    } else if (strcmp(path, "/api/audio/play") == 0) {
        char snd[32] = "dingdong";
        json_get_str(body, "sound", snd, sizeof(snd));
        int rc = audio_play_builtin(snd);
        http_send_json(sock, rc == 0 ? 200 : 500,
                       rc == 0 ? "{\"ok\":true,\"msg\":\"Áudio reproduzido no alto-falante\"}"
                               : "{\"ok\":false,\"msg\":\"Falha ao reproduzir áudio ALSA\"}");
    } else if (strcmp(path, "/api/audio/wav") == 0) {
        size_t blen = 0;
        uint8_t *wbuf = read_full_binary_body(sock, req, rlen, hdr_sz, (size_t)clen, 512 * 1024, &blen);
        if (!wbuf || blen < 44) {
            free(wbuf);
            http_send_json(sock, 400, "{\"ok\":false,\"msg\":\"Arquivo WAV inválido (máx 512 KB)\"}");
        } else {
            int rc = audio_play_wav_bytes(wbuf, blen);
            free(wbuf);
            http_send_json(sock, rc == 0 ? 200 : 500,
                           rc == 0 ? "{\"ok\":true,\"msg\":\"WAV/TTS reproduzido na câmera\"}"
                                   : "{\"ok\":false,\"msg\":\"Erro ao tocar WAV no ALSA\"}");
        }
    } else if (strcmp(path, "/api/ptz/presets") == 0) {
        if (strcmp(method, "POST") == 0) handle_preset_save(sock, body);
        else serve_presets_json(sock);
    } else if (strcmp(path, "/api/ptz/preset/save") == 0) {
        handle_preset_save(sock, body);
    } else if (strcmp(path, "/api/ptz/preset/goto") == 0) {
        handle_preset_goto(sock, body, query);
    } else if (strcmp(path, "/api/ptz/preset/delete") == 0) {
        int slot = -1;
        char name[32] = "";
        json_get_int(body, "slot", &slot);
        json_get_str(body, "name", name, sizeof(name));
        if (slot < 0 && name[0]) slot = hw_ptz_preset_find_by_name(name);
        if (slot >= 0 && hw_ptz_preset_delete(slot) == 0) {
            char resp[128];
            snprintf(resp, sizeof(resp), "{\"ok\":true,\"slot\":%d,\"msg\":\"Preset removido\"}", slot);
            http_send_json(sock, 200, resp);
        } else {
            http_send_json(sock, 404, "{\"ok\":false,\"msg\":\"Preset não encontrado\"}");
        }
    } else if (strcmp(path, "/api/ptz/position") == 0) {
        int pan = 0, tilt = 0, moving = 0, cal = 0;
        hw_ptz_get_position(&pan, &tilt, &moving, &cal);
        char resp[160];
        snprintf(resp, sizeof(resp),
            "{\"ok\":true,\"pan\":%d,\"tilt\":%d,\"moving\":%s,\"calibrated\":%s}",
            pan, tilt, moving ? "true" : "false", cal ? "true" : "false");
        http_send_json(sock, 200, resp);
    } else if (strcmp(path, "/api/ptz/goto") == 0) {
        int pan = 0, tilt = 0, speed = 5;
        int cur_pan = 0, cur_tilt = 0;
        hw_ptz_get_position(&cur_pan, &cur_tilt, NULL, NULL);
        pan = cur_pan; tilt = cur_tilt;
        json_get_int(body, "pan", &pan);
        json_get_int(body, "tilt", &tilt);
        json_get_int(body, "speed", &speed);
        hw_ptz_goto_abs(pan, tilt, speed);
        char resp[160];
        snprintf(resp, sizeof(resp),
            "{\"ok\":true,\"target_pan\":%d,\"target_tilt\":%d,\"msg\":\"Movendo para Pan %d · Tilt %d...\"}",
            pan, tilt, pan, tilt);
        http_send_json(sock, 200, resp);
    } else if (strcmp(path, "/api/ptz/calibrate") == 0) {
        int rc = hw_ptz_calibrate();
        http_send_json(sock, rc == 0 ? 200 : 500,
            rc == 0 ? "{\"ok\":true,\"msg\":\"Calibrando PTZ nos batentes físicos (~22s)...\"}"
                    : "{\"ok\":false,\"msg\":\"Falha ao iniciar calibração\"}");
    } else if (strcmp(path, "/api/ptz/home") == 0) {
        int set_origin = 0;
        json_get_int(body, "set_origin", &set_origin);
        if (set_origin) {
            hw_ptz_set_home();
            http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"Posição atual definida como Home (0,0)\"}");
        } else {
            hw_ptz_goto_home();
            http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"Retornando para Home (0,0)...\"}");
        }
    } else if (strcmp(path, "/api/ptz/patrol") == 0) {
        pthread_mutex_lock(&g_cfg_lock);
        json_get_int(body, "enabled", &g_cfg.ptz_patrol_enabled);
        json_get_int(body, "interval_s", &g_cfg.ptz_patrol_interval_s);
        config_save(&g_cfg);
        pthread_mutex_unlock(&g_cfg_lock);
        mqtt_publish_state_now();
        http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"Modo patrulha atualizado\"}");
    } else if (strcmp(path, "/api/motion") == 0) {
        pthread_mutex_lock(&g_cfg_lock);
        json_get_int(body, "motion_enabled", &g_cfg.motion_enabled);
        json_get_int(body, "motion_sensitivity", &g_cfg.motion_sensitivity);
        json_get_int(body, "motion_cooldown_s", &g_cfg.motion_cooldown_s);
        json_get_int(body, "motion_floodlight", &g_cfg.motion_floodlight);
        json_get_int(body, "motion_floodlight_s", &g_cfg.motion_floodlight_s);
        json_get_int(body, "motion_siren", &g_cfg.motion_siren);
        json_get_str(body, "motion_webhook", g_cfg.motion_webhook, sizeof(g_cfg.motion_webhook));
        config_save(&g_cfg);
        pthread_mutex_unlock(&g_cfg_lock);
        mqtt_publish_state_now();
        http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"Configuração de movimento salva\"}");
    } else if (strcmp(path, "/snapshot/cam0.h264") == 0) {
        serve_snapshot_h264(sock, 0);
    } else if (strcmp(path, "/snapshot/cam1.h264") == 0) {
        serve_snapshot_h264(sock, 1);
    } else if (strcmp(path, "/snapshot/cam2.h264") == 0) {
        serve_snapshot_h264(sock, 2);
    } else if (strcmp(path, "/api/config/export") == 0) {
        FILE *fp = fopen(g_cfg.config_path, "rb");
        if (!fp) { http_send_json(sock, 404, "{\"ok\":false}"); }
        else {
            char cbuf[4096];
            size_t cn = fread(cbuf, 1, sizeof(cbuf) - 1, fp);
            fclose(fp);
            http_send_resp_extra(sock, 200, "OK", "application/json",
                "Content-Disposition: attachment; filename=\"ipc365_cfw_config.json\"\r\n", cbuf, cn);
        }
    } else if (strcmp(path, "/api/config/import") == 0) {
        if (!strstr(body, "{") || !strstr(body, "http_port")) {
            http_send_json(sock, 400, "{\"ok\":false,\"msg\":\"JSON de configuração inválido\"}");
        } else {
            FILE *fp = fopen(g_cfg.config_path, "w");
            if (fp) {
                fwrite(body, 1, strlen(body), fp);
                fflush(fp); fsync(fileno(fp)); fclose(fp);
                pthread_mutex_lock(&g_cfg_lock);
                config_load(&g_cfg, g_cfg.config_path);
                pthread_mutex_unlock(&g_cfg_lock);
                hw_init();
                mqtt_trigger_reconnect();
                http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"Configuração importada e aplicada!\"}");
            } else {
                http_send_json(sock, 500, "{\"ok\":false,\"msg\":\"Erro ao gravar config.json\"}");
            }
        }
    } else if (strcmp(path, "/api/ota/check") == 0) {
        ota_github_check(0);
        ota_status_t ota;
        ota_github_get_status(&ota);
        char resp[512];
        snprintf(resp, sizeof(resp),
                 "{\"ok\":true,\"state\":\"%s\",\"latest_ver\":\"%s\",\"update_available\":%s,\"msg\":\"%s\"}",
                 ota.state, ota.latest_ver, ota.update_available ? "true" : "false", ota.msg);
        http_send_json(sock, 200, resp);
    } else if (strcmp(path, "/api/ota/github") == 0) {
        http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"Baixando e instalando firmware do GitHub... aguarde ~10s!\"}");
        close(sock);
        ota_github_install();
        return NULL;
    } else if (strcmp(path, "/api/ota/settings") == 0) {
        pthread_mutex_lock(&g_cfg_lock);
        json_get_int(body, "auto_update_enabled", &g_cfg.auto_update_enabled);
        int iv = g_cfg.auto_update_interval_h;
        if (json_get_int(body, "auto_update_interval_h", &iv)) {
            if (iv < 1) iv = 1;
            if (iv > 168) iv = 168;
            g_cfg.auto_update_interval_h = iv;
        }
        char rp[128] = {0};
        if (json_get_str(body, "github_repo", rp, sizeof(rp)) && strchr(rp, '/')) {
            snprintf(g_cfg.github_repo, sizeof(g_cfg.github_repo), "%s", rp);
        }
        config_save(&g_cfg);
        pthread_mutex_unlock(&g_cfg_lock);
        http_send_json(sock, 200, g_cfg.auto_update_enabled
                       ? "{\"ok\":true,\"msg\":\"Atualização automática via GitHub ativada\"}"
                       : "{\"ok\":true,\"msg\":\"Atualização automática via GitHub desativada\"}");
    } else if (strcmp(path, "/api/ota") == 0) {
        size_t blen = 0;
        uint8_t *bin = read_full_binary_body(sock, req, rlen, hdr_sz, (size_t)clen, 1024 * 1024, &blen);
        if (!bin || blen < 16384 || memcmp(bin, "\x7f" "ELF", 4) != 0) {
            free(bin);
            http_send_json(sock, 400, "{\"ok\":false,\"msg\":\"Binário inválido (esperado ELF ARMv7 ipc365d)\"}");
        } else {
            FILE *fp = fopen("/media/cfw/ipc365d", "wb");
            if (!fp || fwrite(bin, 1, blen, fp) != blen) {
                if (fp) fclose(fp);
                free(bin);
                http_send_json(sock, 500, "{\"ok\":false,\"msg\":\"Falha ao salvar no SD\"}");
            } else {
                fflush(fp); fsync(fileno(fp)); fclose(fp);
                free(bin);
                cfw_log("[OTA] New ipc365d (%zu bytes) written to /media/cfw/ipc365d — restarting!", blen);
                http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"OTA gravado! Reiniciando serviço em 3s...\"}");
                close(sock);
                if (system("(sleep 2; killall -9 ipc365d 2>/dev/null; sleep 1; rm -f /tmp/ipc365d; cp /media/cfw/ipc365d /tmp/ipc365d; chmod 755 /tmp/ipc365d; setsid /tmp/ipc365d --config /media/cfw/config.json </dev/null >/tmp/ipc365d_stdout.log 2>&1 &) </dev/null >/dev/null 2>&1 &") != 0) {}
                g_running = 0;
                return NULL;
            }
        }
    } else if (strcmp(path, "/api/ptz") == 0) {
        char dir[16] = "stop";
        int steps = 100, speed = 4, hold = 0;
        json_get_str(body, "dir", dir, sizeof(dir));
        json_get_int(body, "steps", &steps);
        json_get_int(body, "speed", &speed);
        json_get_int(body, "hold", &hold);
        int rc = hw_ptz_move(dir, steps, speed, hold);
        http_send_json(sock, rc == 0 ? 200 : 500, rc == 0 ? "{\"ok\":true}" : "{\"ok\":false,\"msg\":\"Erro SPI PTZ\"}");
    } else if (strcmp(path, "/api/led") == 0) {
        int b = 0;
        json_get_int(body, "brightness", &b);
        hw_set_led(b);
        mqtt_publish_state_now();
        http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"LED atualizado\"}");
    } else if (strcmp(path, "/api/ir") == 0) {
        int on = 0;
        json_get_int(body, "on", &on);
        hw_set_ir(on);
        mqtt_publish_state_now();
        http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"IR atualizado\"}");
    } else if (strcmp(path, "/api/ircut") == 0) {
        char m[16] = "day";
        json_get_str(body, "mode", m, sizeof(m));
        hw_set_ircut(strcmp(m, "day") == 0);
        mqtt_publish_state_now();
        http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"IR-Cut atualizado\"}");
    } else if (strcmp(path, "/api/night_mode") == 0) {
        char m[16] = "";
        int d2n = -1, n2d = -1, cled = -1;
        json_get_str(body, "mode", m, sizeof(m));
        json_get_int(body, "day2night", &d2n);
        json_get_int(body, "night2day", &n2d);
        json_get_int(body, "color_night_led", &cled);
        pthread_mutex_lock(&g_cfg_lock);
        if (m[0]) snprintf(g_cfg.night_mode, sizeof(g_cfg.night_mode), "%s", m);
        if (d2n > 0) g_cfg.ldr_day2night = d2n;
        if (n2d > 0) g_cfg.ldr_night2day = n2d;
        if (cled >= 0 && cled <= 100) g_cfg.color_night_led = cled;
        config_save(&g_cfg);
        pthread_mutex_unlock(&g_cfg_lock);
        if (strcmp(m, "day") == 0) { hw_set_ir(0); hw_set_led(0); hw_set_ircut(1); }
        else if (strcmp(m, "night") == 0) { hw_set_led(0); hw_set_ircut(0); hw_set_ir(1); }
        mqtt_publish_state_now();
        http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"Modo noturno salvo\"}");
    } else if (strcmp(path, "/api/recording") == 0) {
        int en = 1;
        json_get_int(body, "enabled", &en);
        hw_set_recording(en);
        pthread_mutex_lock(&g_cfg_lock);
        config_save(&g_cfg);
        pthread_mutex_unlock(&g_cfg_lock);
        mqtt_publish_state_now();
        http_send_json(sock, 200, en ? "{\"ok\":true,\"msg\":\"Gravação SD ativada\"}"
                                     : "{\"ok\":true,\"msg\":\"Gravação SD pausada (ao vivo mantido)\"}");
    } else if (strcmp(path, "/api/privacy") == 0) {
        int blk = 0;
        json_get_int(body, "block_cloud", &blk);
        hw_set_block_cloud(blk);
        pthread_mutex_lock(&g_cfg_lock);
        config_save(&g_cfg);
        pthread_mutex_unlock(&g_cfg_lock);
        mqtt_publish_state_now();
        http_send_json(sock, 200, blk ? "{\"ok\":true,\"msg\":\"Nuvem IPC365 bloqueada (100% local)\"}"
                                      : "{\"ok\":true,\"msg\":\"Nuvem IPC365 liberada\"}");
    } else if (strcmp(path, "/api/security") == 0) {
        int regen = 0, clear_rtsp = 0;
        char new_wpass[64] = {0}, new_ruser[64] = {0}, new_rpass[64] = {0};
        json_get_int(body, "regen_token", &regen);
        json_get_int(body, "clear_rtsp_auth", &clear_rtsp);
        int has_wpass = json_get_str(body, "web_pass", new_wpass, sizeof(new_wpass));
        int has_ruser = json_get_str(body, "rtsp_user", new_ruser, sizeof(new_ruser));
        int has_rpass = json_get_str(body, "rtsp_pass", new_rpass, sizeof(new_rpass));

        pthread_mutex_lock(&g_cfg_lock);
        json_get_int(body, "web_auth_enabled", &g_cfg.web_auth_enabled);
        json_get_str(body, "web_user", g_cfg.web_user, sizeof(g_cfg.web_user));
        if (has_wpass && new_wpass[0]) {
            snprintf(g_cfg.web_pass, sizeof(g_cfg.web_pass), "%s", new_wpass);
            session_clear_all();
        }
        if (clear_rtsp) {
            g_cfg.rtsp_user[0] = '\0';
            g_cfg.rtsp_pass[0] = '\0';
        } else {
            if (has_ruser) snprintf(g_cfg.rtsp_user, sizeof(g_cfg.rtsp_user), "%s", new_ruser);
            if (has_rpass && new_rpass[0]) snprintf(g_cfg.rtsp_pass, sizeof(g_cfg.rtsp_pass), "%s", new_rpass);
        }
        json_get_int(body, "onvif_enabled", &g_cfg.onvif_enabled);
        json_get_int(body, "sd_max_pct", &g_cfg.sd_max_pct);
        if (regen) gen_random_hex(g_cfg.api_token, 16);
        config_save(&g_cfg);
        pthread_mutex_unlock(&g_cfg_lock);

        http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"Configurações de segurança salvas\"}");
    } else if (strcmp(path, "/api/config") == 0) {
        pthread_mutex_lock(&g_cfg_lock);
        json_get_int(body, "mqtt_enabled", &g_cfg.mqtt_enabled);
        json_get_str(body, "mqtt_host", g_cfg.mqtt_host, sizeof(g_cfg.mqtt_host));
        json_get_int(body, "mqtt_port", &g_cfg.mqtt_port);
        json_get_str(body, "mqtt_user", g_cfg.mqtt_user, sizeof(g_cfg.mqtt_user));
        json_get_str(body, "mqtt_pass", g_cfg.mqtt_pass, sizeof(g_cfg.mqtt_pass));
        json_get_str(body, "mqtt_prefix", g_cfg.mqtt_prefix, sizeof(g_cfg.mqtt_prefix));
        json_get_str(body, "device_name", g_cfg.device_name, sizeof(g_cfg.device_name));
        config_save(&g_cfg);
        pthread_mutex_unlock(&g_cfg_lock);
        mqtt_trigger_reconnect();
        http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"MQTT salvo e reconectando\"}");
    } else if (strcmp(path, "/api/recordings") == 0) {
        serve_recordings_list(sock);
    } else if (strcmp(path, "/api/recordings/delete") == 0) {
        char rel[256] = {0};
        json_get_str(body, "path", rel, sizeof(rel));
        if (!is_safe_rec_relpath(rel)) {
            http_send_json(sock, 400, "{\"ok\":false,\"msg\":\"Caminho inválido\"}");
        } else {
            char full[300];
            snprintf(full, sizeof(full), "/media/%s", rel);
            int rc = unlink(full);
            http_send_json(sock, rc == 0 ? 200 : 500,
                           rc == 0 ? "{\"ok\":true,\"msg\":\"Arquivo apagado\"}"
                                   : "{\"ok\":false,\"msg\":\"Falha ao apagar\"}");
        }
    } else if (strncmp(path, "/recordings/", 12) == 0) {
        serve_recording_download(sock, path + 12);
    } else if (strcmp(path, "/api/cleanup") == 0) {
        int do_old = 0, target = 75;
        json_get_int(body, "old_recordings", &do_old);
        json_get_int(body, "target_pct", &target);
        if (do_old) {
            int del = 0;
            hw_cleanup_old_recordings(target, &del);
            char resp[160];
            snprintf(resp, sizeof(resp), "{\"ok\":true,\"msg\":\"%d gravação(ões) antiga(s) removida(s)\"}", del);
            http_send_json(sock, 200, resp);
        } else {
            uint64_t freed = 0;
            int n = hw_cleanup_coredumps(&freed);
            char resp[160];
            snprintf(resp, sizeof(resp), "{\"ok\":true,\"msg\":\"%d coredump(s) removidos (%.1f MB livres)\"}",
                     n > 0 ? n : 0, (double)freed / (1024.0 * 1024.0));
            http_send_json(sock, 200, resp);
        }
    } else if (strcmp(path, "/api/restart_zrt") == 0) {
        http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"Reiniciando vídeo (zrt_app)...\"}");
        if (system("(sleep 1; killall -9 zrt_app 2>/dev/null) &") != 0) {}
    } else if (strcmp(path, "/api/reboot") == 0) {
        http_send_json(sock, 200, "{\"ok\":true,\"msg\":\"Reiniciando câmera...\"}");
        sync();
        if (system("reboot") != 0) {}
    } else {
        http_send_json(sock, 404, "{\"ok\":false,\"msg\":\"Not Found\"}");
    }

    close(sock);
    return NULL;
}

static void *http_accept_thread(void *arg) {
    (void)arg;
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        cfw_log("[HTTP] socket failed errno=%d", errno);
        return NULL;
    }
    fcntl(srv, F_SETFD, FD_CLOEXEC);
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)g_http_port);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        cfw_log("[HTTP] bind :%d failed errno=%d", g_http_port, errno);
        close(srv);
        return NULL;
    }
    if (listen(srv, 12) < 0) {
        cfw_log("[HTTP] listen failed errno=%d", errno);
        close(srv);
        return NULL;
    }
    cfw_log("[HTTP] Listening on http://0.0.0.0:%d/ (Web Auth + ONVIF + REST API)", g_http_port);

    while (g_running) {
        struct pollfd pfd = { .fd = srv, .events = POLLIN };
        if (poll(&pfd, 1, 500) <= 0) continue;
        int cs = accept(srv, NULL, NULL);
        if (cs < 0) continue;
        int *p = (int *)malloc(sizeof(int));
        if (!p) { close(cs); continue; }
        *p = cs;

        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attr, 192 * 1024);
        pthread_t th;
        if (pthread_create(&th, &attr, http_client_thread, p) != 0) {
            close(cs);
            free(p);
        }
        pthread_attr_destroy(&attr);
    }
    close(srv);
    return NULL;
}

int http_server_start(int port) {
    g_http_port = (port > 0 && port <= 65535) ? port : 80;
    return pthread_create(&g_http_thread, NULL, http_accept_thread, NULL);
}
