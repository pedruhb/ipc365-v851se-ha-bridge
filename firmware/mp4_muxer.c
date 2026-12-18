#include "ipc365_common.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * mp4_muxer.c — Zero-transcode Fragmented MP4 (fMP4 / ISO-BMFF) muxer in pure C.
 *
 * Enables native HTML5 <video> playback directly over plain HTTP (no HTTPS/WebCodecs needed!)
 * on Chrome, Edge, Firefox, Safari, Android, and iOS for:
 *   1. Recorded .264 files on the SD card (/api/play?path=...&ch=0&pos=0) + Download as .mp4!
 *   2. Live 3-lens preview (/stream/cam0.mp4, /stream/cam1.mp4, /stream/cam2.mp4)!
 */

#define MP4_TIMESCALE 90000U
#define MAX_FRAG_SAMPLES 48
#define MAX_FRAG_MDAT (512 * 1024)

static inline void w_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFF);
}

static inline void w_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xFF);
}

static inline void w_be64(uint8_t *p, uint64_t v) {
    w_be32(p, (uint32_t)(v >> 32));
    w_be32(p + 4, (uint32_t)(v & 0xFFFFFFFFU));
}

static inline uint32_t r_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int mp4_send_all(int sock, const uint8_t *buf, size_t len, int timeout_ms) {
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

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
} bbuf_t;

static void bb_init(bbuf_t *b, uint8_t *mem, size_t cap) {
    b->buf = mem;
    b->len = 0;
    b->cap = cap;
}

static void bb_put(bbuf_t *b, const void *d, size_t n) {
    if (b->len + n > b->cap) return;
    memcpy(b->buf + b->len, d, n);
    b->len += n;
}

static void bb_u8(bbuf_t *b, uint8_t v) { bb_put(b, &v, 1); }
static void bb_u16(bbuf_t *b, uint16_t v) { uint8_t t[2]; w_be16(t, v); bb_put(b, t, 2); }
static void bb_u32(bbuf_t *b, uint32_t v) { uint8_t t[4]; w_be32(t, v); bb_put(b, t, 4); }
static void bb_u64(bbuf_t *b, uint64_t v) { uint8_t t[8]; w_be64(t, v); bb_put(b, t, 8); }
static void bb_zeros(bbuf_t *b, size_t n) {
    if (b->len + n > b->cap) return;
    memset(b->buf + b->len, 0, n);
    b->len += n;
}

static size_t bb_box_begin(bbuf_t *b, const char type[4]) {
    size_t off = b->len;
    bb_u32(b, 0);
    bb_put(b, type, 4);
    return off;
}

static void bb_box_end(bbuf_t *b, size_t off) {
    w_be32(b->buf + off, (uint32_t)(b->len - off));
}

/* Fast memchr-accelerated Annex-B start code search */
static size_t find_next_startcode(const uint8_t *in, size_t start, size_t len) {
    size_t j = start;
    while (j + 3 <= len) {
        const uint8_t *z = (const uint8_t *)memchr(in + j, 0, len - j - 2);
        if (!z) return len;
        size_t p = (size_t)(z - in);
        if (in[p + 1] == 0) {
            if (in[p + 2] == 1) return p;
            if (p + 3 < len && in[p + 2] == 0 && in[p + 3] == 1) return p;
        }
        j = p + 1;
    }
    return len;
}

/* Convert Annex-B H.264 access unit to AVCC (4-byte BE length prefixed NALs),
 * skipping SEI(6)/AUD(9). Also extracts SPS(7) and PPS(8) if requested. */
