#!/usr/bin/env python3
"""发送一条 CLI 命令并把**可安全显示**的结果打印出来。

为什么要这个包装：PowerShell 控制台会用 GBK 重新解释 UTF-8 输出，
中文和部分字节会变成乱码（看起来像"设备吐垃圾"，其实是显示问题）。
这个脚本直接读原始字节、按 UTF-8 解码、只打印有效行。

用法：
  python tools/psu.py status
  python tools/psu.py "set 48.5"
  python tools/psu.py hwtest -t 12
  python tools/psu.py dump
"""
import argparse
import sys
import time

try:
    import serial
except ImportError:
    sys.exit("需要 pyserial")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("command", nargs="?", default=None)
    ap.add_argument("-p", "--port", default="COM8")
    ap.add_argument("-b", "--baud", type=int, default=115200)
    ap.add_argument("-t", "--seconds", type=float, default=9)
    ap.add_argument("--reset", action="store_true")
    args = ap.parse_args()

    sp = serial.Serial()
    sp.port = args.port
    sp.baudrate = args.baud
    sp.timeout = 0.1
    sp.dtr = False          # 别碰 DTR/RTS，否则会把板子按在复位态
    sp.rts = False
    sp.open()

    if args.reset:
        sp.setDTR(False); sp.setRTS(True); time.sleep(0.12)
        sp.setRTS(False); time.sleep(0.05)

    sp.reset_input_buffer()
    deadline = time.time() + args.seconds
    sent = False
    buf = bytearray()

    while time.time() < deadline:
        data = sp.read(4096)
        if data:
            buf += data
            continue
        if args.command and not sent and (deadline - time.time()) < args.seconds * 0.55:
            sp.write((args.command + "\r\n").encode())
            sp.flush()
            sent = True

    sp.close()

    text = buf.decode("utf-8", errors="replace")
    # 只保留"看起来像人话"的行：过滤掉 bootloader 的二进制噪声
    for line in text.splitlines():
        line = line.rstrip()
        if not line:
            continue
        # 计算可打印比例，太低就跳过
        printable = sum(1 for ch in line if ch == "\t" or 32 <= ord(ch))
        if printable / max(1, len(line)) < 0.9:
            continue
        print(line)


if __name__ == "__main__":
    main()
