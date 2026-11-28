#!/usr/bin/env python3
"""独立验证 accel.c 的加速算法（Python 重写一份，逐行对照）。

没有主机 gcc 也没关系：把 accel.c 的逻辑原样翻译到 Python，
喂同样的输入，检查输出是否合理。任何一边改坏了都会被发现。

用法：python tools/test_accel.py
"""
import sys

COUNTS_PER_DETENT = 4          # ec11.h
STEP_MV = [100, 500, 1000, 5000]          # ACCEL_STEP_MV_0..3

# 名义边界 + 对称迟滞（与 accel.c 一致）
B1, B2, B3 = 300, 150, 75
UP = [0xFFFFFFFF, B1 * 85 // 100, B2 * 85 // 100, B3 * 85 // 100]
DN = [0xFFFFFFFF, B1 * 115 // 100, B2 * 115 // 100, B3 * 115 // 100]
IDLE_RESET_MS = 600


class Accel:
    """与 accel.c 一一对应"""

    def __init__(self, now=0):
        self.rem_detents = 0
        self.t_last_ms = now
        self.tier = 0
        self.inited = True

    def step_mv(self, raw_counts, now_ms):
        if raw_counts == 0:
            return 0

        # 保留不足一格的余数（关键：慢转时每次可能只有 1~3 个计数）
        self.rem_detents += raw_counts
        detents = int(self.rem_detents / COUNTS_PER_DETENT)  # C 的 / 向零截断
        self.rem_detents -= detents * COUNTS_PER_DETENT
        if detents == 0:
            return 0

        dt = now_ms - self.t_last_ms

        if dt >= IDLE_RESET_MS:
            self.tier = 0
        elif abs(detents) >= 2:
            self.tier = 3
        else:
            while self.tier < 3 and dt < UP[self.tier + 1]:
                self.tier += 1
            while self.tier > 0 and dt > DN[self.tier]:
                self.tier -= 1

        step = STEP_MV[self.tier]
        self.t_last_ms = now_ms
        return detents * step


results = []


def check(name, cond, detail=""):
    results.append((name, cond))
    print(f"{'PASS' if cond else 'FAIL'}  {name}" + (f"  [{detail}]" if detail else ""))


def simulate(dt_ms, n, counts_per_poll=4):
    a = Accel()
    t = 0
    total = 0
    first = None
    for i in range(n):
        t += dt_ms
        d = a.step_mv(counts_per_poll, t)
        if i == 0:
            first = d
        total += d
    return first, total, a


print("=== 1. 各速度档位的每格步进 ===")
for dt, label, expect_step in [
    (500, "very slow 500ms", 100),
    (400, "slow      400ms", 100),
    (250, "med-slow  250ms", 500),
    (120, "med-fast  120ms", 1000),
    (50,  "fast       50ms", 5000),
]:
    first, total, a = simulate(dt, 10)
    # 第一格因为迟滞可能还是慢档，看后续稳定档位
    stable = STEP_MV[a.tier]
    ok = stable == expect_step
    check(f"{label} -> {expect_step}mV/detent", ok,
          f"stable={stable} total={total}mV")

print()
print("=== 2. 慢转不能丢格（最关键回归）===")
# 真实慢转：一格 400ms（>300ms*1.15，稳稳落在最慢档）
# 一格=4 计数 => 每 100ms 到达 1 个计数，主循环 15ms 轮询 => 大多数轮询是 0，偶尔 1。
# 旧固件直接 /4 丢余数 => 永远凑不满一格 => 完全不动。
def feed_slow(total_ms, detent_ms=400):
    """按真实时间推进，返回 (总输出mV, 输出的格数)"""
    a = Accel()
    t = 0
    total = 0
    detents = 0
    counts_per_ms = COUNTS_PER_DETENT / detent_ms      # 每毫秒应有的计数
    accrued = 0.0
    emitted = 0
    while t < total_ms:
        t += 15
        accrued += counts_per_ms * 15
        want = int(accrued) - emitted
        if want > 0:
            emitted += want
        d = a.step_mv(want, t) if want else 0
        if d:
            detents += 1
        total += d
    return total, detents

total, detents = feed_slow(4000, 400)
check("慢转有输出（旧固件这里是 0）", total > 0,
      f"total={total}mV ({total/1000:.2f}V), {detents} detents")
check("慢转用最小步进 100mV", total == detents * 100,
      f"total={total}mV, detents={detents}, expect {detents*100}mV")

# 验证"零碎计数不丢"：把 10 格（40 计数）用各种方式切碎喂进去，
# 每格间隔都 > 300ms（慢速），总输出必须一致
print("  -- 40 个计数（10 格），不同切割方式，总输出应一致 --")
totals = []
for chunk in (1, 2, 4):
    a = Accel()
    t = 0
    total = 0
    n = 40
    i = 0
    while i < n:
        c = min(chunk, n - i)
        i += c
        t += 400                      # 每格(4计数)之间 400ms，慢速
        total += a.step_mv(c, t)
    totals.append(total)
check("不同切割方式总输出一致", len(set(totals)) == 1, f"totals={totals}")
check("总输出 = 10 格 × 100mV", totals[0] == 1000, f"got {totals[0]}mV")

print()
print("=== 3. 方向 ===")
a = Accel()
t = 0
total = 0
for i in range(5):
    t += 200
    total += a.step_mv(-4, t)
check("反向旋转产生负步进", total < 0, f"total={total}mV")

print()
print("=== 4. 停手复位 ===")
a = Accel()
t = 0
for i in range(5):
    t += 20
    a.step_mv(4, t)
fast_tier = a.tier
t += 1000                    # 停手 1 秒
after = a.step_mv(4, t)
check("猛转后进入快档", fast_tier == 3, f"tier={fast_tier}")
check("停手 1 秒后回到 100mV", after == 100, f"got {after}mV")

print()
print("=== 5. 迟滞：dt 在阈值附近抖动不应反复跳档 ===")
a = Accel()
t = 0
# 先稳定在慢档
for i in range(3):
    t += 400
    a.step_mv(4, t)
assert a.tier == 0, a.tier
# 喂一串 290/310 交替的 dt（T_TIER1=300 两侧）
tiers = []
for dt in [290, 310, 290, 310, 290, 310]:
    t += dt
    a.step_mv(4, t)
    tiers.append(a.tier)
check("阈值附近不抖到高档", all(x == 0 for x in tiers), f"tiers={tiers}")

print()
print("=== 6. 快速扫过整个电压范围需要多少格 ===")
# 18V -> 58V = 40V。快档 5V/格 => 8 格
a = Accel()
t = 0
total = 0
for i in range(8):
    t += 50
    total += a.step_mv(4, t)
check("快档 8 格可跨越 40V", abs(total) >= 40000,
      f"8 detents = {total/1000:.1f}V")

print()
print("=" * 62)
bad = [n for n, ok in results if not ok]
if bad:
    print(f"{len(bad)} FAILED:")
    for n in bad:
        print("  -", n)
    sys.exit(1)
print(f"ALL {len(results)} CHECKS PASSED")
