#!/usr/bin/env python3
"""串口日志抓取（可靠的字节级读取，并可选复位开发板）。

为什么不用 PowerShell 的 SerialPort：它的 DTR/RTS 处理会意外把 ESP32 的
自动复位电路拉进"保持复位"状态，导致一个字节都读不到；而且
Set-Content -Encoding UTF8 会把 0x80-0xFF 重新编码，日志里的中文变成 ???。

用法：
  python tools/serial.py                      # 抓 10 秒，不复位
  python tools/serial.py -t 15 -r             # 先复位再抓 15 秒（看完整启动日志）
  python tools/serial.py -c "help" -t 6       # 抓 6 秒，同时发一条 CLI 命令
"""
import argparse
import sys
import time

try:
    import serial
except ImportError:
    sys.exit("需要 pyserial：<idf_python> -m pip install pyserial")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-p", "--port", default="COM8")
    ap.add_argument("-b", "--baud", type=int, default=115200)
    ap.add_argument("-t", "--seconds", type=float, default=10)
    ap.add_argument("-r", "--reset", action="store_true", help="先复位开发板")
    ap.add_argument("-c", "--command", default=None, help="抓取期间发送的命令（自动加回车）")
    ap.add_argument("-o", "--out", default=None)
    args = ap.parse_args()

    sp = serial.Serial()
    sp.port = args.port
    sp.baudrate = args.baud
    sp.timeout = 0.1
    # 关键：不要碰 DTR/RTS。很多 ESP32 板把它们接到 EN/IO0 的自动复位电路上，
    # 一旦置位就会把芯片按在复位状态里，串口一个字节都不会有。
    sp.dtr = False
    sp.rts = False
    sp.open()

    if args.reset:
        # 标准 esptool 复位序列：EN 拉低再放开
        sp.setDTR(False)
        sp.setRTS(True)
        time.sleep(0.12)
        sp.setRTS(False)
        time.sleep(0.05)

    sp.reset_input_buffer()
    deadline = time.time() + args.seconds
    sent = False
    chunks = []

    while time.time() < deadline:
        data = sp.read(4096)
        if data:
            chunks.append(data)
            continue
        if args.command and not sent and (deadline - time.time()) < args.seconds * 0.6:
            sp.write((args.command + "\r\n").encode())
            sp.flush()
            sent = True

    sp.close()
    raw = b"".join(chunks)

    text = raw.decode("utf-8", errors="replace")
    if args.out:
        with open(args.out, "wb") as f:
            f.write(raw)
        print(f"[saved {len(raw)} bytes -> {args.out}]")

    print(f"=== captured {len(raw)} bytes ===")
    print(text)


if __name__ == "__main__":
    main()
