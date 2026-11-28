"""Independent verification of the PMBus math used in the firmware.

Run:  python tools/verify_math.py
Everything printed must match the datasheet / PMBus spec values.
"""
import math


def pec(data: bytes) -> int:
    """CRC-8 with poly x^8+x^2+x+1 (0x07), init 0, no reflection, no final xor."""
    crc = 0
    for b in data:
        crc ^= b
        for _ in range(8):
            if crc & 0x80:
                crc = ((crc << 1) ^ 0x07) & 0xFF
            else:
                crc = (crc << 1) & 0xFF
    return crc


def linear_decode(raw: int, exp: int) -> float:
    """PMBus linear format for *current/voltage-input/power/temp*:
    11-bit two's complement mantissa + 5-bit two's complement exponent."""
    m = raw & 0x07FF
    if m & 0x0400:
        m -= 0x0800
    return m * (2.0 ** exp)


def vout_decode(raw: int, exp: int) -> float:
    """PMBus linear format for *output voltage*: 16-bit signed mantissa."""
    v = raw & 0xFFFF
    if v & 0x8000:
        v -= 0x10000
    return v * (2.0 ** exp)


def vout_encode(volts: float, exp: int) -> int:
    return round(volts * (2.0 ** -exp))


def vout_mode_exp(mode: int) -> int:
    e = mode & 0x1F
    if e & 0x10:
        e -= 0x20
    return e


checks = []


def check(name, got, want):
    ok = got == want
    checks.append(ok)
    print(f"{'PASS' if ok else 'FAIL'}  {name}: got {got!r} want {want!r}")


# ---- 1. CRC-8/SMBus check value (the standard test vector) ----
check("CRC-8/SMBus of '123456789'", hex(pec(b"123456789")), "0xf4")

# ---- 2. Datasheet p.22 worked example: set output to 50.45 V ----
raw = vout_encode(50.45, -9)
check("50.45 V -> raw", raw, 25830)
check("50.45 V -> raw hex", hex(raw), "0x64e6")
check("50.45 V -> LSB,MSB order", (raw & 0xFF, raw >> 8), (0xE6, 0x64))

# ---- 3. VOUT_MODE exponent extraction ----
check("VOUT_MODE 0x17 exponent", vout_mode_exp(0x17), -9)

# ---- 4. Round-trip of the whole allowed range (FB2 = 18..58 V) ----
for v in (18.0, 24.0, 42.0, 48.0, 52.0, 53.0, 58.0):
    r = vout_encode(v, -9)
    back = vout_decode(r, -9)
    ok = abs(back - v) < 0.01
    checks.append(ok)
    print(f"{'PASS' if ok else 'FAIL'}  round-trip {v} V -> 0x{r:04X} -> {back:.4f} V")

# ---- 5. 16-bit signed handling for output voltage ----
# 0xE000 = 57344 -> as 16-bit signed = -8192 -> -8192 * 2^-9 = -16.0 V
check("0xE000 as 16-bit signed Vout", vout_decode(0xE000, -9), -8192 * 2 ** -9)

# ---- 6. Linear format negative mantissa (e.g. IOUT = -1.5 A) ----
# 11-bit two's complement: -1.5 = m * 2^exp; try exp=-4 -> m = -24
m = -24 & 0x7FF
check("linear decode m=-24 exp=-4", linear_decode(m, -4), -1.5)

# ---- 7. Exponent auto-detection sanity: a real-ish telemetry snapshot ----
# Suppose PSU reports Vout=52.0, and raw words for Iout/Vin/Pin/temp.
# Iout = 20 A. With exp=-4, m = 20 / 2^-4 = 320 -> 0x140
raw_iout = int(20 / 2 ** -4) & 0x7FF
check("Iout 20A with exp=-4", round(linear_decode(raw_iout, -4), 3), 20.0)

# Vin = 230 V, exp=-2 -> m = 920
raw_vin = int(230 / 2 ** -2) & 0x7FF
check("Vin 230V with exp=-2", round(linear_decode(raw_vin, -2), 3), 230.0)

# Pin = 1150 W, exp=1 -> m = 575
raw_pin = int(1150 / 2 ** 1) & 0x7FF
check("Pin 1150W with exp=1", round(linear_decode(raw_pin, 1), 3), 1150.0)

# temp = 45 C, exp=0 -> m = 45
raw_t = 45
check("Temp 45C with exp=0", round(linear_decode(raw_t, 0), 3), 45.0)

# ---- 8. Efficiency cross-check used by psu_try_calibrate_exponents ----
pout = 52.0 * 20.0
eff = pout / 1150.0
ok = 0.85 <= eff <= 1.05
checks.append(ok)
print(f"{'PASS' if ok else 'FAIL'}  efficiency cross-check: pout={pout}W "
      f"pin=1150W eff={eff:.3f} in [0.85,1.05]")

# ---- 9. Verify the *wrong* decoding is detectable (regression guard) ----
# If we wrongly used exp=0 for Iout, we'd read 320 A -> clearly rejected by range check.
bad = linear_decode(raw_iout, 0)
ok = not (0.5 <= bad <= 90.0)
checks.append(ok)
print(f"{'PASS' if ok else 'FAIL'}  wrong-exponent rejection: Iout@exp0={bad} outside "
      f"[0.5,90] -> rejected")

print()
print("=" * 60)
if all(checks):
    print(f"ALL {len(checks)} CHECKS PASSED")
else:
    print(f"{checks.count(False)} of {len(checks)} CHECKS FAILED")
    raise SystemExit(1)
