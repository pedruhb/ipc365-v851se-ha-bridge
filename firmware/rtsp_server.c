#include "ipc365_common.h"

#include <arpa/inet.h>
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
#include <unistd.h>

#define RTP_MTU 1380

typedef struct {
    int sock;
    struct sockaddr_in peer;
    int channel;           /* 0, 1, 2 */
    int include_audio;
    char session_id[24];
    int playing;

    /* Video transport */
    int v_setup;
    int v_tcp;
    int v_interleaved_rtp;
    int v_udp_sock;
    struct sockaddr_in v_udp_addr;
    uint16_t v_seq;
    uint32_t v_ssrc;
    uint32_t v_ts;
    uint64_t v_last_us;
    uint64_t v_next_pace_us;

    /* Audio transport */
    int a_setup;
    int a_tcp;
    int a_interleaved_rtp;
    int a_udp_sock;
    struct sockaddr_in a_udp_addr;
    uint16_t a_seq;
    uint32_t a_ssrc;
    uint32_t a_ts;

    stream_sub_t *v_sub;
    stream_sub_t *a_sub;
} rtsp_client_t;

static int send_all_timeout(int sock, const uint8_t *buf, size_t len, int timeout_ms) {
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

static int send_rtp_packet(rtsp_client_t *c, int is_audio, uint8_t pt, int marker,
                           uint32_t ts, const uint8_t *payload, size_t plen) {
    uint8_t pkt[4 + 12 + RTP_MTU + 8];
    if (plen > RTP_MTU + 4) return -1;

    uint16_t seq = is_audio ? c->a_seq++ : c->v_seq++;
    uint32_t ssrc = is_audio ? c->a_ssrc : c->v_ssrc;

    uint8_t *rtp = pkt + 4;
    rtp[0] = 0x80; /* V=2 */
    rtp[1] = (uint8_t)((marker ? 0x80 : 0x00) | (pt & 0x7F));
    rtp[2] = (uint8_t)(seq >> 8);
    rtp[3] = (uint8_t)(seq & 0xFF);
    rtp[4] = (uint8_t)(ts >> 24);
    rtp[5] = (uint8_t)(ts >> 16);
    rtp[6] = (uint8_t)(ts >> 8);
    rtp[7] = (uint8_t)(ts & 0xFF);
    rtp[8] = (uint8_t)(ssrc >> 24);
    rtp[9] = (uint8_t)(ssrc >> 16);
    rtp[10] = (uint8_t)(ssrc >> 8);
    rtp[11] = (uint8_t)(ssrc & 0xFF);
    memcpy(rtp + 12, payload, plen);

    size_t rtp_len = 12 + plen;
    int use_tcp = is_audio ? c->a_tcp : c->v_tcp;
    if (use_tcp) {
        pkt[0] = '$';
        pkt[1] = (uint8_t)(is_audio ? c->a_interleaved_rtp : c->v_interleaved_rtp);
        pkt[2] = (uint8_t)(rtp_len >> 8);
        pkt[3] = (uint8_t)(rtp_len & 0xFF);
        return send_all_timeout(c->sock, pkt, 4 + rtp_len, 2500);
    } else {
        int usock = is_audio ? c->a_udp_sock : c->v_udp_sock;
        struct sockaddr_in *dst = is_audio ? &c->a_udp_addr : &c->v_udp_addr;
        if (usock < 0) return 0;
        ssize_t n = sendto(usock, rtp, rtp_len, MSG_NOSIGNAL, (struct sockaddr *)dst, sizeof(*dst));
        return (n >= 0) ? 0 : -1;
    }
}

/* RFC 6184: Send one H.264 NAL unit (without Annex-B start code) */
static int send_h264_nal(rtsp_client_t *c, const uint8_t *nal, size_t nlen, uint32_t ts, int is_last_nal) {
    if (nlen == 0) return 0;
    uint8_t ntype = nal[0] & 0x1F;
    /* Skip AUD (9) and SEI (6) inside RTP stream — decoders don't need them and SPS/PPS+IDR is cleaner */
    if (ntype == 9 || ntype == 6) return 0;

    if (nlen <= RTP_MTU) {
        int marker = is_last_nal && (ntype == 1 || ntype == 5);
        return send_rtp_packet(c, 0, 96, marker, ts, nal, nlen);
    }

    /* FU-A fragmentation */
    uint8_t fu_ind = (uint8_t)((nal[0] & 0xE0) | 28);
    uint8_t nal_type = nal[0] & 0x1F;
    const uint8_t *p = nal + 1;
    size_t rem = nlen - 1;
    int first = 1;
    uint8_t frag[RTP_MTU + 2];

    while (rem > 0) {
        size_t chunk = (rem > (RTP_MTU - 2)) ? (RTP_MTU - 2) : rem;
        int last = (chunk == rem);
        frag[0] = fu_ind;
        frag[1] = (uint8_t)((first ? 0x80 : 0x00) | (last ? 0x40 : 0x00) | nal_type);
        memcpy(frag + 2, p, chunk);
        int marker = (last && is_last_nal && (nal_type == 1 || nal_type == 5)) ? 1 : 0;
        if (send_rtp_packet(c, 0, 96, marker, ts, frag, chunk + 2) != 0) {
            return -1;
        }
        p += chunk;
        rem -= chunk;
        first = 0;
    }
    return 0;
}

static size_t rtsp_find_next_sc(const uint8_t *d, size_t start, size_t len) {
    size_t j = start;
    while (j + 3 <= len) {
        const uint8_t *z = (const uint8_t *)memchr(d + j, 0, len - j - 2);
        if (!z) return len;
        size_t p = (size_t)(z - d);
        if (d[p + 1] == 0) {
            if (d[p + 2] == 1) return p;
            if (p + 3 < len && d[p + 2] == 0 && d[p + 3] == 1) return p;
        }
        j = p + 1;
    }
    return len;
}

static int send_h264_access_unit(rtsp_client_t *c, const frame_pkt_t *pkt) {
    /* Smooth 90kHz RTP timestamp progression from real inter-frame monotonic delta */
    if (c->v_last_us == 0) {
        c->v_ts = (uint32_t)((pkt->mono_us * 9ULL) / 100ULL);
        c->v_next_pace_us = monotonic_us();
    } else {
        uint64_t delta_us = (pkt->mono_us > c->v_last_us) ? (pkt->mono_us - c->v_last_us) : 50000ULL;
        if (delta_us < 25000ULL) delta_us = 25000ULL;
        if (delta_us > 200000ULL) delta_us = 50000ULL;
        c->v_ts += (uint32_t)((delta_us * 9ULL) / 100ULL);
    }
    c->v_last_us = pkt->mono_us;

    /* Split Annex-B buffer into individual NALs using fast memchr skipping */
    const uint8_t *d = pkt->data;
    size_t len = pkt->len;
    size_t nals_start[16], nals_len[16];
    int ncount = 0;

    size_t i = 0;
    while (i + 3 < len && ncount < 16) {
        size_t sc = 0;
        if (i + 4 <= len && d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 0 && d[i + 3] == 1) sc = 4;
        else if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) sc = 3;
        if (sc) {
            size_t start = i + sc;
            size_t end = rtsp_find_next_sc(d, start, len);
            if (end > start) {
                nals_start[ncount] = start;
                nals_len[ncount] = end - start;
                ncount++;
            }
            i = end;
        } else {
            i = rtsp_find_next_sc(d, i + 1, len);
        }
    }

    /* Find last VCL NAL index */
    int last_vcl = -1;
    for (int k = 0; k < ncount; k++) {
        uint8_t nt = d[nals_start[k]] & 0x1F;
        if (nt == 1 || nt == 5) last_vcl = k;
    }

    for (int k = 0; k < ncount; k++) {
        if (send_h264_nal(c, d + nals_start[k], nals_len[k], c->v_ts, k == last_vcl) != 0) {
            return -1;
        }
    }
    return 0;
}

