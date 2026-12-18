/*
 * libipc365_hook.c — Safe LD_PRELOAD hook for zrt_app on Allwinner V851SE (musl 1.1.24 armhf)
 *
 * Features:
 * 1. Intercepts open/write/close and fopen/fdopen/fwrite/fclose on active *.264 recordings
 *    and streams bytes immediately to ipc365d via Unix domain socket (/tmp/ipc365_live.sock).
 * 2. Recording ON/OFF control (/tmp/ipc365_rec.state):
 *    When "0", live video keeps streaming to ipc365d while SD disk writes are skipped
 *    (zero SD card wear, zero disk growth, instant toggle without restarting zrt_app).
 * 3. Privacy / Cloud Block (/tmp/ipc365_block_cloud):
 *    When "1", blocks outbound TCP connect() and UDP sendto() to external internet IPs
 *    while keeping loopback, LAN (RFC1918), DNS (53), and NTP (123) working.
 *
 * Fail-open guarantee: if ipc365d is stopped or socket unavailable, zrt_app behaves normally.
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define LIVE_SOCK_PATH   "/tmp/ipc365_live.sock"
#define REC_STATE_PATH   "/tmp/ipc365_rec.state"
#define CLOUD_BLOCK_PATH "/tmp/ipc365_block_cloud"
#define HOOK_LOG_PATH    "/tmp/ipc365_hook.log"
#define MAX_TRACKED_FD   512
#define MAX_TRACKED_FP   16

typedef int     (*orig_open_t)(const char *, int, ...);
typedef ssize_t (*orig_write_t)(int, const void *, size_t);
typedef int     (*orig_close_t)(int);
typedef int     (*orig_connect_t)(int, const struct sockaddr *, socklen_t);
typedef ssize_t (*orig_sendto_t)(int, const void *, size_t, int, const struct sockaddr *, socklen_t);
typedef FILE   *(*orig_fopen_t)(const char *, const char *);
typedef FILE   *(*orig_fdopen_t)(int, const char *);
typedef size_t  (*orig_fwrite_t)(const void *, size_t, size_t, FILE *);
typedef int     (*orig_fclose_t)(FILE *);

static orig_open_t    real_open = NULL;
static orig_write_t   real_write = NULL;
static orig_close_t   real_close = NULL;
static orig_connect_t real_connect = NULL;
static orig_sendto_t  real_sendto = NULL;
static orig_fopen_t   real_fopen = NULL;
static orig_fdopen_t  real_fdopen = NULL;
static orig_fwrite_t  real_fwrite = NULL;
static orig_fclose_t  real_fclose = NULL;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_is_264_fd[MAX_TRACKED_FD];
static FILE *g_264_fps[MAX_TRACKED_FP];
static int g_sock_fd = -1;
static time_t g_last_conn_try = 0;
static int g_log_lines = 0;

static int g_rec_enabled = 1;
static time_t g_rec_checked = 0;

static int g_block_cloud = 0;
static time_t g_cloud_checked = 0;

static void resolve_syms(void) {
    if (!real_open)    real_open    = (orig_open_t)dlsym(RTLD_NEXT, "open");
    if (!real_write)   real_write   = (orig_write_t)dlsym(RTLD_NEXT, "write");
    if (!real_close)   real_close   = (orig_close_t)dlsym(RTLD_NEXT, "close");
    if (!real_connect) real_connect = (orig_connect_t)dlsym(RTLD_NEXT, "connect");
    if (!real_sendto)  real_sendto  = (orig_sendto_t)dlsym(RTLD_NEXT, "sendto");
    if (!real_fopen)   real_fopen   = (orig_fopen_t)dlsym(RTLD_NEXT, "fopen");
    if (!real_fdopen)  real_fdopen  = (orig_fdopen_t)dlsym(RTLD_NEXT, "fdopen");
    if (!real_fwrite)  real_fwrite  = (orig_fwrite_t)dlsym(RTLD_NEXT, "fwrite");
    if (!real_fclose)  real_fclose  = (orig_fclose_t)dlsym(RTLD_NEXT, "fclose");
}

static void hook_log(const char *msg) {
    if (g_log_lines >= 40 || !real_open || !real_write || !real_close) return;
    g_log_lines++;
    int fd = real_open(HOOK_LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        real_write(fd, msg, strlen(msg));
        real_write(fd, "\n", 1);
        real_close(fd);
    }
}

static int is_264_path(const char *path) {
    if (!path) return 0;
    size_t l = strlen(path);
    return (l > 4 && strcmp(path + l - 4, ".264") == 0);
}

static void track_fp(FILE *fp) {
    if (!fp) return;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_TRACKED_FP; i++) {
        if (g_264_fps[i] == fp) { pthread_mutex_unlock(&g_lock); return; }
    }
    for (int i = 0; i < MAX_TRACKED_FP; i++) {
        if (!g_264_fps[i]) { g_264_fps[i] = fp; break; }
    }
    pthread_mutex_unlock(&g_lock);
}

static void untrack_fp(FILE *fp) {
    if (!fp) return;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_TRACKED_FP; i++) {
        if (g_264_fps[i] == fp) g_264_fps[i] = NULL;
    }
    pthread_mutex_unlock(&g_lock);
}

static int is_tracked_fp(FILE *fp) {
    for (int i = 0; i < MAX_TRACKED_FP; i++) {
        if (g_264_fps[i] == fp) return 1;
    }
    return 0;
}

static int read_flag_file(const char *path, int def_val) {
    resolve_syms();
    if (!real_open || !real_close) return def_val;
    int fd = real_open(path, O_RDONLY);
    if (fd < 0) return def_val;
    char buf[8];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    real_close(fd);
    if (n <= 0) return def_val;
    return (buf[0] == '0') ? 0 : 1;
}

static int get_rec_enabled(void) {
    time_t now = time(NULL);
    if (now != g_rec_checked) {
        g_rec_checked = now;
        g_rec_enabled = read_flag_file(REC_STATE_PATH, 1);
    }
    return g_rec_enabled;
}

static int get_block_cloud(void) {
    time_t now = time(NULL);
    if (now - g_cloud_checked >= 2) {
        g_cloud_checked = now;
        g_block_cloud = read_flag_file(CLOUD_BLOCK_PATH, 0);
    }
    return g_block_cloud;
}

static void push_live_locked(const void *buf, size_t count) {
    if (g_sock_fd < 0) {
        time_t now = time(NULL);
        if (now - g_last_conn_try < 1) return;
        g_last_conn_try = now;

        int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (s < 0) return;
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", LIVE_SOCK_PATH);
        if (real_connect && real_connect(s, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            int fl = fcntl(s, F_GETFL, 0);
            if (fl >= 0) fcntl(s, F_SETFL, fl | O_NONBLOCK);
            int sndbuf = 131072;
            setsockopt(s, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
            g_sock_fd = s;
            hook_log("connected to /tmp/ipc365_live.sock");
        } else {
            if (real_close) real_close(s);
            return;
        }
    }

    const uint8_t *p = (const uint8_t *)buf;
    size_t rem = count;
    int retries = 0;
    while (rem > 0) {
        ssize_t n = send(g_sock_fd, p, rem, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            p += n;
            rem -= (size_t)n;
            retries = 0;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (++retries > 3) break;
            struct pollfd pfd = { .fd = g_sock_fd, .events = POLLOUT };
            if (poll(&pfd, 1, 15) <= 0) break;
        } else {
            if (real_close) real_close(g_sock_fd);
            g_sock_fd = -1;
            break;
        }
    }
}

static int is_local_or_lan_ipv4(uint32_t ip_net) {
    uint32_t ip = ntohl(ip_net);
    uint8_t a = (uint8_t)(ip >> 24);
    uint8_t b = (uint8_t)((ip >> 16) & 0xFF);
    if (a == 127) return 1;
    if (a == 10)  return 1;
    if (a == 192 && b == 168) return 1;
    if (a == 172 && b >= 16 && b <= 31) return 1;
    if (a == 169 && b == 254) return 1;
    if (ip == 0 || ip == 0xFFFFFFFFU) return 1;
    return 0;
}

static int should_block_sockaddr(const struct sockaddr *addr) {
    if (!addr || addr->sa_family != AF_INET || !get_block_cloud()) return 0;
    const struct sockaddr_in *sin = (const struct sockaddr_in *)addr;
    uint16_t port = ntohs(sin->sin_port);
    if (is_local_or_lan_ipv4(sin->sin_addr.s_addr) || port == 53 || port == 123) return 0;
    return 1;
}

static int is_pwm9_path(const char *path) {
    return (path && strstr(path, "/pwm9/") != NULL);
}

int open(const char *pathname, int flags, ...) {
    resolve_syms();
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    /* Give ipc365d exclusive control over White LED (PWM9) so zrt_app never turns it back ON */
    if (((flags & (O_WRONLY | O_RDWR)) != 0) && is_pwm9_path(pathname)) {
        return real_open("/dev/null", O_WRONLY, 0);
    }
    int fd = real_open(pathname, flags, mode);
    if (fd >= 0 && fd < MAX_TRACKED_FD) {
        int match = ((flags & (O_WRONLY | O_RDWR)) != 0) && is_264_path(pathname);
        g_is_264_fd[fd] = (uint8_t)match;
        if (match) hook_log(pathname);
    }
    return fd;
}