static size_t annexb_to_avcc(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap,
                             uint8_t *sps_out, size_t *sps_len,
                             uint8_t *pps_out, size_t *pps_len) {
    size_t i = 0, o = 0;
    while (i + 3 < in_len) {
        size_t sc = 0;
        if (i + 4 <= in_len && in[i] == 0 && in[i+1] == 0 && in[i+2] == 0 && in[i+3] == 1) sc = 4;
        else if (in[i] == 0 && in[i+1] == 0 && in[i+2] == 1) sc = 3;
        if (!sc) {
            i = find_next_startcode(in, i + 1, in_len);
            continue;
        }

        size_t ns = i + sc;
        size_t ne = find_next_startcode(in, ns, in_len);
        size_t nl = ne - ns;
        if (nl > 0) {
            uint8_t nt = in[ns] & 0x1F;
            if (nt == 7 && sps_out && sps_len && nl <= MAX_PARAM_SIZE) {
                memcpy(sps_out, in + ns, nl);
                *sps_len = nl;
            } else if (nt == 8 && pps_out && pps_len && nl <= MAX_PARAM_SIZE) {
                memcpy(pps_out, in + ns, nl);
                *pps_len = nl;
            }
            /* For avc1, SPS(7) and PPS(8) live in avcC; keep only VCL slices (IDR=5, non-IDR=1) in mdat */
            if ((nt == 1 || nt == 5) && o + 4 + nl <= out_cap) {
                w_be32(out + o, (uint32_t)nl);
                memcpy(out + o + 4, in + ns, nl);
                o += 4 + nl;
            }
        }
        i = ne;
    }
    return o;
}