static int parse_header_val(const char *req, const char *name, char *out, size_t cap) {
    size_t nlen = strlen(name);
    const char *p = req;
    while (*p) {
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

static int check_rtsp_auth(const char *req) {
    char user[64], pass[64];
    pthread_mutex_lock(&g_cfg_lock);
    snprintf(user, sizeof(user), "%s", g_cfg.rtsp_user);
    snprintf(pass, sizeof(pass), "%s", g_cfg.rtsp_pass);
    pthread_mutex_unlock(&g_cfg_lock);
    if (!user[0]) return 1; /* auth disabled */

    char auth_hdr[256];
    if (!parse_header_val(req, "Authorization", auth_hdr, sizeof(auth_hdr))) return 0;
    if (strncasecmp(auth_hdr, "Basic ", 6) != 0) return 0;

    char raw[140], expected[256];
    snprintf(raw, sizeof(raw), "%s:%s", user, pass);
    base64_encode((const uint8_t *)raw, strlen(raw), expected, sizeof(expected));
    return strcmp(auth_hdr + 6, expected) == 0;
}

static void parse_channel_from_url(const char *url, int *ch_out, int *audio_out) {
    int ch = 0;
    int audio = 1;
    if (strstr(url, "/cam1") || strstr(url, "/lens2") || strstr(url, "/ch1")) ch = 1;
    else if (strstr(url, "/cam2") || strstr(url, "/lens3") || strstr(url, "/ch2")) ch = 2;
    else ch = 0;
    if (strstr(url, "video_only") || strstr(url, "_video") || strstr(url, "noaudio")) audio = 0;
    *ch_out = ch;
    *audio_out = audio;
}

static int handle_rtsp_request(rtsp_client_t *c, const char *req) {
    char method[32] = {0}, url[256] = {0}, cseq[32] = "1";
    if (sscanf(req, "%31s %255s", method, url) != 2) return -1;
    parse_header_val(req, "CSeq", cseq, sizeof(cseq));

    char resp[2048];

    if (strcmp(method, "OPTIONS") == 0) {
        int n = snprintf(resp, sizeof(resp),
            "RTSP/1.0 200 OK\r\n"
            "CSeq: %s\r\n"
            "Public: OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, GET_PARAMETER, TEARDOWN\r\n"
            "\r\n", cseq);
        return send_all_timeout(c->sock, (uint8_t *)resp, (size_t)n, 2000);
    }

    if (!check_rtsp_auth(req)) {
        int n = snprintf(resp, sizeof(resp),
            "RTSP/1.0 401 Unauthorized\r\n"
            "CSeq: %s\r\n"
            "WWW-Authenticate: Basic realm=\"IPC365-CFW\"\r\n"
            "\r\n", cseq);
        return send_all_timeout(c->sock, (uint8_t *)resp, (size_t)n, 2000);
    }

    if (strcmp(method, "DESCRIBE") == 0) {
        parse_channel_from_url(url, &c->channel, &c->include_audio);

        char sps_b64[700] = {0}, pps_b64[700] = {0}, prof[16] = "4D002A";
        int has_sp = 0;
        for (int tries = 0; tries < 20 && g_running; tries++) {
            if (channel_get_sps_pps_b64(c->channel, sps_b64, sizeof(sps_b64),
                                        pps_b64, sizeof(pps_b64), prof, sizeof(prof))) {
                has_sp = 1;
                break;
            }
            usleep(100000);
        }

        char sdp[1400];
        int slen = 0;
        slen += snprintf(sdp + slen, sizeof(sdp) - (size_t)slen,
            "v=0\r\n"
            "o=- %u 1 IN IP4 0.0.0.0\r\n"
            "s=IPC365-CFW cam%d\r\n"
            "t=0 0\r\n"
            "a=control:*\r\n"
            "m=video 0 RTP/AVP 96\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=rtpmap:96 H264/90000\r\n",
            c->v_ssrc, c->channel);

        if (has_sp) {
            slen += snprintf(sdp + slen, sizeof(sdp) - (size_t)slen,
                "a=fmtp:96 packetization-mode=1;profile-level-id=%s;sprop-parameter-sets=%s,%s\r\n",
                prof, sps_b64, pps_b64);
        } else {
            slen += snprintf(sdp + slen, sizeof(sdp) - (size_t)slen,
                "a=fmtp:96 packetization-mode=1\r\n");
        }
        slen += snprintf(sdp + slen, sizeof(sdp) - (size_t)slen, "a=control:trackID=0\r\n");

        if (c->include_audio) {
            slen += snprintf(sdp + slen, sizeof(sdp) - (size_t)slen,
                "m=audio 0 RTP/AVP 8\r\n"
                "c=IN IP4 0.0.0.0\r\n"
                "a=rtpmap:8 PCMA/8000\r\n"
                "a=control:trackID=1\r\n");
        }

        int n = snprintf(resp, sizeof(resp),
            "RTSP/1.0 200 OK\r\n"
            "CSeq: %s\r\n"
            "Content-Base: %s/\r\n"
            "Content-Type: application/sdp\r\n"
            "Content-Length: %d\r\n"
            "\r\n%s", cseq, url, slen, sdp);
        return send_all_timeout(c->sock, (uint8_t *)resp, (size_t)n, 2000);
    }

    if (strcmp(method, "SETUP") == 0) {
        char transport[256] = {0};
        parse_header_val(req, "Transport", transport, sizeof(transport));
        int is_audio = (strstr(url, "trackID=1") != NULL);
        int is_tcp = (strstr(transport, "TCP") != NULL || strstr(transport, "interleaved") != NULL);

        char t_resp[256];
        if (is_tcp) {
            int ch0 = is_audio ? 2 : 0, ch1 = is_audio ? 3 : 1;
            const char *iv = strstr(transport, "interleaved=");
            if (iv) {
                int a = 0, b = 1;
                if (sscanf(iv + 12, "%d-%d", &a, &b) == 2) {
                    ch0 = a;
                    ch1 = b;
                }
            }
            if (is_audio) {
                c->a_setup = 1;
                c->a_tcp = 1;
                c->a_interleaved_rtp = ch0;
            } else {
                c->v_setup = 1;
                c->v_tcp = 1;
                c->v_interleaved_rtp = ch0;
            }
            snprintf(t_resp, sizeof(t_resp), "RTP/AVP/TCP;unicast;interleaved=%d-%d", ch0, ch1);
        } else {
            int cport0 = 50000, cport1 = 50001;
            const char *cp = strstr(transport, "client_port=");
            if (cp) {
                int a = 0, b = 0;
                if (sscanf(cp + 12, "%d-%d", &a, &b) >= 1 && a > 0) {
                    cport0 = a;
                    cport1 = b > 0 ? b : a + 1;
                }
            }
            int usock = socket(AF_INET, SOCK_DGRAM, 0);
            struct sockaddr_in dst = c->peer;
            dst.sin_port = htons((uint16_t)cport0);
            int sport = 54000 + (c->channel * 10) + (is_audio ? 2 : 0);
            if (is_audio) {
                if (c->a_udp_sock >= 0) close(c->a_udp_sock);
                c->a_udp_sock = usock;
                c->a_udp_addr = dst;
                c->a_setup = 1;
                c->a_tcp = 0;
            } else {
                if (c->v_udp_sock >= 0) close(c->v_udp_sock);
                c->v_udp_sock = usock;
                c->v_udp_addr = dst;
                c->v_setup = 1;
                c->v_tcp = 0;
            }
            snprintf(t_resp, sizeof(t_resp),
                     "RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d",
                     cport0, cport1, sport, sport + 1);
        }

        int n = snprintf(resp, sizeof(resp),
            "RTSP/1.0 200 OK\r\n"
            "CSeq: %s\r\n"
            "Session: %s;timeout=60\r\n"
            "Transport: %s\r\n"
            "\r\n", cseq, c->session_id, t_resp);
        return send_all_timeout(c->sock, (uint8_t *)resp, (size_t)n, 2000);
    }

    if (strcmp(method, "PLAY") == 0) {
        if (c->v_setup && !c->v_sub) c->v_sub = stream_subscribe(c->channel);
        if (c->a_setup && !c->a_sub) c->a_sub = stream_subscribe(CH_AUDIO);
        c->playing = 1;
        c->v_last_us = 0;

        int n = snprintf(resp, sizeof(resp),
            "RTSP/1.0 200 OK\r\n"
            "CSeq: %s\r\n"
            "Session: %s\r\n"
            "Range: npt=0.000-\r\n"
            "\r\n", cseq, c->session_id);
        cfw_log("[RTSP] PLAY cam%d -> %s (%s%s)", c->channel, inet_ntoa(c->peer.sin_addr),
                c->v_tcp ? "TCP" : "UDP", c->a_setup ? "+audio" : "");
        return send_all_timeout(c->sock, (uint8_t *)resp, (size_t)n, 2000);
    }

    if (strcmp(method, "PAUSE") == 0) {
        c->playing = 0;
        int n = snprintf(resp, sizeof(resp),
            "RTSP/1.0 200 OK\r\nCSeq: %s\r\nSession: %s\r\n\r\n", cseq, c->session_id);
        return send_all_timeout(c->sock, (uint8_t *)resp, (size_t)n, 2000);
    }

    if (strcmp(method, "GET_PARAMETER") == 0) {
        int n = snprintf(resp, sizeof(resp),
            "RTSP/1.0 200 OK\r\nCSeq: %s\r\nSession: %s\r\n\r\n", cseq, c->session_id);
        return send_all_timeout(c->sock, (uint8_t *)resp, (size_t)n, 2000);
    }

    if (strcmp(method, "TEARDOWN") == 0) {
        c->playing = 0;
        int n = snprintf(resp, sizeof(resp),
            "RTSP/1.0 200 OK\r\nCSeq: %s\r\nSession: %s\r\n\r\n", cseq, c->session_id);
        send_all_timeout(c->sock, (uint8_t *)resp, (size_t)n, 1000);
        return -2; /* clean close */
    }

    int n = snprintf(resp, sizeof(resp),
        "RTSP/1.0 501 Not Implemented\r\nCSeq: %s\r\n\r\n", cseq);
    return send_all_timeout(c->sock, (uint8_t *)resp, (size_t)n, 1000);
}

/* Process any pending incoming RTSP requests or interleaved RTCP frames */
static int drain_rtsp_input(rtsp_client_t *c, char *rbuf, size_t *rlen, size_t rcap) {
    struct pollfd pfd = { .fd = c->sock, .events = POLLIN };
    int pr = poll(&pfd, 1, c->playing ? 5 : 200);
    if (pr < 0) return (errno == EINTR) ? 0 : -1;
    if (pr == 0) return 0;

    ssize_t n = recv(c->sock, rbuf + *rlen, rcap - 1 - *rlen, 0);
    if (n <= 0) return -1;
    *rlen += (size_t)n;
    rbuf[*rlen] = '\0';

    while (*rlen > 0) {
        /* Skip interleaved RTCP binary frames ('$' + ch + 2-byte len + payload) */
        if ((uint8_t)rbuf[0] == '$') {
            if (*rlen < 4) break;
            size_t flen = 4 + (((size_t)(uint8_t)rbuf[2] << 8) | (uint8_t)rbuf[3]);
            if (*rlen < flen) break;
            memmove(rbuf, rbuf + flen, *rlen - flen);
            *rlen -= flen;
            rbuf[*rlen] = '\0';
            continue;
        }
        char *end = strstr(rbuf, "\r\n\r\n");
        if (!end) break;
        size_t req_len = (size_t)(end - rbuf) + 4;
        char saved = rbuf[req_len];
        rbuf[req_len] = '\0';
        int rc = handle_rtsp_request(c, rbuf);
        rbuf[req_len] = saved;
        memmove(rbuf, rbuf + req_len, *rlen - req_len);
        *rlen -= req_len;
        rbuf[*rlen] = '\0';
        if (rc != 0) return -1;
    }
    if (*rlen >= rcap - 2) *rlen = 0;
    return 0;
}

static void *rtsp_client_thread(void *arg) {
    rtsp_client_t *c = (rtsp_client_t *)arg;
    int one = 1;
    setsockopt(c->sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(c->sock, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));

    char rbuf[4096];
    size_t rlen = 0;

    while (g_running) {
        if (drain_rtsp_input(c, rbuf, &rlen, sizeof(rbuf)) != 0) break;

        if (!c->playing) continue;

        /* Pop & send video frame with smooth burst pacing */
        if (c->v_sub) {
            uint64_t now = monotonic_us();
            int qcnt = c->v_sub->count;
            if (qcnt <= 8 && c->v_next_pace_us > now) {
                uint64_t wait_us = c->v_next_pace_us - now;
                if (wait_us > 80000ULL) wait_us = 80000ULL;
                usleep((useconds_t)wait_us);
            }
            frame_pkt_t pkt;
            if (stream_sub_pop(c->v_sub, &pkt, 30) == 1) {
                int rc = send_h264_access_unit(c, &pkt);
                free(pkt.data);
                if (rc != 0) break;
                double fps = 12.5;
                channel_get_stats(c->channel, &fps, NULL, NULL, NULL, NULL);
                if (fps < 8.0 || fps > 25.0) fps = 12.5;
                /* Pace slightly faster than nominal fps when queue has frames so latency stays low */
                uint64_t pace_us = (uint64_t)(850000.0 / fps);
                if (c->v_sub->count > 6) pace_us /= 2;
                c->v_next_pace_us = monotonic_us() + pace_us;
            }
        }

        /* Pop & send all queued audio frames (non-blocking) */
        if (c->a_sub) {
            for (int k = 0; k < 4; k++) {
                frame_pkt_t apkt;
                if (stream_sub_pop(c->a_sub, &apkt, 0) != 1) break;
                int rc = 0;
                if (apkt.len <= RTP_MTU) {
                    rc = send_rtp_packet(c, 1, 8, 0, c->a_ts, apkt.data, apkt.len);
                    c->a_ts += (uint32_t)apkt.len;
                }
                free(apkt.data);
                if (rc != 0) goto done;
            }
        }
    }

done:
    cfw_log("[RTSP] Client closed cam%d (%s)", c->channel, inet_ntoa(c->peer.sin_addr));
    if (c->v_sub) stream_unsubscribe(c->v_sub);
    if (c->a_sub) stream_unsubscribe(c->a_sub);
    if (c->v_udp_sock >= 0) close(c->v_udp_sock);
    if (c->a_udp_sock >= 0) close(c->a_udp_sock);
    close(c->sock);
    free(c);
    return NULL;
}

static int g_rtsp_port = 554;
static pthread_t g_rtsp_thread;

static void *rtsp_accept_thread(void *arg) {
    (void)arg;
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        cfw_log("[RTSP] socket failed errno=%d", errno);
        return NULL;
    }
    fcntl(srv, F_SETFD, FD_CLOEXEC);
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)g_rtsp_port);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        cfw_log("[RTSP] bind :%d failed errno=%d", g_rtsp_port, errno);
        close(srv);
        return NULL;
    }
    if (listen(srv, 8) < 0) {
        cfw_log("[RTSP] listen failed errno=%d", errno);
        close(srv);
        return NULL;
    }
    cfw_log("[RTSP] Listening on rtsp://0.0.0.0:%d/cam0 (cam1, cam2)", g_rtsp_port);

    uint32_t sid_counter = 100001;
    while (g_running) {
        struct pollfd pfd = { .fd = srv, .events = POLLIN };
        int pr = poll(&pfd, 1, 500);
        if (pr <= 0) continue;

        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int cs = accept(srv, (struct sockaddr *)&peer, &plen);
        if (cs < 0) continue;

        rtsp_client_t *c = (rtsp_client_t *)calloc(1, sizeof(rtsp_client_t));
        if (!c) {
            close(cs);
            continue;
        }
        c->sock = cs;
        c->peer = peer;
        c->include_audio = 1;
        c->v_udp_sock = -1;
        c->a_udp_sock = -1;
        c->v_ssrc = 0x36500000U + sid_counter;
        c->a_ssrc = 0x365A0000U + sid_counter;
        snprintf(c->session_id, sizeof(c->session_id), "IPC%08u", sid_counter++);

        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attr, 192 * 1024);
        pthread_t th;
        if (pthread_create(&th, &attr, rtsp_client_thread, c) != 0) {
            close(cs);
            free(c);
        }
        pthread_attr_destroy(&attr);
    }

    close(srv);
    return NULL;
}

int rtsp_server_start(int port) {
    g_rtsp_port = (port > 0 && port <= 65535) ? port : 554;
    return pthread_create(&g_rtsp_thread, NULL, rtsp_accept_thread, NULL);
}
