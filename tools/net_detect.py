"""接收 MCU 的原始 RGB565 帧，在 PC 端做识别并显示（机械臂到位前的链路验证 demo）。

用法:
    python net_detect.py                          # OpenCV 颜色+形状识别，无额外依赖
    python net_detect.py --mode yolo              # YOLOv8n 通用检测（需 pip install ultralytics）
    python net_detect.py --save frames            # 保存原始帧，后续采集训练数据用
    python net_detect.py --headless --duration 10 # 不开窗口，只跑统计（自动化验证用）

帧头布局必须与 APP/net/net_task.h 保持一致（复用 net_viewer.py 的定义）。
"""

import argparse
import os
import socket
import time

import cv2
import numpy as np

from net_viewer import HEADER, MAGIC, MAX_PAYLOAD, rgb565_to_bgr

# HSV 阈值（OpenCV 的 H 范围是 0~179）；红色跨 0 需要两段
COLOR_RANGES = [
    ("red", (0, 120, 70), (10, 255, 255), (170, 120, 70), (179, 255, 255)),
    ("yellow", (20, 120, 70), (35, 255, 255), None, None),
    ("green", (36, 80, 60), (85, 255, 255), None, None),
    ("blue", (90, 80, 60), (130, 255, 255), None, None),
]
MIN_AREA = 150


class FrameAssembler:
    """按帧头重组分片，返回完整帧；不完整的帧直接丢弃。"""

    def __init__(self):
        self.frames = {}
        self.dropped = 0

    def feed(self, data):
        if len(data) < HEADER.size:
            return None
        magic, frame_id, pkt_idx, pkt_total, payload_len, width, height, _fmt = HEADER.unpack_from(data)
        if magic != MAGIC or len(data) < HEADER.size + payload_len:
            return None

        frame = self.frames.get(frame_id)
        if frame is None:
            frame = {
                "buf": bytearray(width * height * 2),
                "got": [False] * pkt_total,
                "count": 0,
                "size": (width, height),
            }
            self.frames[frame_id] = frame
            # 只保留最近几帧，避免丢帧时内存无限增长
            for old_id in list(self.frames)[:-4]:
                self.frames.pop(old_id, None)
                self.dropped += 1

        offset = pkt_idx * MAX_PAYLOAD
        if offset + payload_len > len(frame["buf"]):
            return None
        frame["buf"][offset:offset + payload_len] = data[HEADER.size:HEADER.size + payload_len]
        if not frame["got"][pkt_idx]:
            frame["got"][pkt_idx] = True
            frame["count"] += 1

        if frame["count"] < pkt_total:
            return None

        width, height = frame["size"]
        img = rgb565_to_bgr(frame["buf"], width, height)
        self.frames.pop(frame_id, None)
        return frame_id, img


def classify_shape(contour):
    approx = cv2.approxPolyDP(contour, 0.04 * cv2.arcLength(contour, True), True)
    if len(approx) == 3:
        return "tri"
    if len(approx) == 4:
        return "quad"
    return "round"


def detect_color_shape(bgr):
    """多颜色 + 形状识别，返回 [{label, box, area}]。"""
    hsv = cv2.cvtColor(bgr, cv2.COLOR_BGR2HSV)
    kernel = np.ones((3, 3), np.uint8)
    dets = []
    for name, lo, hi, lo2, hi2 in COLOR_RANGES:
        mask = cv2.inRange(hsv, np.array(lo), np.array(hi))
        if lo2 is not None:
            mask |= cv2.inRange(hsv, np.array(lo2), np.array(hi2))
        mask = cv2.morphologyEx(mask, cv2.MORPH_OPEN, kernel)
        mask = cv2.morphologyEx(mask, cv2.MORPH_CLOSE, kernel)
        # findContours 在 OpenCV 3.x 返回三项、4.x 及以后返回两项，取倒数第二项兼容
        for cnt in cv2.findContours(mask, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)[-2]:
            area = cv2.contourArea(cnt)
            if area < MIN_AREA:
                continue
            x, y, w, h = cv2.boundingRect(cnt)
            dets.append({"label": f"{name}-{classify_shape(cnt)}", "box": (x, y, w, h), "area": area})
    return dets