/* Build ftyp + moov init segment */
static size_t build_init_segment(uint8_t *out, size_t cap,
                                 const uint8_t *sps, size_t sps_len,
                                 const uint8_t *pps, size_t pps_len,
                                 uint16_t width, uint16_t height) {
    bbuf_t b;
    bb_init(&b, out, cap);

    /* ftyp */
    size_t ftyp = bb_box_begin(&b, "ftyp");
    bb_put(&b, "isom", 4);
    bb_u32(&b, 0x00000200);
    bb_put(&b, "isomiso6avc1mp41", 16);
    bb_box_end(&b, ftyp);

    /* moov */
    size_t moov = bb_box_begin(&b, "moov");

    /* mvhd (version 0) */
    size_t mvhd = bb_box_begin(&b, "mvhd");
    bb_u32(&b, 0); /* ver/flags */
    bb_u32(&b, 0); bb_u32(&b, 0); /* create/mod */
    bb_u32(&b, MP4_TIMESCALE);
    bb_u32(&b, 0); /* duration 0 for fragmented */
    bb_u32(&b, 0x00010000); /* rate 1.0 */
    bb_u16(&b, 0x0100);     /* volume 1.0 */
    bb_zeros(&b, 10);
    static const uint8_t matrix[36] = {
        0,1,0,0, 0,0,0,0, 0,0,0,0,
        0,0,0,0, 0,1,0,0, 0,0,0,0,
        0,0,0,0, 0,0,0,0, 0x40,0,0,0
    };
    bb_put(&b, matrix, 36);
    bb_zeros(&b, 24);
    bb_u32(&b, 2); /* next_track_ID */
    bb_box_end(&b, mvhd);

    /* trak */
    size_t trak = bb_box_begin(&b, "trak");

    /* tkhd */
    size_t tkhd = bb_box_begin(&b, "tkhd");
    bb_u32(&b, 0x00000003); /* enabled | in_movie */
    bb_u32(&b, 0); bb_u32(&b, 0);
    bb_u32(&b, 1); /* track_ID */
    bb_u32(&b, 0);
    bb_u32(&b, 0); /* duration */
    bb_zeros(&b, 8);
    bb_u16(&b, 0); bb_u16(&b, 0); bb_u16(&b, 0); bb_u16(&b, 0);
    bb_put(&b, matrix, 36);
    bb_u32(&b, (uint32_t)width << 16);
    bb_u32(&b, (uint32_t)height << 16);
    bb_box_end(&b, tkhd);

    /* mdia */
    size_t mdia = bb_box_begin(&b, "mdia");
    size_t mdhd = bb_box_begin(&b, "mdhd");
    bb_u32(&b, 0);
    bb_u32(&b, 0); bb_u32(&b, 0);
    bb_u32(&b, MP4_TIMESCALE);
    bb_u32(&b, 0);
    bb_u16(&b, 0x55C4); /* und */
    bb_u16(&b, 0);
    bb_box_end(&b, mdhd);

    size_t hdlr = bb_box_begin(&b, "hdlr");
    bb_u32(&b, 0);
    bb_u32(&b, 0);
    bb_put(&b, "vide", 4);
    bb_zeros(&b, 12);
    bb_put(&b, "VideoHandler", 13);
    bb_box_end(&b, hdlr);

    size_t minf = bb_box_begin(&b, "minf");
    size_t vmhd = bb_box_begin(&b, "vmhd");
    bb_u32(&b, 0x00000001);
    bb_zeros(&b, 8);
    bb_box_end(&b, vmhd);

    size_t dinf = bb_box_begin(&b, "dinf");
    size_t dref = bb_box_begin(&b, "dref");
    bb_u32(&b, 0);
    bb_u32(&b, 1);
    size_t urlb = bb_box_begin(&b, "url ");
    bb_u32(&b, 0x00000001); /* self-contained */
    bb_box_end(&b, urlb);
    bb_box_end(&b, dref);
    bb_box_end(&b, dinf);

    size_t stbl = bb_box_begin(&b, "stbl");
    size_t stsd = bb_box_begin(&b, "stsd");
    bb_u32(&b, 0);
    bb_u32(&b, 1);

    size_t avc1 = bb_box_begin(&b, "avc1");
    bb_zeros(&b, 6);
    bb_u16(&b, 1); /* data_ref_idx */
    bb_zeros(&b, 16);
    bb_u16(&b, width);
    bb_u16(&b, height);
    bb_u32(&b, 0x00480000);
    bb_u32(&b, 0x00480000);
    bb_u32(&b, 0);
    bb_u16(&b, 1);
    bb_zeros(&b, 32);
    bb_u16(&b, 0x0018);
    bb_u16(&b, 0xFFFF);

    size_t avcc = bb_box_begin(&b, "avcC");
    uint8_t prof = sps_len >= 4 ? sps[1] : 0x4D;
    bb_u8(&b, 1);
    bb_u8(&b, prof);
    bb_u8(&b, sps_len >= 4 ? sps[2] : 0x00);
    bb_u8(&b, sps_len >= 4 ? sps[3] : 0x2A);
    bb_u8(&b, 0xFF); /* 4-byte NAL lengths */
    bb_u8(&b, 0xE1); /* 1 SPS */
    bb_u16(&b, (uint16_t)sps_len);
    bb_put(&b, sps, sps_len);
    bb_u8(&b, 1);    /* 1 PPS */
    bb_u16(&b, (uint16_t)pps_len);
    bb_put(&b, pps, pps_len);
    /* ISO/IEC 14496-15 mandatory extension bytes for High/High10/High422/High444 profiles */
    if (prof == 100 || prof == 110 || prof == 122 || prof == 144) {
        bb_u8(&b, 0xFD); /* chroma_format = 1 (4:2:0) */
        bb_u8(&b, 0xF8); /* bit_depth_luma_minus8 = 0 */
        bb_u8(&b, 0xF8); /* bit_depth_chroma_minus8 = 0 */
        bb_u8(&b, 0x00); /* numOfSequenceParameterSetExt = 0 */
    }
    bb_box_end(&b, avcc);
    bb_box_end(&b, avc1);
    bb_box_end(&b, stsd);

    /* Empty required sample tables */
    const char *empties[4] = { "stts", "stsc", "stsz", "stco" };
    for (int i = 0; i < 4; i++) {
        size_t eb = bb_box_begin(&b, empties[i]);
        bb_u32(&b, 0);
        if (i == 2) bb_u32(&b, 0); /* stsz sample_size */
        bb_u32(&b, 0); /* entry_count */
        bb_box_end(&b, eb);
    }

    bb_box_end(&b, stbl);
    bb_box_end(&b, minf);
    bb_box_end(&b, mdia);
    bb_box_end(&b, trak);

    /* mvex + trex */
    size_t mvex = bb_box_begin(&b, "mvex");
    size_t trex = bb_box_begin(&b, "trex");
    bb_u32(&b, 0);
    bb_u32(&b, 1);    /* track_ID */
    bb_u32(&b, 1);    /* default_sample_description_index */
    bb_u32(&b, 7200); /* default_sample_duration (~12.5fps) */
    bb_u32(&b, 0);
    bb_u32(&b, 0);
    bb_box_end(&b, trex);
    bb_box_end(&b, mvex);

    bb_box_end(&b, moov);
    return b.len;
}

