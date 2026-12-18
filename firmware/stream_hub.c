#include "ipc365_common.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

channel_hub_t g_channels[TOTAL_CHANNELS];

static pthread_t g_ingest_thread;
static pthread_t g_hook_thread;
static volatile int g_hook_active = 0;
static volatile uint64_t g_hook_last_us = 0;

static pthread_mutex_t g_file_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_active_file[128] = "";
static uint64_t g_active_bytes = 0;

/* Demuxer buffer (single ingest owner via lock) */
#define DEMUX_BUF_CAP (256 * 1024)
static pthread_mutex_t g_demux_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_demux_buf[DEMUX_BUF_CAP];
static size_t g_demux_len = 0;
static int g_demux_synced = 0;
static int g_ch_wait_kf[NUM_VIDEO_CHANNELS] = {1, 1, 1};

static inline uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static const uint8_t *memfind(const uint8_t *hay, size_t hlen, const uint8_t *needle, size_t nlen) {
    if (nlen == 0 || hlen < nlen) return NULL;
    size_t lim = hlen - nlen;
    for (size_t i = 0; i <= lim; i++) {
        if (hay[i] == needle[0] && memcmp(hay + i, needle, nlen) == 0) {
            return hay + i;
        }
    }
    return NULL;
}

static int is_valid_hdr(const uint8_t *buf, size_t len, size_t pos) {
    if (pos + 18 > len) return 0;
    uint32_t ptype = read_le32(buf + pos);
    uint32_t plen  = read_le32(buf + pos + 4);
    uint32_t pts   = read_le32(buf + pos + 8);
    if (ptype != 0 && ptype != 1 && ptype != 3) return 0;
    if (plen < 16 || plen > MAX_FRAME_SIZE) return 0;
    if (pts < 1500000000U || pts > 2200000000U) return 0;
    if (ptype == 0 || ptype == 1) {
        static const uint8_t sei[6] = {0x00, 0x00, 0x00, 0x01, 0x06, 0xF0};
        if (memcmp(buf + pos + 12, sei, 6) != 0) return 0;
    } else if (ptype == 3) {
        if (plen > 4096) return 0;
    }
    return 1;
}

static int is_file_magic(const uint8_t *buf, size_t len, size_t pos) {
    static const uint8_t magic[8] = {0x78, 0x56, 0x34, 0x12, 'H', '2', '6', '4'};
    return (pos + 16 <= len && memcmp(buf + pos, magic, 8) == 0);
}

static ssize_t find_sync(const uint8_t *buf, size_t len) {
    static const uint8_t magic[8] = {0x78, 0x56, 0x34, 0x12, 'H', '2', '6', '4'};
    static const uint8_t sei[6]   = {0x00, 0x00, 0x00, 0x01, 0x06, 0xF0};

    const uint8_t *m = memfind(buf, len, magic, 8);
    if (m) {
        size_t idx = (size_t)(m - buf);
        if (idx + 16 + 18 <= len && is_valid_hdr(buf, len, idx + 16)) {
            return (ssize_t)(idx + 16);
        }
    }

    size_t pos = 12;
    while (pos + 6 <= len) {
        const uint8_t *s = memfind(buf + pos, len - pos, sei, 6);
        if (!s) return -1;
        size_t sei_off = (size_t)(s - buf);
        size_t cand = sei_off - 12;
        if (is_valid_hdr(buf, len, cand)) {
            uint32_t plen = read_le32(buf + cand + 4);
            size_t nxt = cand + 12 + plen;
            if (nxt + 18 <= len) {
                if (is_valid_hdr(buf, len, nxt) || is_file_magic(buf, len, nxt)) {
                    return (ssize_t)cand;
                }
            } else {
                return -2; /* need more bytes */
            }
        }
        pos = sei_off + 6;
    }
    return -1;
}

