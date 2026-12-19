#!/usr/bin/env python3
"""Host-side check of CRC and frame layout (same as firmware)."""


def crc16(data: bytes) -> int:
    crc = 0
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def u32le(n: int) -> bytes:
    return n.to_bytes(4, "little")


def build_request(opcode: int, payload: bytes, frame_num: int = 0) -> bytes:
    body = bytes([opcode, frame_num & 0xFF, (frame_num >> 8) & 0xFF])
    body += u32le(len(payload)) + b"\x00\x00" + u32le(len(payload)) + payload
    crc = crc16(body)
    return b"\x55\x66\xAA\xBB\x01" + crc.to_bytes(2, "little") + body + b"\x77\x88\xCC\xDD"


def parse_frame(buf: bytes):
    i = buf.find(b"\x55\x66\xAA\xBB\x01")
    assert i >= 0
    p = buf[i:]
    opcode = p[7]
    data_len = int.from_bytes(p[10:14], "little")
    data = p[14 : 14 + data_len]
    assert p[14 + data_len : 18 + data_len] == b"\x77\x88\xCC\xDD"
    return opcode, data


def main():
    payload = b"\x00"
    frame = build_request(0x11, payload)
    assert frame[:5] == b"\x55\x66\xAA\xBB\x01"
    assert frame[-4:] == b"\x77\x88\xCC\xDD"
    # firmware parser of REQUEST would see extra 00 00+len; device uses the builder layout.
    body = frame[7:-4]
    assert crc16(body) == int.from_bytes(frame[5:7], "little")

    # Fake device response without extra fields: opcode 11, 16-byte status
    status = bytes([0x02, 0x00, 0, 0, 1, 0, 0, 2]) + (3).to_bytes(4, "little") + (9).to_bytes(4, "little")
    body = bytes([0x11, 0, 0]) + u32le(len(status)) + status
    crc = crc16(body)
    resp = b"\x55\x66\xAA\xBB\x01" + crc.to_bytes(2, "little") + body + b"\x77\x88\xCC\xDD"
    op, data = parse_frame(resp)
    assert op == 0x11
    assert data[0] == 0x02  # open
    assert int.from_bytes(data[12:16], "little") == 9
    print("ok", frame.hex(), "resp", resp.hex())


if __name__ == "__main__":
    main()
