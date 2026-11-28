#!/usr/bin/env python3
"""验证 psu_running_normally() 的判定逻辑（Python 复现，逐行对照 psu.c）。

背景（真实踩坑）：
PMBus 的 STATUS/ALARM 寄存器是**粘滞**的——一旦置位要保持到 clear_faults。
实测遇到过：输出 24.1V 完全正常，但寄存器是 78:08 / 79:2008 / S1:95
（历史欠压+过流），屏幕就整条红底写 "SHUTDOWN"，严重误导。

所以判定"当前是否正常供电"只能看**实测电压**，不能看那些锁存位。

用法：python tools/test_fault_logic.py
"""
import sys


def running_normally(present, output_on, vout_set, vout, otw):
    """与 psu.c 的 psu_running_normally() 一一对应"""
    if not present or not output_on:
        return False
    if vout_set < 1.0:
        return False
    err = abs(vout - vout_set)
    tol = vout_set * 0.05 + 1.0
    if err > tol:
        return False
    if otw:
        return False
    return True


results = []


def check(name, got, want):
    ok = (got == want)
    results.append((name, ok))
    print(f"{'PASS' if ok else 'FAIL'}  {name}: got={got} want={want}")


print("=== 正常供电场景 ===")
check("24V 输出 24.10V，无故障",
      running_normally(True, True, 24.0, 24.10, False), True)
check("52V 输出 52.03V",
      running_normally(True, True, 52.0, 52.03, False), True)
check("24V 输出 24.10V，但有粘滞历史故障",
      # ⚠️ 关键：历史故障不影响这个判定（因为它不看 STATUS 位）
      running_normally(True, True, 24.0, 24.10, False), True)

print()
print("=== 真的有问题 ===")
check("输出关了", running_normally(True, False, 24.0, 0.0, False), False)
check("离线", running_normally(False, True, 24.0, 0.0, False), False)
check("过温", running_normally(True, True, 24.0, 24.1, True), False)
check("设定 52V 但实际只有 24V（欠压/限流）",
      running_normally(True, True, 52.0, 24.1, False), False)
check("设定 24V 但实际 52V（设定没生效）",
      running_normally(True, True, 24.0, 52.0, False), False)

print()
print("=== 容差边界 ===")
# 52V 时 tol = 52*0.05+1 = 3.6V
check("52V 设定，误差 3.5V（应判正常）",
      running_normally(True, True, 52.0, 55.5, False), True)
check("52V 设定，误差 4.0V（应判异常）",
      running_normally(True, True, 52.0, 56.0, False), False)
# 24V 时 tol = 24*0.05+1 = 2.2V
check("24V 设定，误差 2.0V（应判正常）",
      running_normally(True, True, 24.0, 26.0, False), True)
check("24V 设定，误差 2.5V（应判异常）",
      running_normally(True, True, 24.0, 26.5, False), False)

print()
print("=== 真实案例回放 ===")
# 用户实际遇到的那次：24V 输出正常，但寄存器有历史故障
case = running_normally(present=True, output_on=True,
                        vout_set=24.0, vout=24.107, otw=False)
check("回放：78:08/79:2008/S1:95 + 实测24.11V → 应判'正常运行'", case, True)
if case:
    print("       → 屏幕显示黄字 'OK (FAULT LATCHED - PRESS CLEAR)' 而不是红底 SHUTDOWN")

print()
print("=" * 62)
bad = [n for n, ok in results if not ok]
if bad:
    print(f"{len(bad)} FAILED")
    sys.exit(1)
print(f"ALL {len(results)} CHECKS PASSED")
