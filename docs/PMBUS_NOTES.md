# PMBus 实现笔记

改代码前必读。这里是踩过的坑与实现依据，正文引用的 datasheet 页码对应
OmniOn **CC3500AC52FB/FB2 Datasheet Rev 7.8**。

---

## 1. PEC 是强制的，而且读写的覆盖范围不一样

datasheet p.18：**"The rectifier will not respond to commands without the trailing PEC."**

- CRC-8，多项式 `x⁸+x²+x+1`（0x07），初值 0，不反射、无末尾异或
- **写**：`PEC = CRC(addr+W, cmd, data...)`
- **读**：`PEC = CRC(addr+W, cmd, addr+R, data...)` ← **读地址字节要算进去**

`pmbus_xfer()` 里两个方向是分开算的，改的时候别把读方向也按写方向算 —— 会全部校验失败。

---

## 2. 线性格式的指数**编码在数据字里**，不需要猜

这是本项目踩得最深的一个坑。PMBus Part II 线性格式：

```
bit15..11 = 5 位二补码指数 E
bit10.. 0 = 11 位二补码尾数 M
value = M × 2^E
```

**每个读数自带指数**，所以 datasheet 里查不到「Iout 的指数是几」——它不是固定值。

第一版写了个"按范围猜指数"的自校准（80~300V 取第一个候选），结果：

| 量 | 原始值 | 猜出来的 | **真实值** |
|---|---|---|---|
| Vin | `0xF9C2` | 112.5 V | **225 V**（中国市电） |
| Pin | `0x100C` | 3 W | **48 W** |

全都错得很离谱，而且看起来"还挺合理"，极难发现。改正后
`psu_linear_decode_auto()` 直接从数据字取指数，读数立刻全部合理。

**输出电压是唯一例外**：Vout 用 **16 位整型尾数**，指数固定由 `VOUT_MODE(0x20)` 给出。

| 量 | 尾数 | 指数 |
|---|---|---|
| **Vout**（0x21 / 0x8B） | **16 位有符号** | 固定 2⁻⁹（由 `VOUT_MODE 0x20` 给出） |
| Iout / Vin / Iin / Pin / Temp | **11 位有符号** | 内嵌在数据字 bit15..11 |

`VOUT_MODE` 读到 `0x17` → 低 5 位符号扩展后 = **-9**，所以 `raw = Vout × 512`。

datasheet p.22 的例子可直接验证：50.45V → 50.45 × 2⁹ = 25830 = 0x64E6 → 先发 E6 再发 64。
`main.c` 的 `boot_selftest()` 和 `tools/verify_math.py` 都验过。

> ⚠️ `dump` 命令必须区分这两类：早期版本对 VOUT 也按内置指数解，
> 显示出 `26688.000` 这种荒谬值。

---

## 3. 状态寄存器有三个坑

**坑一：Status-2 的 bit6 / bit0 不是故障位。**
`bit6 = OC[hiccup=1,latch=0]` 是**响应模式配置位，默认就是 1**；
`bit0 = Remote ON/OFF` 是**引脚电平**。早期实现把这两位当故障读，结果一上电就误报 FAULT。

**坑二：真正的故障位在 Alarm-3/2/1（0xD2），不在 Status-2。**
FAN_Fault / PRIMARY Fault / OT_Shutdown / OV_Shutdown 这些都在 Alarm 里。

**坑三：`Clear_Faults (0x03)` 会清掉所有状态，所以必须先读再清。**
`psu_clear_faults()` 里顺序是「先 `psu_read_status()` 并打日志 → 再发 0x03」，
反过来的话故障信息就永久丢了。

### 位定义速查