ssize_t write(int fd, const void *buf, size_t count) {
    resolve_syms();
    if (fd >= 0 && fd < MAX_TRACKED_FD && g_is_264_fd[fd] && count > 0) {
        pthread_mutex_lock(&g_lock);
        push_live_locked(buf, count);
        pthread_mutex_unlock(&g_lock);
        if (!get_rec_enabled()) {
            return (ssize_t)count;
        }
    }
    return real_write(fd, buf, count);
}

int close(int fd) {
    resolve_syms();
    if (fd >= 0 && fd < MAX_TRACKED_FD) {
        g_is_264_fd[fd] = 0;
    }
    return real_close(fd);
}

FILE *fopen(const char *pathname, const char *mode) {
    resolve_syms();
    if (mode && (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+')) && is_pwm9_path(pathname)) {
        return real_fopen("/dev/null", "w");
    }
    FILE *fp = real_fopen(pathname, mode);
    if (fp && mode && (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+')) && is_264_path(pathname)) {
        track_fp(fp);
        hook_log(pathname);
    }
    return fp;
}

FILE *fdopen(int fd, const char *mode) {
    resolve_syms();
    FILE *fp = real_fdopen(fd, mode);
    if (fp && fd >= 0 && fd < MAX_TRACKED_FD && g_is_264_fd[fd]) {
        track_fp(fp);
        hook_log("fdopen(.264)");
    }
    return fp;
}

size_t fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream) {
    resolve_syms();
    size_t total = size * nmemb;
    if (total > 0 && is_tracked_fp(stream)) {
        pthread_mutex_lock(&g_lock);
        push_live_locked(ptr, total);
        pthread_mutex_unlock(&g_lock);
        if (!get_rec_enabled()) {
            return nmemb;
        }
    }
    return real_fwrite(ptr, size, nmemb, stream);
}

int fclose(FILE *stream) {
    resolve_syms();
    untrack_fp(stream);
    return real_fclose(stream);
}

int connect(int sockfd, const struct sockaddr *addr, socklen_t addrlen) {
    resolve_syms();
    if (should_block_sockaddr(addr)) {
        /* Pace blocked cloud/P2P reconnect threads so they don't spin CPU in tight retry loops */
        usleep(80000);
        errno = ECONNREFUSED;
        return -1;
    }
    return real_connect(sockfd, addr, addrlen);
}

ssize_t sendto(int sockfd, const void *buf, size_t len, int flags,
               const struct sockaddr *dest_addr, socklen_t addrlen) {
    resolve_syms();
    if (should_block_sockaddr(dest_addr)) {
        usleep(80000);
        errno = ECONNREFUSED;
        return -1;
    }
    return real_sendto(sockfd, buf, len, flags, dest_addr, addrlen);
}