typedef struct {
    uint32_t duration;
    uint32_t size;
    uint32_t flags;
} mp4_sample_t;

/* Send one moof + mdat fragment */
static int send_moof_mdat(int sock, uint32_t seq, uint64_t base_dts,
                          const mp4_sample_t *samples, int scount,
                          const uint8_t *mdat, size_t mdat_len) {
    if (scount <= 0 || mdat_len == 0) return 0;
    uint8_t hdr_mem[2048];
    bbuf_t b;
    bb_init(&b, hdr_mem, sizeof(hdr_mem));

    size_t moof = bb_box_begin(&b, "moof");

    size_t mfhd = bb_box_begin(&b, "mfhd");
    bb_u32(&b, 0);
    bb_u32(&b, seq);
    bb_box_end(&b, mfhd);

    size_t traf = bb_box_begin(&b, "traf");

    size_t tfhd = bb_box_begin(&b, "tfhd");
    bb_u32(&b, 0x00020000); /* default-base-is-moof */
    bb_u32(&b, 1);          /* track_ID */
    bb_box_end(&b, tfhd);

    size_t tfdt = bb_box_begin(&b, "tfdt");
    bb_u32(&b, 0x01000000); /* version 1 (64-bit) */
    bb_u64(&b, base_dts);
    bb_box_end(&b, tfdt);

    size_t trun = bb_box_begin(&b, "trun");
    /* flags: 0x000001 data-offset | 0x000100 duration | 0x000200 size | 0x000400 sample-flags */
    bb_u32(&b, 0x00000701);
    bb_u32(&b, (uint32_t)scount);
    size_t data_off_pos = b.len;
    bb_u32(&b, 0); /* patched below */
    for (int i = 0; i < scount; i++) {
        bb_u32(&b, samples[i].duration);
        bb_u32(&b, samples[i].size);
        bb_u32(&b, samples[i].flags);
    }
    bb_box_end(&b, trun);
    bb_box_end(&b, traf);
    bb_box_end(&b, moof);

    /* data_offset = size(moof) + 8 (mdat header) */
    w_be32(b.buf + data_off_pos, (uint32_t)(b.len + 8));

    /* Append 8-byte mdat box header */
    bb_u32(&b, (uint32_t)(8 + mdat_len));
    bb_put(&b, "mdat", 4);

    if (mp4_send_all(sock, b.buf, b.len, 3000) != 0) return -1;
    return mp4_send_all(sock, mdat, mdat_len, 4000);
}