| 寄存器 | 位含义 |
|---|---|
| Status-2 (0xD1 b0) | b7 PEC Error / b6 OC模式(配置) / b5 Invalid_Instruction / b3 OR'ing Test Failed / b1 Data_out_of_range / b0 Remote ON/OFF(引脚) |
| Status-1 (0xD1 b1) | b7 OT模式(配置) / b6 OR'ing_Test_OK / b5 Internal_Fault / b4 Shutdown / b3 Service LED / b2 External_Fault / b0 Output ON |
| Alarm-3 (0xD2 b0) | b7 Interlock open / b6 Fuse fail / b5 PFC-DC comm / b4 DC-I2C comm / b3 AC monitor comm / b0 Or'ing fault |
| Alarm-2 (0xD2 b1) | b7 FAN_Fault / b6 No_Primary / b5 Primary_OT / b4 DC/DC_OT / b3 Vo<BUS / b2 Thermal sensor failed / b1 Stby_OOL / b0 Power_Delivery |
| Alarm-1 (0xD2 b2) | b7 POWER LIMIT / b6 PRIMARY Fault / b5 OT_Shutdown / b4 OT_Warning / b3 IN OVERCURRENT / b2 OV_Shutdown / b1 VOUT_OOL / b0 VIN_OOL |

---

## 4. 故障位是粘滞的，不能拿来判断"当前是否正常"

PMBus 的 `STATUS_*` / `ALARM_*` 寄存器**一旦置位就保持到 `clear_faults`**，
不是实时状态。所以只要历史上出过一次欠压/过流，屏幕就会永久报故障。

**实测踩过的坑**：输出 24.1V 完全正常，但寄存器是

```
78:08     → VIN UV Fault
79:2008   → VOUT_UV_WARNING
S1:95     → Shutdown + External_Fault
A1:01     → VIN_out_of_limits
```

屏幕就整条红底写 `SHUTDOWN`。发一次 `clear` 之后立刻全部归零
（`78:00 79:0000 S1:81`），证明那是**历史记录**而不是当前状态。

**修法**：`psu_running_normally()` 只根据**实测电压**判断是否在正常供电
（输出已开 + 电压在设定值 ±(5%+1V) 内 + 无过温），**不看**那些锁存位。

| 情况 | 屏幕显示 |
|---|---|
| 完全正常、无历史故障 | 绿竖条 + `SYSTEM OK` |
| 在正常供电，但有粘滞历史故障 | 黄竖条 + `OK (FAULT LATCHED - PRESS CLEAR)` |
| 真的有问题（电压对不上/过温/离线） | 整条红/黄填充 + 具体故障名 |

验证：`python tools/test_fault_logic.py`（13 项，含真实案例回放）。

---

## 5. ⚠️ 本板必须用 bit-bang，不能用 ESP-IDF 的 i2c_master 外设

这是**最关键的一条**。实测现象：

```
  ===== 硬件 I2C 外设 vs 软件 bit-bang =====
  空闲电平           SDA=1 SCL=1
  硬件外设扫描到     0 个
  软件 bit-bang 扫到 1 个（首个 0x48）
```

同样的两根引脚、同样的 4.7k 上拉、同样的电源，**硬件外设一个都扫不到，
bit-bang 立刻就能扫到**。说明电源/接线/上拉全都正常，是 `i2c_master`
在这块板子上发不出波形（怀疑 GPIO15/16 的 IO_MUX 路由或外设状态残留）。

所以固件默认 `s_bb_mode = true`，所有 PMBus 收发都走 GPIO 软件翻转。
用 CLI 的 `bb 0` 可以切回硬件外设做对照实验。

**速度完全不是问题**：bit-bang 固定 10kHz（半周期 50µs），一次 word 读写约 2~3ms；
而 datasheet 要求连续回读**不得快于 1 秒**，瓶颈根本不在总线上。

> ⚠️ 试过把半周期延时改成随 `speed` 自适应（25k/50kHz），结果通信变得不稳定 ——
> 因为 `bb_scl_release_wait()` 里已经有等待逻辑，再叠加可变延时会让 SCL 高低电平
> 比例漂移，从机偶尔认错位。已改回固定 50µs，稳定优先。

---

## 6. 时序约束（都已在代码里满足）

