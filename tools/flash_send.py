#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""通过 UDP 把资源文件烧录到 FK743M3-VGT6 的外拓 QSPI Flash（W25Q64）。

协议（与 APP/flashres/flash_res.h 一致，小端）：
  包头 20B: magic 'FWUP' | type u16 | res_id u16 | seq u32 | total_size u32 | payload_len u16 | crc16 u16
  BEGIN: type=0, seq=0, total_size=文件总长
  DATA : type=1, seq=本块起始字节偏移, crc16=CRC16-CCITT-FALSE(载荷)
  END  : type=2, seq=整文件 CRC32(zlib)
  ACK  : type=0x80, total_size=0 成功 / 1 重发 / 2 错误
停等式：每包等 ACK 再发下一包。

用法（先在设备主菜单进入「资源烧录」页）：
  python flash_send.py ui_font_cn_16.bin 1
  python flash_send.py simhei_24.bin 2 --host 192.168.1.100
"""
import argparse
import socket
import struct
import sys
import time
import zlib

MAGIC = 0x50555746  # "FWUP"
T_BEGIN, T_DATA, T_END, T_ABORT, T_ACK = 0, 1, 2, 3, 0x80
HDR = struct.Struct("<IHHIIHH")
PAYLOAD_MAX = 1400

RES_NAMES = {1: "font16", 2: "font24", 3: "af_fw", 4: "user"}
# 分区容量（与 APP/flashres/flash_res.c 分区表一致）：
#   font16 512KB @0x010000 | font24 1MB @0x090000 | af_fw 32KB @0x190000 | user 6MB @0x200000

# CRC16-CCITT-FALSE 查表
_CRC16_TABLE = []
for _b in range(256):
    _c = _b << 8
    for _ in range(8):
        _c = ((_c << 1) ^ 0x1021) & 0xFFFF if _c & 0x8000 else (_c << 1) & 0xFFFF
    _CRC16_TABLE.append(_c)


def crc16(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc = ((crc << 8) ^ _CRC16_TABLE[((crc >> 8) ^ b) & 0xFF]) & 0xFFFF
    return crc


def send_pkt(sock, host, port, ptype, res_id, seq, total, payload=b""):
    hdr = HDR.pack(MAGIC, ptype, res_id, seq, total, len(payload), crc16(payload))
    sock.sendto(hdr + payload, (host, port))


def wait_ack(sock, res_id, seq, timeout):
    """等待匹配 (res_id, seq) 的 ACK，返回状态 0/1/2；超时返回 None"""
    deadline = time.time() + timeout
    while time.time() < deadline:
        sock.settimeout(max(0.01, deadline - time.time()))
        try:
            data, _ = sock.recvfrom(2048)
        except socket.timeout:
            return None
        if len(data) < HDR.size:
            continue
        magic, ptype, rid, aseq, status, _plen, _crc = HDR.unpack(data[:HDR.size])
        if magic == MAGIC and ptype == T_ACK and rid == res_id and aseq == seq:
            return status
    return None


def main():
    ap = argparse.ArgumentParser(description="UDP 资源烧录（先让设备进入「资源烧录」页）")
    ap.add_argument("file", help="要烧录的文件")
    ap.add_argument("res_id", type=int, choices=sorted(RES_NAMES),
                    help="资源 id: " + ", ".join(f"{k}={v}" for k, v in RES_NAMES.items()))
    ap.add_argument("--host", default="192.168.1.100", help="设备 IP")
    ap.add_argument("--port", type=int, default=5001, help="设备端口")
    ap.add_argument("--chunk", type=int, default=1024, help="数据块大小（≤1400）")
    args = ap.parse_args()

    chunk = min(args.chunk, PAYLOAD_MAX)
    with open(args.file, "rb") as f:
        blob = f.read()
    total = len(blob)
    file_crc = zlib.crc32(blob) & 0xFFFFFFFF
    name = RES_NAMES[args.res_id]
    print(f"{args.file} -> {name} @ {args.host}:{args.port}, {total} B, crc32={file_crc:08X}")

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("0.0.0.0", args.port))  # 固定源端口，设备 ACK 原路返回

    try:
        # BEGIN（设备端要擦分区，超时给足）
        for attempt in range(3):
            send_pkt(sock, args.host, args.port, T_BEGIN, args.res_id, 0, total)
            st = wait_ack(sock, args.res_id, 0, 60.0)
            if st == 0:
                break
            if st == 2:
                sys.exit("设备拒绝（id 非法 / 超出分区容量 / Flash 错误）")
            print(f"BEGIN 无应答，重试 {attempt + 1}/3")
        else:
            sys.exit("BEGIN 超时：确认设备在烧录页且网络通畅")

        # DATA：seq = 字节偏移，停等 + 重发
        off = 0
        t0 = time.time()
        while off < total:
            data = blob[off:off + chunk]
            for _ in range(5):
                send_pkt(sock, args.host, args.port, T_DATA, args.res_id, off, total, data)
                st = wait_ack(sock, args.res_id, off, 2.0)
                if st == 0:
                    break
                if st == 2:
                    sys.exit(f"设备在偏移 {off} 报错，会话作废")
            else:
                sys.exit(f"偏移 {off} 重发 5 次仍无应答")
            off += len(data)
            pct = off * 100 // total
            rate = off / max(time.time() - t0, 0.001) / 1024
            print(f"\r  {off}/{total} B  {pct:3d}%  {rate:6.1f} KB/s", end="", flush=True)
        print()

        # END：seq 携带整文件 CRC32，设备比对后写 manifest
        send_pkt(sock, args.host, args.port, T_END, args.res_id, file_crc, total)
        st = wait_ack(sock, args.res_id, file_crc, 30.0)
        if st == 0:
            print(f"完成：{name} 已写入外拓 Flash（{total} B, crc32={file_crc:08X}）")
        elif st == 2:
            sys.exit("校验失败或 manifest 写入失败")
        else:
            sys.exit("END 无应答")
    except KeyboardInterrupt:
        print("\n中断，发送 ABORT")
        try:
            send_pkt(sock, args.host, args.port, T_ABORT, args.res_id, 0, total)
        except OSError:
            pass
        sys.exit(130)
    finally:
        sock.close()


if __name__ == "__main__":
    main()
