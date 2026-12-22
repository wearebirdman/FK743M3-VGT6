"""接收 MCU 的原始 RGB565 帧，PC 端识别手势（比划 1~5）。

用法:
    python net_gesture.py                      # 经典 OpenCV 方案（肤色 + 凸包缺陷），无额外依赖
    python net_gesture.py --mode mediapipe     # MediaPipe 手部关键点（需 pip install mediapipe，更稳）
    python net_gesture.py --debug              # 同时显示肤色掩码，调阈值用
    python net_gesture.py --headless --duration 10

规则:
    检出到手        → 画绿框
    手势为 1~5      → 在绿框旁边写数字
    没检出到手      → 不画框
    手势不在 1~5    → 只画框、不写数字（握拳、误检、手指没张开都算）
"""

import argparse
import math
import os
import socket
import time

import cv2
import numpy as np

from net_detect import FrameAssembler

GREEN = (0, 255, 0)
MIN_HAND_AREA = 1500            # 小于这个面积视为噪声
MAX_HAND_AREA_RATIO = 0.5       # 大于半个画面视为背景/墙面，不当手
STABLE_FRAMES = 3               # 连续 N 帧同一结果才显示，避免数字乱跳


def skin_mask(bgr):
    """肤色分割：YCrCb 与 HSV 双判据取交集，再做开闭运算去噪。"""
    ycrcb = cv2.cvtColor(bgr, cv2.COLOR_BGR2YCrCb)
    hsv = cv2.cvtColor(bgr, cv2.COLOR_BGR2HSV)
    m_ycc = cv2.inRange(ycrcb, (0, 135, 80), (255, 175, 125))
    m_hsv = cv2.inRange(hsv, (0, 25, 60), (25, 255, 255))
    mask = cv2.bitwise_and(m_ycc, m_hsv)
    kernel = cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (3, 3))
    mask = cv2.morphologyEx(mask, cv2.MORPH_OPEN, kernel)
    return cv2.morphologyEx(mask, cv2.MORPH_CLOSE, kernel)


def find_hand(mask):
    """取面积最大的连通域作为手，过滤过小和过大的区域。"""
    cnts = cv2.findContours(mask, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)[-2]
    if not cnts:
        return None
    cnt = max(cnts, key=cv2.contourArea)
    area = cv2.contourArea(cnt)
    h, w = mask.shape
    if area < MIN_HAND_AREA or area > MAX_HAND_AREA_RATIO * w * h:
        return None
    return cnt, area


def _cut_wrist(mask, box):
    """从手掌最宽的一行往下找明显收窄的位置，把手腕/手臂切掉并裁掉，避免手臂被当成手指。"""
    x, y, w, h = box
    roi = mask[y:y + h, x:x + w]
    rows = roi.sum(axis=1) / 255.0
    if rows.max() <= 0:
        return roi
    palm_r = int(np.argmax(rows))
    for r in range(palm_r, h):
        if rows[r] < 0.7 * rows[palm_r]:
            return roi[:r]                      # 裁掉手腕，只留手指和手掌
    return roi


def _row_runs(row):
    """一行的连通段数（手指之间有缝，所以一根手指占一段）。"""
    on = (row > 0).astype(np.int8)
    return len(np.flatnonzero(np.diff(np.r_[0, on, 0]))) // 2


def count_fingers(mask, box):
    """数手指：手指区域取每行连通段数的最大值；再补上握拳/单指区分和侧向拇指。

    前提是手基本竖直举着（手指朝上、手臂在下），这是比划数字的自然姿势。
    """
    roi = _cut_wrist(mask, box)
    h, w = roi.shape
    if h < 12 or w < 12:
        return 0

    runs = np.array([_row_runs(row) for row in roi])
    widths = roi.sum(axis=1) / 255.0
    palm_w = float(widths.max())
    palm_h = int(np.sum(widths >= 0.7 * palm_w))   # 手掌主体所占的行数

    band = runs[int(h * 0.08):int(h * 0.55)]        # 手掌以上的区域
    fingers = int(band.max()) if band.size else 0

    if fingers <= 1:
        # 握拳和单指都是 1 段：单指会在手掌上方多出一截
        return 1 if h - palm_h > 0.5 * palm_h else 0

    # 侧向张开的大拇指：手掌最宽处明显超过手掌典型宽度
    palm_band = widths[int(h * 0.55):]
    if palm_band.size and palm_band.max() > 1.4 * np.median(palm_band):
        fingers += 1
    return fingers


def detect_gesture(bgr):
    """经典方案：返回 (box, 手指数量, mask)，没检出到手返回 None。"""
    mask = skin_mask(bgr)
    found = find_hand(mask)
    if found is None:
        return None
    cnt = found[0]
    box = cv2.boundingRect(cnt)
    return box, count_fingers(mask, box), mask


