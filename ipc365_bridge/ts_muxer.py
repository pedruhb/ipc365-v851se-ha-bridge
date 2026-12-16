"""
Zero-dependency H.264 Annex-B -> MPEG-TS (188-byte packets) live muxer.

Allows go2rtc (Windows/Linux without FFmpeg!), VLC, and Home Assistant's
`stream` (PyAV/FFmpeg) to consume /stream/cam0..2.ts natively with minimal latency.
"""

import struct
import time

PAT_PID = 0x0000
PMT_PID = 0x1000
VIDEO_PID = 0x0100

H264_AUD = b"\x00\x00\x00\x01\x09\xf0"


def _mpeg2_crc32(data: bytes) -> int:
    crc = 0xFFFFFFFF
    for b in data:
        crc ^= b << 24
        for _ in range(8):
            if crc & 0x80000000:
                crc = ((crc << 1) ^ 0x04C11DB7) & 0xFFFFFFFF
            else:
                crc = (crc << 1) & 0xFFFFFFFF
    return crc


def _build_pat_section() -> bytes:
    sec_len = 5 + 4 + 4  # 13
    sec = struct.pack(
        ">BHHBBBHH",
        0x00,               # table_id = PAT
        0xB000 | sec_len,
        0x0001,             # transport_stream_id
        0xC1,               # version=0, current_next=1
        0x00,               # section_number
        0x00,               # last_section_number
        0x0001,             # program_number = 1
        0xE000 | PMT_PID,
    )
    crc = _mpeg2_crc32(sec)
    return b"\x00" + sec + struct.pack(">I", crc)


def _build_pmt_section() -> bytes:
    # Program 1, PCR_PID=VIDEO_PID, 1 elementary stream: H.264 (0x1B) on VIDEO_PID
    es_info = struct.pack(">BHH", 0x1B, 0xE000 | VIDEO_PID, 0xF000)
    sec_len = 9 + len(es_info) + 4
    sec = (
        struct.pack(
            ">BHHBBBHH",
            0x02,                    # table_id = PMT
            0xB000 | sec_len,
            0x0001,                  # program_number
            0xC1,                    # version=0, current_next=1
            0x00,                    # section_number
            0x00,                    # last_section_number
            0xE000 | VIDEO_PID,      # PCR_PID
            0xF000,                  # program_info_length = 0
        )
        + es_info
    )
    crc = _mpeg2_crc32(sec)
    return b"\x00" + sec + struct.pack(">I", crc)


_PAT_PAYLOAD = _build_pat_section()
_PMT_PAYLOAD = _build_pmt_section()


def _encode_pts(pts90k: int) -> bytes:
    pts = pts90k & 0x1FFFFFFFF
    b0 = 0x21 | (((pts >> 30) & 0x07) << 1)
    b1 = (pts >> 22) & 0xFF
    b2 = 0x01 | (((pts >> 15) & 0x7F) << 1)
    b3 = (pts >> 7) & 0xFF
    b4 = 0x01 | ((pts & 0x7F) << 1)
    return bytes((b0, b1, b2, b3, b4))


def _encode_pcr(pcr90k: int) -> bytes:
    base = pcr90k & 0x1FFFFFFFF
    b0 = (base >> 25) & 0xFF
    b1 = (base >> 17) & 0xFF
    b2 = (base >> 9) & 0xFF
    b3 = (base >> 1) & 0xFF
    b4 = ((base & 0x01) << 7) | 0x7E
    b5 = 0x00
    return bytes((b0, b1, b2, b3, b4, b5))


