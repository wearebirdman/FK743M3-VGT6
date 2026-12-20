"""接收 MCU 通过 UDP 发来的原始 RGB565 帧并显示。

用法: python net_viewer.py [端口]
依赖: numpy, opencv-python
"""

import socket
import struct
import sys

import cv2
import numpy as np

MAGIC = 0x474D4946
# magic, frame_id, pkt_idx, pkt_total, payload_len, width, height, format
HEADER = struct.Struct("<IIHHHHHH")
MAX_PAYLOAD = 1452


def rgb565_to_bgr(raw, width, height):
    px = np.frombuffer(raw, dtype=np.uint16).reshape(height, width)
    b = ((px & 0x1F) << 3).astype(np.uint8)
    g = (((px >> 5) & 0x3F) << 2).astype(np.uint8)
    r = (((px >> 11) & 0x1F) << 3).astype(np.uint8)
    return np.stack([b, g, r], axis=-1)


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 5000
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 22)
    sock.bind(("0.0.0.0", port))
    print(f"listening on 0.0.0.0:{port}, header={HEADER.size}B, max payload={MAX_PAYLOAD}B")

    frames = {}
    shown = 0
    while True:
        data, _ = sock.recvfrom(65535)
        if len(data) < HEADER.size:
            continue
        magic, frame_id, pkt_idx, pkt_total, payload_len, width, height, _fmt = HEADER.unpack_from(data)
        if magic != MAGIC or len(data) < HEADER.size + payload_len:
            continue

        frame = frames.get(frame_id)
        if frame is None:
            frame = {
                "buf": bytearray(width * height * 2),
                "got": [False] * pkt_total,
                "count": 0,
                "size": (width, height),
            }
            frames[frame_id] = frame
            # 只保留最近几帧，避免丢帧时内存无限增长
            for old_id in list(frames)[:-4]:
                frames.pop(old_id, None)

        offset = pkt_idx * MAX_PAYLOAD
        if offset + payload_len > len(frame["buf"]):
            continue
        frame["buf"][offset:offset + payload_len] = data[HEADER.size:HEADER.size + payload_len]
        if not frame["got"][pkt_idx]:
            frame["got"][pkt_idx] = True
            frame["count"] += 1

        if frame["count"] < pkt_total:
            continue

        width, height = frame["size"]
        cv2.imshow("MCU", rgb565_to_bgr(frame["buf"], width, height))
        frames.pop(frame_id, None)
        shown += 1
        if shown % 20 == 0:
            print(f"frames shown={shown}")
        if cv2.waitKey(1) & 0xFF == ord("q"):
            break

    sock.close()
    cv2.destroyAllWindows()


if __name__ == "__main__":
    main()
