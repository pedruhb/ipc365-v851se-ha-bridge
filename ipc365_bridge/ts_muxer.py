"""
Zero-dependency H.264 Annex-B -> MPEG-TS (188-byte packets) live muxer.

Allows go2rtc (Windows/Linux without FFmpeg!), VLC, and Home Assistant to consume
/stream/cam0.ts, /stream/cam1.ts, and /stream/cam2.ts natively with minimal latency.
"""

import struct
import time

PAT_PID = 0x0000
PMT_PID = 0x1000
VIDEO_PID = 0x0100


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
    body = struct.pack(">BBHHHBBHH",
        0x00,        # table_id = PAT
        0xB0,        # section_syntax_indicator(1) + 0 + reserved(11) + length_hi(0)
        13,          # section_length (9 bytes header/entry + 4 bytes CRC) -- overwritten below
        0x0001,      # transport_stream_id
        0xC1,        # version=0, current_next=1
        0x00,        # section_number
        0x00,        # last_section_number
        0x0001,      # program_number = 1
        0xE000 | PMT_PID,
    )
    # Re-pack cleanly: table_id(1) + syntax/len(2) + tsid(2) + ver(1) + sec(1) + last(1) + prog(2) + pmt_pid(2)
    sec_len = 5 + 4 + 4  # 13
    sec = struct.pack(">BH H B B B H H", 0x00, 0xB000 | sec_len, 0x0001, 0xC1, 0x00, 0x00, 0x0001, 0xE000 | PMT_PID)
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

    def __init__(self):
        self.cc_pat = 0
        self.cc_pmt = 0
        self.cc_vid = 0
        self.start_mono = time.monotonic()
        self.last_pts = 0

    def _psi_packet(self, pid: int, cc: int, payload: bytes) -> bytes:
        hdr = bytes((0x47, 0x40 | ((pid >> 8) & 0x1F), pid & 0xFF, 0x10 | (cc & 0x0F)))
        pad = 188 - 4 - len(payload)
        return hdr + payload + (b"\xFF" * pad)

    def mux_frame(self, annexb_au: bytes, is_keyframe: bool) -> bytes:
        out = bytearray()

        if is_keyframe:
            out.extend(self._psi_packet(PAT_PID, self.cc_pat, _PAT_PAYLOAD))
            self.cc_pat = (self.cc_pat + 1) & 0x0F
            out.extend(self._psi_packet(PMT_PID, self.cc_pmt, _PMT_PAYLOAD))
            self.cc_pmt = (self.cc_pmt + 1) & 0x0F

        pts = int((time.monotonic() - self.start_mono) * 90000)
        if pts <= self.last_pts:
            pts = self.last_pts + 3000  # minimum +33ms monotonic step
        self.last_pts = pts

        # Ensure AUD at start of PES access unit for strict MPEG-TS decoders
        if not annexb_au.startswith(b"\x00\x00\x00\x01\x09"):
            au_data = b"\x00\x00\x00\x01\x09\xf0" + annexb_au
        else:
            au_data = annexb_au

        pes_hdr = b"\x00\x00\x01\xe0\x00\x00\x80\x80\x05" + _encode_pts(pts)
        pes = pes_hdr + au_data

        off = 0
        total = len(pes)
        first = True

        while off < total:
            rem = total - off
            pusi = 0x40 if first else 0x00

            if first and is_keyframe:
                # Include PCR + random_access_indicator in adaptation field (8 bytes total incl. length byte)
                pcr_bytes = _encode_pcr(pts)
                af_body = b"\x50" + pcr_bytes  # RAI(0x40) | PCR_flag(0x10)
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
