#!/usr/bin/env python3
"""从设备抓一张屏幕截图并保存成 PNG（可选放大）。

用法：
  python tools/shot.py                    # 存成 shot.png
  python tools/shot.py -o before.png -z 2 # 存成 before.png，放大 2 倍便于看像素
"""
import argparse
import sys
import time

try:
    import serial
except ImportError:
    sys.exit("需要 pyserial：pip install pyserial")

W, H = 320, 240


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-p", "--port", default="COM8")
    ap.add_argument("-b", "--baud", type=int, default=115200)
    ap.add_argument("-o", "--out", default="shot.png")
    ap.add_argument("-z", "--zoom", type=int, default=2)
    ap.add_argument("--timeout", type=float, default=45)
    args = ap.parse_args()

    sp = serial.Serial()
    sp.port = args.port
    sp.baudrate = args.baud
    sp.timeout = 0.2
    sp.dtr = False
    sp.rts = False
    sp.open()
    sp.reset_input_buffer()
    time.sleep(0.4)

    sp.write(b"shot\r\n")
    sp.flush()

    need = W * H * 3
    buf = bytearray()
    deadline = time.time() + args.timeout
    start = None
    marker = b"@@SCREENSHOT_BEGIN@@"

    while time.time() < deadline:
        data = sp.read(16384)
        if not data:
            continue
        buf += data
        if start is None:
            i = buf.find(marker)
            if i >= 0:
                # 标记之后先是一个换行，然后是 "P6\n320 240\n255\n"
                after = i + len(marker)
                hdr_end = buf.find(b"255\n", after)
                if hdr_end >= 0:
                    start = hdr_end + 4
        if start is not None and len(buf) - start >= need:
            break

    sp.close()

    if start is None:
        sys.exit("没收到截图头部。设备有响应吗？先跑 `python tools/psu.py status` 试试。")

    data = bytes(buf[start:start + need])
    if len(data) < need:
        sys.exit(f"数据不足：拿到 {len(data)} / {need} 字节（可以调大 --timeout）")

    try:
        from PIL import Image
    except ImportError:
        ppm = args.out.rsplit(".", 1)[0] + ".ppm"
        with open(ppm, "wb") as f:
            f.write(b"P6\n%d %d\n255\n" % (W, H))
            f.write(data)
        print(f"没装 Pillow，已存成 PPM：{ppm}")
        return

    img = Image.frombytes("RGB", (W, H), data)
    if args.zoom > 1:
        img = img.resize((W * args.zoom, H * args.zoom), Image.NEAREST)
    img.save(args.out)
    print(f"saved {args.out} ({img.width}x{img.height})")


if __name__ == "__main__":
    main()
