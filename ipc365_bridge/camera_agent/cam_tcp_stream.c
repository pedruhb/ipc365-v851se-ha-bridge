/*
 * cam_tcp_stream.c — Ultra-lightweight direct LAN TCP streamer for Allwinner V851SE / IPC365
 *
 * Usage:
 *   /tmp/cam_tcp_stream [port] [allowed_client_ip]
 *
 * Streams the active /media/YYYY-MM-DD/HH-MM-SS.264 recording directly over TCP (default port 9000),
 * bypassing ADB's 4KB stop-and-wait bottleneck, using <200 KB RAM and <0.5% CPU on the camera.
 *
 * Security:
 * - When allowed_client_ip is passed (automatically provided by bridge.py), connections from any
 *   other IP on the LAN are immediately rejected without interrupting the active bridge stream.
 */

#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#define INITIAL_TAIL_BYTES  (131072LL)  /* Start 128 KB before live edge for fast keyframe sync */
#define CATCHUP_LAG_BYTES   (1048576LL) /* Auto-jump to live edge only if > 1 MB behind (avoids daytime GOP drops) */
#define READ_BUF_SIZE       (32768)
#define POLL_MS             (40)       /* 40 ms file-growth poll */
#define RESCAN_TICKS        (25)       /* Check for new 10-min .264 file every ~1s */
#define LOG_PATH            "/tmp/cam_tcp.log"

static int g_has_allow_ip = 0;
static uint32_t g_allow_ip = 0;

static void log_msg(const char *fmt, ...) {
    FILE *fp = fopen(LOG_PATH, "a");
    if (!fp) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(fp, fmt, ap);
    fprintf(fp, "\n");
    va_end(ap);
    fclose(fp);
}

static int is_peer_allowed(const struct sockaddr_in *peer) {
    if (!g_has_allow_ip) return 1;
    return peer->sin_addr.s_addr == g_allow_ip;
}

static int ends_with(const char *s, const char *suffix) {
    size_t sl = strlen(s), xl = strlen(suffix);
    return (sl >= xl) && (strcmp(s + sl - xl, suffix) == 0);
}

// Scans ALL /media/202* folders and picks the lexicographically newest YYYY-MM-DD/file.264
static int find_newest_264(char *out_path, size_t out_sz) {
    DIR *root = opendir("/media");
    if (!root) return -1;

    char best_rel[512] = {0};
    struct dirent *de;
    while ((de = readdir(root)) != NULL) {
        if (strncmp(de->d_name, "202", 3) != 0) continue;

        char dir_path[256];
        snprintf(dir_path, sizeof(dir_path), "/media/%s", de->d_name);
        DIR *sub = opendir(dir_path);
        if (!sub) continue;

        struct dirent *fe;
        while ((fe = readdir(sub)) != NULL) {
            if (!ends_with(fe->d_name, ".264")) continue;
            char rel[512];
            snprintf(rel, sizeof(rel), "%s/%s", de->d_name, fe->d_name);
            if (strcmp(rel, best_rel) > 0) {
                snprintf(best_rel, sizeof(best_rel), "%s", rel);
            }
        }
        closedir(sub);
    }
    closedir(root);

    if (!best_rel[0]) return -1;
    snprintf(out_path, out_sz, "/media/%s", best_rel);
    return 0;
}

static int send_all(int sock, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        struct pollfd pfd;
        pfd.fd = sock;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 5000);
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
    return 0;
}