/* Extract raw SPS (type 7) and PPS (type 8) NAL payloads (without start code) */
static void extract_sps_pps(channel_hub_t *hub, const uint8_t *data, size_t len) {
    /* Only scan the header prefix where SPS/PPS live (never scan the 100KB IDR body!) */
    size_t scan_lim = len < 2048 ? len : 2048;
    size_t i = 0;
    while (i + 5 <= scan_lim) {
        size_t sc = 0;
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) {
            sc = 4;
        } else if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            sc = 3;
        }
        if (sc) {
            size_t nal_start = i + sc;
            uint8_t ntype = data[nal_start] & 0x1F;
            if (ntype == 5) break; /* Stop IMMEDIATELY before scanning 100KB IDR slice! */
            size_t j = nal_start + 1;
            while (j + 3 <= scan_lim) {
                if (data[j] == 0 && data[j + 1] == 0 &&
                    (data[j + 2] == 1 || (j + 3 < scan_lim && data[j + 2] == 0 && data[j + 3] == 1))) {
                    break;
                }
                j++;
            }
            size_t nal_end = (j + 3 <= scan_lim) ? j : scan_lim;
            size_t nlen = nal_end - nal_start;
            if (ntype == 7 && nlen > 3 && nlen <= MAX_PARAM_SIZE) {
                memcpy(hub->sps, data + nal_start, nlen);
                hub->sps_len = nlen;
            } else if (ntype == 8 && nlen > 1 && nlen <= MAX_PARAM_SIZE) {
                memcpy(hub->pps, data + nal_start, nlen);
                hub->pps_len = nlen;
            }
            if (hub->sps_len > 0 && hub->pps_len > 0) break;
            i = nal_end;
        } else {
            i++;
        }
    }
}

static void sub_enqueue_locked(stream_sub_t *sub, const uint8_t *data, size_t len,
                               uint32_t cam_ts, uint64_t now_us, uint8_t is_kf) {
    pthread_mutex_lock(&sub->lock);
    if (!sub->active) {
        pthread_mutex_unlock(&sub->lock);
        return;
    }
    if (sub->wait_kf && !is_kf && sub->channel < NUM_VIDEO_CHANNELS) {
        pthread_mutex_unlock(&sub->lock);
        return;
    }
    if (sub->count >= SUB_QUEUE_SLOTS) {
        /* Drop oldest frames; for video wait for next keyframe to prevent artifacts */
        while (sub->count > 0) {
            free(sub->slots[sub->head].data);
            sub->slots[sub->head].data = NULL;
            sub->head = (sub->head + 1) % SUB_QUEUE_SLOTS;
            sub->count--;
            sub->dropped++;
        }
        if (sub->channel < NUM_VIDEO_CHANNELS && !is_kf) {
            sub->wait_kf = 1;
            pthread_mutex_unlock(&sub->lock);
            return;
        }
    }
    uint8_t *copy = (uint8_t *)malloc(len);
    if (!copy) {
        pthread_mutex_unlock(&sub->lock);
        return;
    }
    memcpy(copy, data, len);
    frame_pkt_t *slot = &sub->slots[sub->tail];
    slot->data = copy;
    slot->len = len;
    slot->cam_ts = cam_ts;
    slot->mono_us = now_us;
    slot->is_keyframe = is_kf;
    slot->channel = (uint8_t)sub->channel;
    sub->tail = (sub->tail + 1) % SUB_QUEUE_SLOTS;
    sub->count++;
    if (is_kf) sub->wait_kf = 0;
    pthread_cond_signal(&sub->cond);
    pthread_mutex_unlock(&sub->lock);
}