| 约束 | 出处 | 实现 |
|---|---|---|
| 连续回读 **不得快于 1 秒** | p.19 | `PSU_POLL_PERIOD_MS = 1010` |
| 从机 clock-stretch 最长 **25ms** | p.18 | `scl_wait_us = 30000`，IO 超时 120ms |
| 总线被拉低 **>35ms** 单元会主动掉线 | p.18 | `pmbus_bus_recover()` |
| 总线空闲 **>5s** 从机自复位（可能丢一条命令） | p.19 | 轮询间隔 1s，不会触发 |
| 改电压响应时间 **400~600ms** | p.2 | `PSU_VOUT_SETTLE_MS = 450` |
| 重启需 **OFF ≥2s** | p.14 | `psu_restart()` 等 2200ms |
| Alert# 后要等 **>2s** 再回读 | p.19 | 用 1s 轮询，配合 Clear_Faults |

---

## 7. 输出电流：只有"过流保护点"，没有恒流设定值

⚠️ 这台电源**没有 `Iout_command`**。命令总表里跟输出电流相关的只有三个寄存器：

| 命令 | 数据 | 作用 | 可调范围 | 出厂值 |
|---|---|---|---|---|
| `Iout_OC_fault_limit 0x46` | 2B | **过流关断点**（也是恒流区的电流值） | 0 ~ 68 A | 68 A |
| `Iout_OC_warn_limit 0x4A` | 2B | 过流告警点 | 0 ~ 67.3 A | 67.3 A |
| `Iout_OC_LV_fault_limit 0x48` | 2B | 过载时输出电压跌到多低才真关断 | 16 ~ 55 V | 16 V |

datasheet p.23：

> *"Iout_OC_fault_limit (0x46): Sets the value at which the rectifier will
> **shut down** at High Line. This level can be permanently changed and stored
> in non-volatile memory. **The Low Line level is not adjustable, it is set at
> 30A.**"*

p.24 说明了机理：

> *"The OC Fault limit sets **where current limit is set**. The rectifier
> actually shuts down below the LV fault limit setting."*

**所以它是"限流保护阈值"，不是"恒流源设定值"：**

- 负载电流超过 `0x46` 后，电源把输出电压**拉低**来限流（这就是所谓的 CC 区）；
- 电压继续跌到 `0x48` 以下，才真正**关断**（配合 `0x47` 的 hiccup/latch 响应）；
- 它不会"稳定输出 20A" —— 限流是保护行为，不是工作模式。

**三个必须知道的限制：**

1. **低线输入（100~120VAC）完全不可调**，固定 30A。只有高线（200~240VAC）才能调。
2. **电压越高可用电流越小**。p.4 的负载包络：`Io = 1.596*Vo + 0.275`（Vo<42V）。

   | 输出电压 | 52V | 53V | 54V | 56V | 58V |
   |---|---|---|---|---|---|
   | 最大电流 | 67.3A | 66A | 65A | 62.7A | 60.3A |

3. **写 `0x46` 是改保护点，不是改输出**。设成 10A 后接大负载会直接进限流/关断。

### 写入编码

`0x46` 同样是"指数内嵌"的线性格式，写的时候必须按**它自己当前的指数**编码回去：
先读一次拿到指数 `exp`，再算 `m = value / 2^exp`（11 位尾数，范围 0..0x7FF），
最后拼 `((exp & 0x1F) << 11) | (m & 0x7FF)`。见 `psu.c` 的 `write_linear()`。

实测：`ioc 20` → 回读 20.00A，`ioc 10` → 10.00A，`ioc 5` → 5.00A，
`ioc 68` → 68.00A，全部精确一致。

---

## 8. 上电不自动写 `VOUT_COMMAND`


datasheet p.13 / p.22：**一旦写过 0x21，Vprog 引脚的硬件设定就永久失效**
（直到 AC 断电）。所以固件默认「上电只读不写」，保持可预期行为 ——
屏幕显示的是电源真实设定值，只有按确认键才会写。

确需上电自动恢复的话，把 `settings.auto_on_boot` 置 true。

---

## 9. 电压的掉电记忆

**`Vout_command (0x21)` 不记忆，这是设计行为。**

datasheet p.18：