static void configure_client_sock(int csock) {
    int one = 1;
    setsockopt(csock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(csock, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
}

/* Returns a newly accepted allowed client fd if takeover happened, else -1 */
static int stream_client(int srv_sock, int csock) {
    configure_client_sock(csock);
    log_msg("client connected");

    static uint8_t buf[READ_BUF_SIZE];
    char cur_path[512] = {0};
    char cand_path[512] = {0};
    int fd = -1;
    int64_t off = 0;
    int ticks = RESCAN_TICKS;
    int sent_first = 0;
    int next_client = -1;

    for (;;) {
        if (fd < 0 || ++ticks >= RESCAN_TICKS) {
            ticks = 0;
            if (find_newest_264(cand_path, sizeof(cand_path)) == 0) {
                if (strcmp(cand_path, cur_path) != 0) {
                    int nfd = open(cand_path, O_RDONLY);
                    if (nfd >= 0) {
                        if (fd >= 0) close(fd);
                        fd = nfd;
                        int64_t sz = (int64_t)lseek(fd, 0, SEEK_END);
                        if (sz < 0) sz = 0;
                        if (cur_path[0] == '\0' && sz > INITIAL_TAIL_BYTES) {
                            off = ((sz - INITIAL_TAIL_BYTES) / 4096LL) * 4096LL;
                        } else {
                            off = 0;
                        }
                        snprintf(cur_path, sizeof(cur_path), "%s", cand_path);
                        log_msg("open %s sz=%lld off=%lld", cur_path, (long long)sz, (long long)off);
                    } else {
                        log_msg("open failed %s errno=%d", cand_path, errno);
                    }
                }
            } else if (fd < 0) {
                log_msg("find_newest_264 failed errno=%d", errno);
            }
        }

        int did_work = 0;
        if (fd >= 0) {
            int64_t sz = (int64_t)lseek(fd, 0, SEEK_END);
            if (sz < 0) {
                log_msg("lseek failed errno=%d", errno);
                close(fd);
                fd = -1;
                cur_path[0] = '\0';
            } else {
                if (sz - off > CATCHUP_LAG_BYTES) {
                    off = ((sz - INITIAL_TAIL_BYTES) / 4096LL) * 4096LL;
                }
                while (sz > off) {
                    int64_t avail = sz - off;
                    size_t to_read = (avail > (int64_t)sizeof(buf)) ? sizeof(buf) : (size_t)avail;
                    if (lseek(fd, (off_t)off, SEEK_SET) < 0) break;
                    ssize_t n = read(fd, buf, to_read);
                    if (n <= 0) {
                        log_msg("read returned %d errno=%d", (int)n, errno);
                        break;
                    }
                    if (send_all(csock, buf, (size_t)n) != 0) {
                        log_msg("send_all failed errno=%d", errno);
                        close(fd);
                        return -1;
                    }
                    if (!sent_first) {
                        sent_first = 1;
                        log_msg("first chunk sent: %d bytes", (int)n);
                    }
                    off += n;
                    did_work = 1;
                }
            }
        }

        struct pollfd pfds[2];
        pfds[0].fd = srv_sock;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = csock;
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;

        int wait_ms = did_work ? 0 : (fd < 0 ? 200 : POLL_MS);
        int pr = poll(pfds, 2, wait_ms);
        if (pr > 0) {
            if (pfds[0].revents & POLLIN) {
                struct sockaddr_in peer;
                socklen_t plen = sizeof(peer);
                int cand_sock = accept(srv_sock, (struct sockaddr *)&peer, &plen);
                if (cand_sock >= 0) {
                    if (is_peer_allowed(&peer)) {
                        log_msg("allowed client takeover from %s", inet_ntoa(peer.sin_addr));
                        next_client = cand_sock;
                        break;
                    } else {
                        log_msg("rejected unauthorized peer %s", inet_ntoa(peer.sin_addr));
                        close(cand_sock);
                    }
                }
            }
            if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
                char tmp[16];
                ssize_t r = recv(csock, tmp, sizeof(tmp), MSG_DONTWAIT);
                if (r <= 0) {
                    log_msg("client disconnected");
                    break;
                }
            }
        }
    }

    if (fd >= 0) close(fd);
    return next_client;
}

int main(int argc, char **argv) {
    int port = (argc >= 2) ? atoi(argv[1]) : 9000;
    if (port <= 0 || port > 65535) port = 9000;

    if (argc >= 3 && argv[2][0] != '\0') {
        struct in_addr ina;
        if (inet_aton(argv[2], &ina) != 0) {
            g_allow_ip = ina.s_addr;
            g_has_allow_ip = 1;
        }
    }

    signal(SIGPIPE, SIG_IGN);

    FILE *fp = fopen(LOG_PATH, "w");
    if (fp) {
        fprintf(fp, "start port=%d allow_ip=%s\n", port, g_has_allow_ip ? argv[2] : "*");
        fclose(fp);
    }

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        log_msg("socket failed errno=%d", errno);
        perror("socket");
        return 1;
    }

    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        log_msg("bind failed errno=%d", errno);
        perror("bind");
        close(srv);
        return 2;
    }

    if (listen(srv, 4) < 0) {
        log_msg("listen failed errno=%d", errno);
        perror("listen");
        close(srv);
        return 3;
    }

    log_msg("listening on 0.0.0.0:%d (allow=%s)", port, g_has_allow_ip ? argv[2] : "*");

    int pending_csock = -1;
    for (;;) {
        int csock = pending_csock;
        pending_csock = -1;
        if (csock < 0) {
            struct sockaddr_in peer;
            socklen_t plen = sizeof(peer);
            csock = accept(srv, (struct sockaddr *)&peer, &plen);
            if (csock < 0) {
                if (errno == EINTR) continue;
                struct pollfd dummy = { -1, 0, 0 };
                poll(&dummy, 0, 100);
                continue;
            }
            if (!is_peer_allowed(&peer)) {
                log_msg("rejected unauthorized peer %s", inet_ntoa(peer.sin_addr));
                close(csock);
                continue;
            }
        }
        pending_csock = stream_client(srv, csock);
        close(csock);
    }

    close(srv);
    return 0;
}