class MpegTsMuxer:
    """Stateful per-client H.264 Annex-B to MPEG-TS packetizer."""

    def __init__(self, fps_hint: float = 15.0):
        self.cc_pat = 0
        self.cc_pmt = 0
        self.cc_vid = 0
        self.start_mono = time.monotonic()
        self.pts_base = 90000  # Start at 1.0s so PCR < PTS and never 0
        self.last_pts = 0
        self.last_psi_mono = 0.0
        self.last_pcr_mono = 0.0
        self.frame_step = max(3000, min(18000, int(round(90000.0 / max(5.0, fps_hint)))))

    def _psi_packet(self, pid: int, cc: int, payload: bytes) -> bytes:
        hdr = bytes((0x47, 0x40 | ((pid >> 8) & 0x1F), pid & 0xFF, 0x10 | (cc & 0x0F)))
        pad = 188 - 4 - len(payload)
        return hdr + payload + (b"\xFF" * pad)

    def mux_frame(self, annexb_au: bytes, is_keyframe: bool) -> bytes:
        out = bytearray()
        now = time.monotonic()

        # Emit PAT + PMT on every keyframe and at least every 0.5s (ISO 13818-1)
        if is_keyframe or (now - self.last_psi_mono) >= 0.5:
            out.extend(self._psi_packet(PAT_PID, self.cc_pat, _PAT_PAYLOAD))
            self.cc_pat = (self.cc_pat + 1) & 0x0F
            out.extend(self._psi_packet(PMT_PID, self.cc_pmt, _PMT_PAYLOAD))
            self.cc_pmt = (self.cc_pmt + 1) & 0x0F
            self.last_psi_mono = now

        wall_pts = self.pts_base + int((now - self.start_mono) * 90000)
        if self.last_pts == 0:
            pts = wall_pts
        elif wall_pts > self.last_pts + self.frame_step:
            pts = wall_pts
        else:
            pts = self.last_pts + self.frame_step
        self.last_pts = pts

        # Strip any trailing AUD appended by ChannelHub so FFmpeg/PyAV never sees
        # double AUDs inside a single PES packet, then prepend one clean leading AUD.
        clean_au = annexb_au
        while clean_au.endswith(H264_AUD):
            clean_au = clean_au[:-len(H264_AUD)]
        if not clean_au:
            return bytes(out)

        if not clean_au.startswith(b"\x00\x00\x00\x01\x09"):
            au_data = H264_AUD + clean_au
        else:
            au_data = clean_au

        pes_hdr = b"\x00\x00\x01\xe0\x00\x00\x80\x80\x05" + _encode_pts(pts)
        pes = pes_hdr + au_data

        need_pcr = is_keyframe or (now - self.last_pcr_mono) >= 0.08
        if need_pcr:
            self.last_pcr_mono = now

        off = 0
        total = len(pes)
        first = True

        while off < total:
            rem = total - off
            pusi = 0x40 if first else 0x00

            if first and need_pcr:
                # Include PCR (slightly behind PTS) + optional RAI on keyframes
                pcr_val = max(0, pts - 4500)
                pcr_bytes = _encode_pcr(pcr_val)
                af_flags = 0x50 if is_keyframe else 0x10  # RAI|PCR_flag or PCR_flag
                af_body = bytes((af_flags,)) + pcr_bytes
                max_pay = 188 - 4 - 1 - len(af_body)  # 176 bytes
                if rem < max_pay:
                    stuff = max_pay - rem
                    af = bytes((len(af_body) + stuff,)) + af_body + (b"\xFF" * stuff)
                    pay = pes[off:]
                else:
                    af = bytes((len(af_body),)) + af_body
                    pay = pes[off : off + max_pay]
                hdr = bytes((0x47, pusi | ((VIDEO_PID >> 8) & 0x1F), VIDEO_PID & 0xFF, 0x30 | self.cc_vid))
                out.extend(hdr)
                out.extend(af)
                out.extend(pay)
                off += len(pay)
            elif rem >= 184:
                hdr = bytes((0x47, pusi | ((VIDEO_PID >> 8) & 0x1F), VIDEO_PID & 0xFF, 0x10 | self.cc_vid))
                out.extend(hdr)
                out.extend(pes[off : off + 184])
                off += 184
            else:
                # Pad final TS packet with adaptation field stuffing
                stuff_total = 184 - rem  # 1..183
                if stuff_total == 1:
                    af = b"\x00"
                else:
                    af = bytes((stuff_total - 1, 0x00)) + (b"\xFF" * (stuff_total - 2))
                hdr = bytes((0x47, pusi | ((VIDEO_PID >> 8) & 0x1F), VIDEO_PID & 0xFF, 0x30 | self.cc_vid))
                out.extend(hdr)
                out.extend(af)
                out.extend(pes[off:])
                off = total

            self.cc_vid = (self.cc_vid + 1) & 0x0F
            first = False

        return bytes(out)