class MediaPipeHand:
    """MediaPipe 关键点方案：21 个关键点判断每根手指是否伸直。

    兼容两套 API：旧版 mp.solutions.hands，以及新版 Tasks API（需要 hand_landmarker.task 模型文件）。
    """

    MODEL_URL = ("https://storage.googleapis.com/mediapipe-models/hand_landmarker/"
                 "hand_landmarker/float16/1/hand_landmarker.task")

    def __init__(self, model_path=None):
        import mediapipe as mp

        self.mp = mp
        self.legacy = hasattr(mp, "solutions") and hasattr(mp.solutions, "hands")
        if self.legacy:
            self.detector = mp.solutions.hands.Hands(static_image_mode=False, max_num_hands=1,
                                                     min_detection_confidence=0.5,
                                                     min_tracking_confidence=0.5)
            return

        from mediapipe.tasks import python as mp_python
        from mediapipe.tasks.python import vision

        if not model_path:
            model_path = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                      "hand_landmarker.task")
        if not os.path.exists(model_path):
            raise FileNotFoundError(f"未找到模型文件 {model_path}\n"
                                    f"请下载后放到该路径：{self.MODEL_URL}")
        self.detector = vision.HandLandmarker.create_from_options(vision.HandLandmarkerOptions(
            base_options=mp_python.BaseOptions(model_asset_path=model_path),
            num_hands=1,
            running_mode=vision.RunningMode.IMAGE,
            min_hand_detection_confidence=0.5,
            min_hand_presence_confidence=0.5,
            min_tracking_confidence=0.5))

    def _landmarks(self, bgr):
        """返回 21 个归一化关键点，没检出到手返回 None。"""
        rgb = cv2.cvtColor(bgr, cv2.COLOR_BGR2RGB)
        if self.legacy:
            res = self.detector.process(rgb)
            return res.multi_hand_landmarks[0].landmark if res.multi_hand_landmarks else None
        res = self.detector.detect(self.mp.Image(image_format=self.mp.ImageFormat.SRGB, data=rgb))
        return res.hand_landmarks[0] if res.hand_landmarks else None

    def __call__(self, bgr):
        lm = self._landmarks(bgr)
        if lm is None:
            return None

        h, w = bgr.shape[:2]

        def dist(a, b):
            return math.hypot((lm[a].x - lm[b].x) * w, (lm[a].y - lm[b].y) * h)

        xs = [p.x * w for p in lm]
        ys = [p.y * h for p in lm]
        x0, y0 = int(min(xs)), int(min(ys))
        box = (x0, y0, int(max(xs)) - x0, int(max(ys)) - y0)

        n = 0
        for tip, pip in ((8, 6), (12, 10), (16, 14), (20, 18)):
            if dist(tip, 0) > dist(pip, 0) * 1.1:      # 指尖比近节更远离手腕
                n += 1
        if dist(4, 17) > dist(3, 17) * 1.05:           # 拇指：指尖比指间关节更远离小指根
            n += 1
        return box, n, None


def draw_result(img, box, gesture):
    """绿框框住手；手势是 1~5 才在框旁边写数字。"""
    x, y, w, h = box
    cv2.rectangle(img, (x, y), (x + w, y + h), GREEN, 2)
    if gesture is None or not 1 <= gesture <= 5:
        return
    # 优先写在框右侧，右边放不下就写左侧
    tx = x + w + 8 if x + w + 40 < img.shape[1] else max(x - 30, 2)
    ty = min(max(y + h // 2 + 10, 20), img.shape[0] - 6)
    cv2.putText(img, str(gesture), (tx, ty), cv2.FONT_HERSHEY_SIMPLEX, 1.0, GREEN, 2)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=5000)
    ap.add_argument("--mode", choices=["classic", "mediapipe"], default="classic")
    ap.add_argument("--model", default=None, help="hand_landmarker.task 路径（新版 MediaPipe 才需要）")
    ap.add_argument("--debug", action="store_true", help="同时显示肤色掩码")
    ap.add_argument("--headless", action="store_true", help="不开窗口，只打印统计")
    ap.add_argument("--duration", type=float, default=0.0, help="headless 下运行秒数，0 表示一直跑")
    args = ap.parse_args()

    if args.mode == "mediapipe":
        try:
            detect = MediaPipeHand(args.model)
        except ImportError:
            print("未安装 mediapipe，请先 pip install mediapipe，或改用 --mode classic")
            return
        except FileNotFoundError as e:
            print(e)
            return
        print(f"mediapipe API: {'solutions(旧版)' if detect.legacy else 'tasks(新版)'}")
    else:
        detect = detect_gesture

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 22)
    sock.settimeout(0.5)
    try:
        sock.bind(("0.0.0.0", args.port))
    except OSError as e:
        print(f"bind failed: {e}（是否有另一个接收脚本占着 {args.port} 端口？）")
        return
    print(f"listening on 0.0.0.0:{args.port}, mode={args.mode}")

    asm = FrameAssembler()
    t0 = last_report = time.time()
    frames = with_hand = 0
    history = []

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

        result = detect(img)
        frames += 1
        if result is not None:
            with_hand += 1
            box, raw, mask = result
            history.append(raw)
        else:
            box, mask = None, None
            history.append(None)
        history = history[-STABLE_FRAMES:]

        # 连续 STABLE_FRAMES 帧结果一致才认作稳定手势
        gesture = history[0] if len(history) == STABLE_FRAMES and len(set(history)) == 1 else None

        if not args.headless:
            if box is not None:
                draw_result(img, box, gesture)
            cv2.putText(img, f"id={frame_id} gesture={gesture if gesture else '-'}",
                        (4, 14), cv2.FONT_HERSHEY_SIMPLEX, 0.4, (0, 255, 255), 1)
            cv2.imshow("gesture", img)
            if args.debug and mask is not None:
                cv2.imshow("mask", mask)
            if cv2.waitKey(1) & 0xFF == ord("q"):
                break

        now = time.time()
        if now - last_report >= 1.0:
            span = now - last_report
            print(f"fps={frames / span:.1f} hand={with_hand}/{frames} "
                  f"gesture={gesture if gesture else '-'} dropped={asm.dropped}")
            frames = with_hand = 0
            last_report = now

        if args.headless and args.duration > 0 and now - t0 >= args.duration:
            break

    sock.close()
    if not args.headless:
        cv2.destroyAllWindows()


if __name__ == "__main__":
    main()