> *"Non-volatile memory is used to store configuration settings. **Not all
> settings programmed into the device are automatically saved** into this
> non-volatile memory. Only those specifically identified as capable of being
> stored can be saved."*

p.22：

> *"Digital programming of output voltage overrides the set point voltage
> configured by the Vprog signal pin as long as ac input power is applied
> continuously. ... **If ac input power is removed, the µController is reset to
> its default configuration, looking at the Vprog signal for output voltage
> control.**"*

所以写 24V 立刻生效，但 AC 断电再上电就回到 Vprog 引脚决定的默认值
（本机 Vprog 悬空 → 52V）。**不是故障，是规格。**

### 要记住必须显式发 `Store_user_code (0x17)`

p.22：*"Changes the user default setting of a single register."* 参数 = 要保存的命令码。

| 命令 | 作用 |
|---|---|
| `save` | 把当前电压存入电源 NVM（`0x17` + 数据 `0x21`） |
| `unsave` | 从用户默认值恢复（`0x18` + `0x21`） |
| `factory` | 恢复出厂全部参数（`0x12`，危险） |

菜单里也有 `SAVE DEFAULT` 项，可以不连电脑直接在屏幕上操作。

**验证方式（不依赖物理断电）**：存 24V → `set 52` → `unsave` →
实际输出回落到 24.0V，说明 `0x17` 确实写进去了。

⚠️ **`0x17` 是写电源内部 Flash，有擦写寿命**，所以固件做成**手动触发**，
没有做成"每次调电压就自动保存"。若改成停止调节 N 秒后自动存，
旋钮每转一格就写一次 Flash，会加速磨损 NVM。
另外"掉电回 52V"在很多场景下反而是安全行为 —— 避免上次设的 58V
意外加在下次接上的负载上。

---

## 10. 地址

`0100 A3 A2 A1 A0` → 0x40~0x4F。由 Unit_ID（A3A2）+ Rack_ID（A1A0）两个引脚的分压决定。
固件启动顺序：**NVS 记住的地址 → 全段扫描 → 扫到就记住**。

> 实测：Unit_ID 悬空时是 **0x4B**；短接 LGND 后变成 **0x48**（A1A0 从 `11` 变 `00`）。
> 固件会自动跟随，不用改代码。

---

## 11. 其他踩过的坑

**① 不要开 PSRAM。** 这块板子的 octal PSRAM 与默认配置不匹配，一旦
`CONFIG_SPIRAM=y` 就会在 `cpu_start` 阶段直接 `abort()` 反复重启：

```
E (209) octal_psram: PSRAM chip is not connected, or wrong PSRAM line mode
E cpu_start: Failed to init external RAM!
abort() was called at PC 0x42002a5f on core 0
```

本项目只用 ~350KB 内部 RAM，完全不需要 PSRAM。`sdkconfig.defaults` 里已注明。

**② 截屏时必须冻结渲染。** `shot` 命令要 20 秒把 230KB 帧缓冲从串口吐出去，
期间主循环每秒一次的遥测更新会触发全屏重绘、**改写正在传输的帧缓冲**，
存出来的图会出现文字重影。用 `ui_set_paused(true)` 冻结即可。

**③ 改 `settings_t` 结构体后必须提升 `SETTINGS_MAGIC`。** 否则 NVS 里
旧 blob 尺寸相同会被当成本次有效数据加载，字段全部错位（实测：`enc_invert`
默认 `false` 却显示 `REV`）。

**④ 抓串口日志不要用 PowerShell 的 `SerialPort`。** 它的 DTR/RTS 处理会把
ESP32 自动复位电路按在复位态（一个字节都读不到）；而 `Set-Content -Encoding UTF8`
会把 0x80-0xFF 重新编码，中文全变 `?`。用 `tools/psu.py`。

**⑤ PowerShell 控制台会用 GBK 重新解释 UTF-8 输出**，看起来像"设备吐乱码"，
其实是显示问题 —— 抓到的原始字节是 100% 可打印 ASCII。
设 `$env:PYTHONIOENCODING='utf-8'` 即可。