/* ---- 1. Serve LIVE fMP4 stream (/stream/cam0.mp4 .. cam2.mp4) ---- */
void mp4_serve_live(int sock, int ch) {
    const char *hdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: video/mp4\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n";
    if (mp4_send_all(sock, (const uint8_t *)hdr, strlen(hdr), 2000) != 0) return;

    stream_sub_t *sub = stream_subscribe(ch);
    if (!sub) return;

    uint8_t *mdat = (uint8_t *)malloc(MAX_FRAG_MDAT);
    if (!mdat) { stream_unsubscribe(sub); return; }

    uint8_t sps[MAX_PARAM_SIZE], pps[MAX_PARAM_SIZE];
    size_t sps_len = 0, pps_len = 0;
    int sent_init = 0;
    uint32_t seq = 1;
    uint64_t dts = 0;
    uint64_t prev_mono_us = 0;
    uint32_t smooth_dur = 5000; /* ~18fps initial */

    /* Send one moof+mdat per frame; coalesce init + first IDR cleanly */
    while (g_running) {
        frame_pkt_t pkt;
        int rc = stream_sub_pop(sub, &pkt, 1000);
        if (rc != 1) {
            struct pollfd pfd = { .fd = sock, .events = POLLIN };
            if (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLIN))) {
                char tmp[8];
                if (recv(sock, tmp, sizeof(tmp), MSG_DONTWAIT) <= 0) break;
            }
            continue;
        }

        size_t avcc_len = annexb_to_avcc(pkt.data, pkt.len, mdat, MAX_FRAG_MDAT,
                                         sps, &sps_len, pps, &pps_len);
        int is_kf = pkt.is_keyframe;
        uint64_t f_us = pkt.mono_us;
        free(pkt.data);

        if (avcc_len == 0) continue;

        if (!sent_init) {
            if (!is_kf || sps_len < 4 || pps_len < 2) continue;
            uint8_t init_buf[1536];
            size_t ilen = build_init_segment(init_buf, sizeof(init_buf),
                                             sps, sps_len, pps, pps_len, 1920, 1080);
            if (mp4_send_all(sock, init_buf, ilen, 3000) != 0) break;
            sent_init = 1;
        }

        if (prev_mono_us > 0 && f_us > prev_mono_us) {
            uint64_t delta_us = f_us - prev_mono_us;
            if (delta_us >= 25000ULL && delta_us <= 200000ULL) {
                uint32_t meas = (uint32_t)((delta_us * 9ULL) / 100ULL);
                smooth_dur = (smooth_dur * 3U + meas) / 4U;
            }
        }
        prev_mono_us = f_us;
        uint32_t dur = smooth_dur;

        mp4_sample_t samp;
        samp.duration = dur;
        samp.size = (uint32_t)avcc_len;
        samp.flags = is_kf ? 0x02000000U : 0x01010000U;
        if (send_moof_mdat(sock, seq++, dts, &samp, 1, mdat, avcc_len) != 0) break;
        dts += dur;
    }

    free(mdat);
    stream_unsubscribe(sub);
}

/* ---- 2. Serve RECORDED .264 file as playable / downloadable fMP4 ---- */
static const uint8_t *find_bytes(const uint8_t *h, size_t hl, const uint8_t *n, size_t nl) {
    if (nl == 0 || hl < nl) return NULL;
    size_t lim = hl - nl;
    for (size_t i = 0; i <= lim; i++) {
        if (h[i] == n[0] && memcmp(h + i, n, nl) == 0) return h + i;
    }
    return NULL;
}

static int valid_rec_hdr(const uint8_t *b, size_t len, size_t pos) {
    if (pos + 18 > len) return 0;
    uint32_t pt = r_le32(b + pos);
    uint32_t pl = r_le32(b + pos + 4);
    uint32_t ts = r_le32(b + pos + 8);
    if (pt != 0 && pt != 1 && pt != 3) return 0;
    if (pl < 16 || pl > MAX_FRAME_SIZE) return 0;
    if (ts < 1500000000U || ts > 2200000000U) return 0;
    if (pt == 0 || pt == 1) {
        static const uint8_t sei[6] = {0,0,0,1,0x06,0xF0};
        if (memcmp(b + pos + 12, sei, 6) != 0) return 0;
    } else if (pl > 4096) return 0;
    return 1;
}