static void channel_publish(int ch, const uint8_t *data, size_t len, uint8_t is_kf, uint32_t cam_ts) {
    if (ch < 0 || ch >= TOTAL_CHANNELS || !data || len == 0) return;
    channel_hub_t *hub = &g_channels[ch];
    uint64_t now_us = monotonic_us();
    uint64_t sec = now_us / 1000000ULL;

    pthread_mutex_lock(&hub->lock);
    hub->total_frames++;
    hub->last_frame_us = now_us;
    hub->last_cam_ts = cam_ts;

    int b = (int)(sec % 5);
    if (hub->win_sec[b] != sec) {
        hub->win_sec[b] = sec;
        hub->win_frames[b] = 0;
        hub->win_bytes[b] = 0;
    }
    hub->win_frames[b]++;
    hub->win_bytes[b] += (uint32_t)len;

    if (is_kf && ch < NUM_VIDEO_CHANNELS) {
        hub->total_keyframes++;
        if (hub->sps_len == 0 || hub->pps_len == 0 || (hub->total_keyframes % 30) == 1) {
            extract_sps_pps(hub, data, len);
        }
        if (len > hub->last_kf_cap) {
            size_t new_cap = (len + 8191U) & ~(size_t)8191U;
            uint8_t *kf_buf = (uint8_t *)realloc(hub->last_kf, new_cap);
            if (kf_buf) {
                hub->last_kf = kf_buf;
                hub->last_kf_cap = new_cap;
            }
        }
        if (hub->last_kf && len <= hub->last_kf_cap) {
            memcpy(hub->last_kf, data, len);
            hub->last_kf_len = len;
            hub->last_kf_ts = cam_ts;
            hub->last_kf_us = now_us;
        }
    }

    for (int i = 0; i < MAX_SUBSCRIBERS; i++) {
        if (hub->subs[i]) {
            sub_enqueue_locked(hub->subs[i], data, len, cam_ts, now_us, is_kf);
        }
    }
    pthread_mutex_unlock(&hub->lock);
    if (ch < NUM_VIDEO_CHANNELS) hw_notify_frame_size(ch, len, is_kf);
}

static void dispatch_packet(uint32_t ptype, const uint8_t *payload, size_t plen, uint32_t pts) {
    if (ptype == 0 && plen > 200) {
        int ch = (payload[21] >> 6) & 0x03;
        if (ch < 0 || ch >= NUM_VIDEO_CHANNELS) return;
        static const uint8_t sps_sc[5] = {0x00, 0x00, 0x00, 0x01, 0x67};
        size_t search_lim = plen < 320 ? plen : 320;
        const uint8_t *sps = memfind(payload, search_lim, sps_sc, 5);
        if (!sps) return;
        size_t off = (size_t)(sps - payload);
        g_ch_wait_kf[ch] = 0;
        channel_publish(ch, payload + off, plen - off, 1, pts);
    } else if (ptype == 1 && plen > 28) {
        int ch = payload[11] & 0x07;
        if (ch < 0 || ch >= NUM_VIDEO_CHANNELS || g_ch_wait_kf[ch]) return;
        static const uint8_t sc4[4] = {0x00, 0x00, 0x00, 0x01};
        size_t search_lim = plen < 64 ? plen : 64;
        if (search_lim <= 16) return;
        const uint8_t *sl = memfind(payload + 16, search_lim - 16, sc4, 4);
        if (!sl) return;
        size_t off = (size_t)(sl - payload);
        channel_publish(ch, payload + off, plen - off, 0, pts);
    } else if (ptype == 3 && plen > 0 && plen <= 4096) {
        channel_publish(CH_AUDIO, payload, plen, 0, pts);
    }
}