class YoloDetector:
    """YOLOv8n 通用检测，首次运行会自动下载权重。"""

    def __init__(self, weights="yolov8n.pt"):
        from ultralytics import YOLO

        self.model = YOLO(weights)

    def __call__(self, bgr):
        dets = []
        for r in self.model(bgr, imgsz=320, verbose=False):
            for box in r.boxes:
                x1, y1, x2, y2 = box.xyxy[0].tolist()
                conf = float(box.conf[0])
                name = self.model.names[int(box.cls[0])]
                dets.append({
                    "label": f"{name} {conf:.2f}",
                    "box": (int(x1), int(y1), int(x2 - x1), int(y2 - y1)),
                    "area": (x2 - x1) * (y2 - y1),
                })
        return dets


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=5000)
    ap.add_argument("--mode", choices=["color", "yolo"], default="color")
    ap.add_argument("--save", default=None, help="保存原始帧的目录")
    ap.add_argument("--headless", action="store_true", help="不开窗口，只打印统计")
    ap.add_argument("--duration", type=float, default=0.0, help="headless 下运行秒数，0 表示一直跑")
    args = ap.parse_args()

    detect = YoloDetector() if args.mode == "yolo" else detect_color_shape
    if args.save:
        os.makedirs(args.save, exist_ok=True)

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 22)
    sock.settimeout(0.5)  # 收不到数据时也要能按 --duration 退出
    try:
        sock.bind(("0.0.0.0", args.port))
    except OSError as e:
        print(f"bind failed: {e}（是否有另一个接收脚本占着 {args.port} 端口？）")
        return
    print(f"listening on 0.0.0.0:{args.port}, mode={args.mode}")

    asm = FrameAssembler()
    t0 = last_report = time.time()
    frames = det_total = 0
    det_ms_sum = 0.0

    while True:
        try:
            data, _ = sock.recvfrom(65535)
        except socket.timeout:
            if args.headless and args.duration > 0 and time.time() - t0 >= args.duration:
                break
            continue
        item = asm.feed(data)
        if item is None:
            continue
        frame_id, img = item

        t = time.time()
        dets = detect(img)
        det_ms = (time.time() - t) * 1000

        frames += 1
        det_total += len(dets)
        det_ms_sum += det_ms

        if args.save:
            cv2.imwrite(os.path.join(args.save, f"f{frame_id:06d}.png"), img)

        if not args.headless:
            for d in dets:
                x, y, w, h = d["box"]
                cv2.rectangle(img, (x, y), (x + w, y + h), (0, 255, 0), 1)
                cv2.putText(img, d["label"], (x, max(y - 4, 10)),
                            cv2.FONT_HERSHEY_SIMPLEX, 0.4, (0, 255, 0), 1)
            cv2.putText(img, f"id={frame_id} det={len(dets)} {det_ms:.1f}ms", (4, 14),
                        cv2.FONT_HERSHEY_SIMPLEX, 0.4, (0, 255, 255), 1)
            cv2.imshow("detect", img)
            if cv2.waitKey(1) & 0xFF == ord("q"):
                break

        now = time.time()
        if now - last_report >= 1.0:
            span = now - last_report
            print(f"fps={frames / span:.1f} det/frame={det_total / max(frames, 1):.1f} "
                  f"det_ms={det_ms_sum / max(frames, 1):.1f} dropped={asm.dropped}")
            frames = det_total = 0
            det_ms_sum = 0.0
            last_report = now

        if args.headless and args.duration > 0 and now - t0 >= args.duration:
            break

    sock.close()
    if not args.headless:
        cv2.destroyAllWindows()


if __name__ == "__main__":
    main()