void mp4_serve_recording(int sock, const char *rel_path, int ch, int pos_pct, int as_download) {
    if (ch < 0 || ch > 2) ch = 0;
    if (pos_pct < 0) pos_pct = 0;
    if (pos_pct > 95) pos_pct = 95;

    char full[300];
    snprintf(full, sizeof(full), "/media/%s", rel_path);
    int fd = open(full, O_RDONLY);
    if (fd < 0) {
        const char *e = "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\nConnection: close\r\n\r\nNot Found";
        mp4_send_all(sock, (const uint8_t *)e, strlen(e), 1000);
        return;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 1024) {
        close(fd);
        return;
    }

    off_t start_off = 0;
    if (pos_pct > 0) {
        start_off = (off_t)(((uint64_t)st.st_size * (uint64_t)pos_pct) / 100ULL);
    }
    lseek(fd, start_off, SEEK_SET);

    /* Send HTTP headers (chunked-free streaming fMP4 over Connection: close) */
    char hdr[512];
    int hlen;
    if (as_download) {
        const char *base = strrchr(rel_path, '/');
        base = base ? base + 1 : rel_path;
        hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: video/mp4\r\n"
            "Content-Disposition: attachment; filename=\"cam%d_%s.mp4\"\r\n"
            "Cache-Control: no-store\r\n"
            "Connection: close\r\n\r\n", ch, base);
    } else {
        hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: video/mp4\r\n"
            "Cache-Control: no-store\r\n"
            "Connection: close\r\n\r\n");
    }
    if (mp4_send_all(sock, (uint8_t *)hdr, (size_t)hlen, 2000) != 0) {
        close(fd);
        return;
    }

    const size_t RCAP = 320 * 1024;
    uint8_t *rbuf = (uint8_t *)malloc(RCAP);
    uint8_t *mdat = (uint8_t *)malloc(MAX_FRAG_MDAT);
    if (!rbuf || !mdat) {
        free(rbuf); free(mdat); close(fd);
        return;
    }

    size_t rlen = 0, roff = 0;
    int synced = 0, sent_init = 0, eof = 0;
    uint8_t sps[MAX_PARAM_SIZE], pps[MAX_PARAM_SIZE];
    size_t sps_len = 0, pps_len = 0;

    mp4_sample_t fsamps[MAX_FRAG_SAMPLES];
    int fcnt = 0;
    size_t mdat_used = 0;
    uint32_t seq = 1;
    uint64_t dts = 0;
    uint32_t prev_sec = 0;
    int frames_in_sec = 0;
    uint32_t est_dur = 5000; /* ~18fps default */

    static const uint8_t magic[8] = {0x78,0x56,0x34,0x12,'H','2','6','4'};
    static const uint8_t sei[6]   = {0,0,0,1,0x06,0xF0};
    static const uint8_t sps_sc[5]= {0,0,0,1,0x67};
    static const uint8_t sc4[4]   = {0,0,0,1};

    while (g_running) {
        size_t avail = rlen - roff;
        /* Compact buffer ONLY when unread bytes drop low (eliminates O(N^2) memmove!) */
        if (!eof && avail < 96 * 1024) {
            if (roff > 0) {
                if (avail > 0) memmove(rbuf, rbuf + roff, avail);
                rlen = avail;
                roff = 0;
            }
            if (rlen < RCAP) {
                ssize_t n = read(fd, rbuf + rlen, RCAP - rlen);
                if (n > 0) rlen += (size_t)n;
                else eof = 1;
            }
            avail = rlen - roff;
        }

        const uint8_t *cur = rbuf + roff;

        if (!synced) {
            if (avail >= 16 && memcmp(cur, magic, 8) == 0) {
                roff += 16;
                continue;
            }
            const uint8_t *s = find_bytes(cur + 12, avail > 12 ? avail - 12 : 0, sei, 6);
            if (!s) {
                if (eof) break;
                if (avail > 32) roff = rlen - 32;
                continue;
            }
            size_t cand = (size_t)(s - cur) - 12;
            if (valid_rec_hdr(cur, avail, cand)) {
                roff += cand;
                synced = 1;
            } else {
                roff += (size_t)(s - cur) + 6;
                continue;
            }
            cur = rbuf + roff;
            avail = rlen - roff;
        }

        if (avail >= 16 && memcmp(cur, magic, 8) == 0) {
            roff += 16;
            continue;
        }
        if (avail < 18) { if (eof) break; continue; }
        if (!valid_rec_hdr(cur, avail, 0)) {
            synced = 0;
            roff += 1;
            continue;
        }

        uint32_t pt = r_le32(cur);
        uint32_t pl = r_le32(cur + 4);
        uint32_t pts = r_le32(cur + 8);
        size_t need = 12 + (size_t)pl;
        if (avail < need) {
            if (eof) break;
            /* Need more bytes than current 96KB threshold: compact and top up now */
            if (roff > 0) {
                memmove(rbuf, cur, avail);
                rlen = avail;
                roff = 0;
            }
            if (rlen < RCAP) {
                ssize_t n = read(fd, rbuf + rlen, RCAP - rlen);
                if (n > 0) rlen += (size_t)n;
                else eof = 1;
            }
            continue;
        }

        const uint8_t *pay = cur + 12;
        int match = 0, is_kf = 0;
        const uint8_t *h264 = NULL;
        size_t h264_len = 0;

        if (pt == 0 && pl > 200) {
            int p_ch = (pay[21] >> 6) & 3;
            if (p_ch == ch) {
                const uint8_t *sp = find_bytes(pay, pl < 320 ? pl : 320, sps_sc, 5);
                if (sp) {
                    h264 = sp;
                    h264_len = pl - (size_t)(sp - pay);
                    match = 1;
                    is_kf = 1;
                }
            }
        } else if (pt == 1 && pl > 28 && sent_init) {
            int p_ch = pay[11] & 7;
            if (p_ch == ch) {
                const uint8_t *sl = find_bytes(pay + 16, (pl < 64 ? pl : 64) - 16, sc4, 4);
                if (sl) {
                    h264 = sl;
                    h264_len = pl - (size_t)(sl - pay);
                    match = 1;
                    is_kf = 0;
                }
            }
        }

        if (match && h264 && h264_len > 0) {
            /* Track real frame rate from packet unix_ts so playback is 1:1 real-time */
            if (prev_sec == 0) {
                prev_sec = pts;
                frames_in_sec = 1;
            } else if (pts == prev_sec) {
                frames_in_sec++;
            } else {
                if (frames_in_sec >= 5 && frames_in_sec <= 30) {
                    uint32_t measured = MP4_TIMESCALE / (uint32_t)frames_in_sec;
                    est_dur = (est_dur * 3 + measured) / 4;
                }
                prev_sec = pts;
                frames_in_sec = 1;
            }

            /* Flush current fragment right before a new keyframe or when full */
            if (sent_init && fcnt > 0 && (is_kf || fcnt >= MAX_FRAG_SAMPLES || mdat_used + h264_len + 64 > MAX_FRAG_MDAT)) {
                uint64_t frag_dur = 0;
                for (int k = 0; k < fcnt; k++) frag_dur += fsamps[k].duration;
                if (send_moof_mdat(sock, seq++, dts, fsamps, fcnt, mdat, mdat_used) != 0) goto done;
                dts += frag_dur;
                fcnt = 0;
                mdat_used = 0;
            }

            size_t alen = annexb_to_avcc(h264, h264_len, mdat + mdat_used, MAX_FRAG_MDAT - mdat_used,
                                         sps, &sps_len, pps, &pps_len);
            if (!sent_init) {
                if (is_kf && sps_len >= 4 && pps_len >= 2 && alen > 0) {
                    uint8_t init_buf[1536];
                    size_t ilen = build_init_segment(init_buf, sizeof(init_buf),
                                                     sps, sps_len, pps, pps_len, 1920, 1080);
                    if (mp4_send_all(sock, init_buf, ilen, 3000) != 0) goto done;
                    sent_init = 1;
                } else {
                    alen = 0;
                }
            }
            if (sent_init && alen > 0 && fcnt < MAX_FRAG_SAMPLES) {
                fsamps[fcnt].duration = est_dur;
                fsamps[fcnt].size = (uint32_t)alen;
                fsamps[fcnt].flags = is_kf ? 0x02000000U : 0x01010000U;
                fcnt++;
                mdat_used += alen;
            }
        }

        roff += need;
    }

    if (sent_init && fcnt > 0 && mdat_used > 0) {
        send_moof_mdat(sock, seq++, dts, fsamps, fcnt, mdat, mdat_used);
    }

done:
    free(rbuf);
    free(mdat);
    close(fd);
}