static void demux_feed_bytes(const uint8_t *data, size_t len) {
    if (!data || len == 0) return;
    pthread_mutex_lock(&g_demux_lock);

    while (len > 0) {
        size_t space = DEMUX_BUF_CAP - g_demux_len;
        if (space == 0) {
            g_demux_len = 0;
            g_demux_synced = 0;
            space = DEMUX_BUF_CAP;
        }
        size_t chunk = (len < space) ? len : space;
        memcpy(g_demux_buf + g_demux_len, data, chunk);
        g_demux_len += chunk;
        data += chunk;
        len -= chunk;

        /* Cursor-based parse: zero per-packet memmove (single compaction at end of chunk) */
        size_t off = 0;
        for (;;) {
            size_t rem = g_demux_len - off;
            const uint8_t *cur = g_demux_buf + off;

            if (!g_demux_synced) {
                ssize_t pos = find_sync(cur, rem);
                if (pos == -2) break;
                if (pos == -1) {
                    if (rem > 64) off = g_demux_len - 64;
                    break;
                }
                off += (size_t)pos;
                g_demux_synced = 1;
                g_ch_wait_kf[0] = g_ch_wait_kf[1] = g_ch_wait_kf[2] = 1;
                continue;
            }

            if (is_file_magic(cur, rem, 0)) {
                off += 16;
                g_ch_wait_kf[0] = g_ch_wait_kf[1] = g_ch_wait_kf[2] = 1;
                continue;
            }

            if (rem < 18) break;

            if (!is_valid_hdr(cur, rem, 0)) {
                g_demux_synced = 0;
                off += 1;
                continue;
            }

            uint32_t ptype = read_le32(cur);
            uint32_t plen  = read_le32(cur + 4);
            uint32_t pts   = read_le32(cur + 8);
            size_t total_needed = 12 + (size_t)plen;
            if (rem < total_needed + 18) break;

            if (!is_valid_hdr(cur, rem, total_needed) &&
                !is_file_magic(cur, rem, total_needed)) {
                g_demux_synced = 0;
                off += 1;
                continue;
            }

            dispatch_packet(ptype, cur + 12, plen, pts);
            off += total_needed;
        }
        if (off > 0) {
            size_t left = g_demux_len - off;
            if (left > 0) memmove(g_demux_buf, g_demux_buf + off, left);
            g_demux_len = left;
        }
    }

    pthread_mutex_unlock(&g_demux_lock);
}

/* ---- Primary source: Unix domain socket fed by libipc365_hook.so ---- */
static void *hook_ingest_thread(void *arg) {
    (void)arg;
    unlink(LIVE_SOCK_PATH);

    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) {
        cfw_log("[HOOK-SRV] socket failed errno=%d", errno);
        return NULL;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", LIVE_SOCK_PATH);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        cfw_log("[HOOK-SRV] bind failed errno=%d", errno);
        close(srv);
        return NULL;
    }
    chmod(LIVE_SOCK_PATH, 0666);
    listen(srv, 4);
    cfw_log("[HOOK-SRV] Listening on %s", LIVE_SOCK_PATH);

    uint8_t buf[32768];
    while (g_running) {
        struct pollfd pfd = { .fd = srv, .events = POLLIN };
        int pr = poll(&pfd, 1, 500);
        if (pr <= 0) continue;

        int cli = accept(srv, NULL, NULL);
        if (cli < 0) continue;
        int rcvbuf = 131072;
        setsockopt(cli, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

        cfw_log("[HOOK-SRV] zrt_app LD_PRELOAD hook connected (real-time mode!)");
        g_hook_active = 1;
        g_hook_last_us = monotonic_us();

        pthread_mutex_lock(&g_demux_lock);
        g_demux_len = 0;
        g_demux_synced = 0;
        pthread_mutex_unlock(&g_demux_lock);

        while (g_running) {
            struct pollfd cp = { .fd = cli, .events = POLLIN };
            int r = poll(&cp, 1, 1000);
            if (r < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (r == 0) {
                /* Keep active if data arrived within last 10s */
                if (monotonic_us() - g_hook_last_us > 10000000ULL) {
                    g_hook_active = 0;
                }
                continue;
            }
            ssize_t n = recv(cli, buf, sizeof(buf), 0);
            if (n <= 0) break;
            g_hook_active = 1;
            g_hook_last_us = monotonic_us();
            demux_feed_bytes(buf, (size_t)n);
        }
        close(cli);
        g_hook_active = 0;
        cfw_log("[HOOK-SRV] hook client disconnected, SD tail fallback ready");
    }

    close(srv);
    unlink(LIVE_SOCK_PATH);
    return NULL;
}

/* ---- Fallback source: tail active /media/YYYY-MM-DD/file.264 ---- */
static int ends_with_str(const char *s, const char *suf) {
    size_t sl = strlen(s), xl = strlen(suf);
    return (sl >= xl && strcmp(s + sl - xl, suf) == 0);
}

static int find_newest_264(char *out_path, size_t out_sz) {
    DIR *root = opendir("/media");
    if (!root) return -1;
    /* Pick ONLY the newest YYYY-MM-DD directory first to avoid scanning old days on FAT32 */
    char best_day[64] = {0};
    struct dirent *de;
    while ((de = readdir(root)) != NULL) {
        if (strncmp(de->d_name, "202", 3) != 0) continue;
        if (strcmp(de->d_name, best_day) > 0) {
            snprintf(best_day, sizeof(best_day), "%.63s", de->d_name);
        }
    }
    closedir(root);
    if (!best_day[0]) return -1;

    char dpath[128];
    snprintf(dpath, sizeof(dpath), "/media/%s", best_day);
    DIR *sub = opendir(dpath);
    if (!sub) return -1;
    char best_file[128] = {0};
    struct dirent *fe;
    while ((fe = readdir(sub)) != NULL) {
        if (!ends_with_str(fe->d_name, ".264")) continue;
        if (strcmp(fe->d_name, best_file) > 0) {
            snprintf(best_file, sizeof(best_file), "%.127s", fe->d_name);
        }
    }
    closedir(sub);
    if (!best_file[0]) return -1;
    snprintf(out_path, out_sz, "/media/%s/%s", best_day, best_file);
    return 0;
}

static void *sd_tail_thread(void *arg) {
    (void)arg;
    uint8_t buf[32768];
    char cur_path[256] = {0};
    char cand_path[256] = {0};
    int fd = -1;
    int64_t off = 0;
    int ticks = 60;

    while (g_running) {
        if (g_hook_active && (monotonic_us() - g_hook_last_us < 8000000ULL)) {
            if (fd >= 0) {
                close(fd);
                fd = -1;
                cur_path[0] = '\0';
            }
            /* Low-overhead metadata refresh every ~30s (60 * 500ms) so SD bus stays idle for zrt_app */
            if (++ticks >= 60) {
                ticks = 0;
                if (find_newest_264(cand_path, sizeof(cand_path)) == 0) {
                    struct stat st;
                    uint64_t sz = (stat(cand_path, &st) == 0) ? (uint64_t)st.st_size : 0;
                    pthread_mutex_lock(&g_file_lock);
                    snprintf(g_active_file, sizeof(g_active_file), "%s", cand_path);
                    g_active_bytes = sz;
                    pthread_mutex_unlock(&g_file_lock);
                }
            }
            usleep(500000);
            continue;
        }

        if (fd < 0 || ++ticks >= 25) {
            ticks = 0;
            if (find_newest_264(cand_path, sizeof(cand_path)) == 0) {
                if (strcmp(cand_path, cur_path) != 0) {
                    int nfd = open(cand_path, O_RDONLY);
                    if (nfd >= 0) {
                        if (fd >= 0) close(fd);
                        fd = nfd;
                        int64_t sz = (int64_t)lseek(fd, 0, SEEK_END);
                        if (sz < 0) sz = 0;
                        if (cur_path[0] == '\0' && sz > 131072LL) {
                            off = ((sz - 131072LL) / 4096LL) * 4096LL;
                        } else {
                            off = 0;
                        }
                        snprintf(cur_path, sizeof(cur_path), "%s", cand_path);
                        cfw_log("[SD-TAIL] Opened %s (sz=%lld off=%lld)", cur_path, (long long)sz, (long long)off);
                    }
                }
            }
        }

        int did_work = 0;
        if (fd >= 0) {
            int64_t sz = (int64_t)lseek(fd, 0, SEEK_END);
            if (sz < 0) {
                close(fd);
                fd = -1;
                cur_path[0] = '\0';
            } else {
                pthread_mutex_lock(&g_file_lock);
                snprintf(g_active_file, sizeof(g_active_file), "%s", cur_path);
                g_active_bytes = (uint64_t)sz;
                pthread_mutex_unlock(&g_file_lock);

                if (sz - off > 1572864LL) {
                    off = ((sz - 131072LL) / 4096LL) * 4096LL;
                }
                while (sz > off && g_running && !g_hook_active) {
                    int64_t avail = sz - off;
                    size_t to_read = (avail > (int64_t)sizeof(buf)) ? sizeof(buf) : (size_t)avail;
                    if (lseek(fd, (off_t)off, SEEK_SET) < 0) break;
                    ssize_t n = read(fd, buf, to_read);
                    if (n <= 0) break;
                    demux_feed_bytes(buf, (size_t)n);
                    off += n;
                    did_work = 1;
                }
            }
        }
        if (!did_work) {
            usleep(fd < 0 ? 250000 : 40000);
        }
    }
    if (fd >= 0) close(fd);
    return NULL;
}

void stream_hub_init(void) {
    for (int i = 0; i < TOTAL_CHANNELS; i++) {
        memset(&g_channels[i], 0, sizeof(channel_hub_t));
        g_channels[i].ch = i;
        pthread_mutex_init(&g_channels[i].lock, NULL);
    }
}

void stream_hub_start(void) {
    pthread_create(&g_hook_thread, NULL, hook_ingest_thread, NULL);
    pthread_create(&g_ingest_thread, NULL, sd_tail_thread, NULL);
}

void stream_hub_stop(void) {
    pthread_join(g_hook_thread, NULL);
    pthread_join(g_ingest_thread, NULL);
}

stream_sub_t *stream_subscribe(int ch) {
    if (ch < 0 || ch >= TOTAL_CHANNELS) return NULL;
    stream_sub_t *sub = (stream_sub_t *)calloc(1, sizeof(stream_sub_t));
    if (!sub) return NULL;
    sub->active = 1;
    sub->channel = ch;
    sub->wait_kf = (ch < NUM_VIDEO_CHANNELS) ? 1 : 0;
    pthread_mutex_init(&sub->lock, NULL);
    pthread_cond_init(&sub->cond, NULL);

    channel_hub_t *hub = &g_channels[ch];
    pthread_mutex_lock(&hub->lock);
    int placed = 0;
    for (int i = 0; i < MAX_SUBSCRIBERS; i++) {
        if (!hub->subs[i]) {
            hub->subs[i] = sub;
            placed = 1;
            break;
        }
    }
    if (placed && ch < NUM_VIDEO_CHANNELS && hub->last_kf && hub->last_kf_len > 0) {
        sub_enqueue_locked(sub, hub->last_kf, hub->last_kf_len, hub->last_kf_ts, hub->last_kf_us, 1);
    }
    pthread_mutex_unlock(&hub->lock);

    if (!placed) {
        pthread_cond_destroy(&sub->cond);
        pthread_mutex_destroy(&sub->lock);
        free(sub);
        return NULL;
    }
    return sub;
}

void stream_unsubscribe(stream_sub_t *sub) {
    if (!sub) return;
    channel_hub_t *hub = &g_channels[sub->channel];
    pthread_mutex_lock(&hub->lock);
    for (int i = 0; i < MAX_SUBSCRIBERS; i++) {
        if (hub->subs[i] == sub) {
            hub->subs[i] = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&hub->lock);

    pthread_mutex_lock(&sub->lock);
    sub->active = 0;
    while (sub->count > 0) {
        free(sub->slots[sub->head].data);
        sub->slots[sub->head].data = NULL;
        sub->head = (sub->head + 1) % SUB_QUEUE_SLOTS;
        sub->count--;
    }
    pthread_cond_broadcast(&sub->cond);
    pthread_mutex_unlock(&sub->lock);

    pthread_cond_destroy(&sub->cond);
    pthread_mutex_destroy(&sub->lock);
    free(sub);
}

int stream_sub_pop(stream_sub_t *sub, frame_pkt_t *out, int timeout_ms) {
    if (!sub || !out) return -1;
    pthread_mutex_lock(&sub->lock);
    while (sub->count == 0 && sub->active && g_running) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += timeout_ms / 1000;
        ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        int rc = pthread_cond_timedwait(&sub->cond, &sub->lock, &ts);
        if (rc == ETIMEDOUT) break;
    }
    if (sub->count == 0) {
        pthread_mutex_unlock(&sub->lock);
        return 0;
    }
    *out = sub->slots[sub->head];
    sub->slots[sub->head].data = NULL;
    sub->head = (sub->head + 1) % SUB_QUEUE_SLOTS;
    sub->count--;
    pthread_mutex_unlock(&sub->lock);
    return 1;
}

int stream_hub_is_hook_active(void) {
    return g_hook_active && (monotonic_us() - g_hook_last_us < 8000000ULL);
}

void stream_hub_get_active_file(char *out, size_t cap, uint64_t *bytes_out) {
    pthread_mutex_lock(&g_file_lock);
    if (out && cap > 0) snprintf(out, cap, "%s", g_active_file);
    if (bytes_out) *bytes_out = g_active_bytes;
    pthread_mutex_unlock(&g_file_lock);
}

int channel_get_sps_pps_b64(int ch, char *sps_b64, size_t sps_cap, char *pps_b64, size_t pps_cap,
                            char *profile_hex, size_t prof_cap) {
    if (ch < 0 || ch >= NUM_VIDEO_CHANNELS) return 0;
    channel_hub_t *hub = &g_channels[ch];
    pthread_mutex_lock(&hub->lock);
    int ok = (hub->sps_len >= 4 && hub->pps_len >= 2);
    if (ok) {
        base64_encode(hub->sps, hub->sps_len, sps_b64, sps_cap);
        base64_encode(hub->pps, hub->pps_len, pps_b64, pps_cap);
        snprintf(profile_hex, prof_cap, "%02X%02X%02X", hub->sps[1], hub->sps[2], hub->sps[3]);
    }
    pthread_mutex_unlock(&hub->lock);
    return ok;
}

int channel_get_stats(int ch, double *fps, double *kbps, uint64_t *frames, uint64_t *kfs, int *clients) {
    if (ch < 0 || ch >= TOTAL_CHANNELS) return -1;
    channel_hub_t *hub = &g_channels[ch];
    uint64_t now_sec = monotonic_us() / 1000000ULL;

    pthread_mutex_lock(&hub->lock);
    uint32_t sum_f = 0, sum_b = 0;
    int active_buckets = 0;
    for (int i = 0; i < 5; i++) {
        if (hub->win_sec[i] > 0 && now_sec >= hub->win_sec[i] && (now_sec - hub->win_sec[i]) <= 5) {
            sum_f += hub->win_frames[i];
            sum_b += hub->win_bytes[i];
            active_buckets++;
        }
    }
    double denom = active_buckets > 0 ? (double)(active_buckets < 5 ? active_buckets : 5) : 1.0;
    if (fps) *fps = (sum_f > 0) ? ((double)sum_f / denom) : 0.0;
    if (kbps) *kbps = (sum_b > 0) ? ((double)sum_b * 8.0 / (denom * 1000.0)) : 0.0;
    if (frames) *frames = hub->total_frames;
    if (kfs) *kfs = hub->total_keyframes;
    if (clients) {
        int c = 0;
        for (int i = 0; i < MAX_SUBSCRIBERS; i++) {
            if (hub->subs[i]) c++;
        }
        *clients = c;
    }
    pthread_mutex_unlock(&hub->lock);
    return 0;
}

int stream_get_last_keyframe(int ch, uint8_t *out, size_t cap) {
    if (ch < 0 || ch >= NUM_VIDEO_CHANNELS || !out || cap == 0) return -1;
    channel_hub_t *hub = &g_channels[ch];
    pthread_mutex_lock(&hub->lock);
    int n = -1;
    if (hub->last_kf && hub->last_kf_len > 0 && hub->last_kf_len <= cap) {
        memcpy(out, hub->last_kf, hub->last_kf_len);
        n = (int)hub->last_kf_len;
    }
    pthread_mutex_unlock(&hub->lock);
    return n;
}
