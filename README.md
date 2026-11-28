# CC3500AC52FB2 数字电源控制器（ESP32-S3）

ESP32-S3 通过 **PMBus（SMBus/I²C）** 控制 OmniOn **CC3500AC52FB2** 整流器：
ST7789 屏幕显示电压/电流/功率/温度/状态，EC11 编码器调输出电压与限流保护点。

> 硬件沿用之前 ADAU1452 项目的板子：屏幕（GPIO9~14）、编码器（GPIO35/36/37）不变，
> 原来接 1452 的 I²C 两根线（GPIO15/16）现在接电源。

## 快速开始

```powershell
cd D:\AI\power\cc3500_ctrl
.\build.ps1 -Flash COM8          # 编译并烧录

# 串口自检（推荐用 psu.py，避开 PowerShell 的 GBK 乱码）
$env:PYTHONIOENCODING='utf-8'
python tools\psu.py hwtest       # I2C 电气自检
python tools\psu.py status       # 状态快照
python tools\psu.py "set 24"     # 设 24V
python tools\psu.py save         # 存入电源 NVM（掉电保持）
```

设备操作：**旋转**调电压（转快步进大）· **短按**确认 · **长按**进菜单。

---（ESP32-S3）

ESP32-S3 通过 **PMBus（SMBus/I²C）** 控制 OmniOn **CC3500AC52FB2** 整流器：
ST7789 屏幕显示电压/电流/功率/温度/状态，EC11 编码器调输出电压、开关主输出。

> 硬件沿用之前 ADAU1452 项目的板子：屏幕（GPIO9~14）、编码器（GPIO35/36/37）不变，
> 原来接 1452 的 I²C 两根线（GPIO15/16）现在接电源。

---

## 一、现状（已实测到哪一步）

**已经跑通，可以用了。** 实测记录（本机，GE-CP / CC3500AC52FB2 / SN 18CS38045977）：

| 项目 | 状态 |
|---|---|
| 固件编译 | ✅ 0 错误 0 警告，bin 0x57e60 字节（分区余量 83%） |
| 烧录启动 | ✅ 正常，NVS/屏幕/编码器/PMBus 全通过 |
| **I²C 通信** | ✅ **PEC 零错误、零 NACK**（tx/rx 数百次事务） |
| 设备识别 | ✅ `Mfr_ID=GE-CP`、`Mfr_Model=CC3500AC52FB2`、`SN=18CS38045977` |
| 地址 | ✅ 自动扫描并记住（Unit_ID 短接 LGND 后为 **0x48**；短接前是 0x4B。固件会自动跟随） |
| 遥测 | ✅ Vin=226V、Pin=48W、Vout 跟随设定、温度 28/31/31°C |
| **电压设定** | ✅ **18.01V ↔ 52.03V ↔ 58.02V 全程实测通过，回读一致** |
| **输出开关** | ✅ ON/OFF 实测有效（`78:40` = OUTPUT OFF，Vout 归零） |
| 清故障 | ✅ 先读状态再 Clear_Faults，CML 位成功清除 |
| PEC 算法 | ✅ 自检通过（CRC-8/SMBus 对 `"123456789"` = 0xF4） |
| 线性格式换算 | ✅ 20/20 项校验通过（含 datasheet p.22 的 50.45V → 0x64E6 范例） |
| 屏幕界面 | ✅ 已实现（大电压 + 遥测 + 菜单 + 详情页） |
| WiFi 网页 | 未做（按你的选择，`net.c` 只留了接口） |

> ⚠️ **本机必须用 bit-bang（软件 GPIO 翻转）跑 I²C**，不能用 ESP-IDF 的
> `i2c_master` 外设 —— 实测该外设在这块板子上完全扫不到设备（0 个），
> 而同样的引脚/上拉用 bit-bang 立刻就能扫到。详见第五节第 8 条。

---

## 界面截图

四个页面（实机帧缓冲直接导出，非拍照）：

| 主页面 | 菜单 |
|---|---|
| ![主页面](docs/01_main.png) | ![菜单](docs/02_menu.png) |

| 详情（寄存器） | 限流设置 |
|---|---|
| ![详情](docs/03_detail.png) | ![限流](docs/04_ilimit.png) |

> 截图由 `shot` 命令把帧缓冲以 PPM 从串口导出、再转 PNG 生成，
> 是**像素级 1:1** 的真实渲染（不是拍照，没有摩尔纹/反光/透视）。

---

## 二、接线

### 当前接法（已验证可用）

```
ESP32-S3 GPIO15  ──┬── 电源 SDA_0
                   └── 4.7kΩ ── 3.3V      ← 必须有
ESP32-S3 GPIO16  ──┬── 电源 SCL_0
                   └── 4.7kΩ ── 3.3V      ← 必须有
ESP32-S3 GND     ───── 电源 LGND           ← 不是 Vout(-)！
电源 Unit_ID     ───── LGND（短接）        ← 得到地址 0x48
电源 Protocol    ───── 悬空                ← 必须是 no-connect
```

### 为什么必须加上拉

电源 datasheet p.17 原文：

> **"The clock, data, and Alert# lines do not have any internal pull-up
> resistors inside the rectifier."**

ESP32 内部那点弱上拉（约 45kΩ）在 100kHz 下波形爬不起来。设备上的 `hwtest`
命令可以实测验证这一点（把引脚切成内部下拉，看能否被外部上拉抬起来）：

```
  ===== I2C 电气自检 =====
  空闲电平           SDA=1  SCL=1        OK
  外部上拉电阻       SDA=有  SCL=有
  主控拉低能力       SDA=OK  SCL=OK
  放开后回高         SDA=OK  SCL=OK
  扫描到设备数       1
```

> ⚠️ 「空闲电平 SDA=1 SCL=1」**不能**说明有外部上拉 —— 那是 ESP32 内部弱上拉
> 抬起来的。`hwtest` 特意切成内部下拉再读，才能分辨出真相。

- **接到 3.3V，不要接 5V。** 电源侧能承受 12V，但 ESP32 引脚只能到 3.3V。
- 4.7kΩ 是标准值，2.2kΩ 在更高频率下波形更陡。

### 引脚确认

| 引脚 | 要求 | 本机情况 |
|---|---|---|
| **Protocol** | **必须悬空**（no-connect） | ✅ 悬空 → Analog/PMBus 模式 |
| **Unit_ID** | **不能悬空**（datasheet: "requires a resistor or **short to LGND (not open)**"） | ✅ 短接 LGND → 地址 **0x48**（实测；短接前悬空时为 0x4B） |
| Rack_ID | 可悬空 | 悬空 |
| ON/OFF | 短接 LGND 或由命令控制 | 由命令控制 |
| Slot_ID | 需 ≤100k 到 Vout(-) 才出功率 | -EC/-ES 内部已接好 |

> 固件不依赖固定地址：启动时先试 NVS 记住的地址，不行就扫描 0x40~0x4F 全段，
> 扫到就自动记住。所以 Unit_ID 接成哪个档位都行，只要别悬空。

---

## 三、上电自检流程

用串口终端（COM8，115200）或 `tools/psu.py`：

```
hwtest          ← 先看电气是否正常：上拉/拉低/回高 全 OK + 扫到 1 个设备
bbtest          ← 对照硬件外设与 bit-bang（出现异常时最有用）
scan            ← 列出扫描结果和地址
status          ← 身份、电压电流温度、状态寄存器
dump            ← 全部寄存器原始值（自动解出内置指数）
```

`dump` 会直接显示每个读数的**内置指数和解码值**，一眼看出是否合理：

```
  READ_VIN(0x88)        raw=0xF9C2  内置指数=-1  ->  225.000
  READ_PIN(0x97)        raw=0x100C  内置指数=+2  ->  48.000
  TEMP_PFC(0x8D)        raw=0x001A  内置指数=+0  ->  26.000
```

设定与开关：

```
set 48.5        ← 设定输出电压（自动钳位 18~58V + 回读校验）
vout            ← 回读 VOUT_COMMAND 确认
on / off        ← 主输出开/关
clear           ← 先读状态再 Clear_Faults
restart         ← OFF 2.2s 再 ON
```

实测过的电压点：**18.01V / 20.33V / 48.52V / 52.03V / 58.02V**，全部与设定一致。

> ⚠️ `set` 之后电源需要 400~600ms 才稳定（datasheet 规定），
> 固件里已 `PSU_VOUT_SETTLE_MS = 450` 等待，但读数据显示有 1~2 秒滞后是正常的
> （遥测轮询受 datasheet「连续回读不得快于 1 秒」限制）。

---

## 四、屏幕与旋钮操作

| 操作 | 主页面 | 菜单页 |
|---|---|---|
| **旋转** | 调输出电压，数值开始闪烁（进入编辑） | 移动光标 / 编辑步进值 |
| **短按** | 确认写入（退出编辑） | 执行选中项 |
| **长按** | 进菜单（按住时有黄色进度条） | 返回主页面 |

### 旋钮加速（转得快步子大，转得慢步子小）

| 转动速度（相邻两格间隔） | 每格步进 |
|---|---|
| 慢（≥ 345 ms） | **0.1 V** — 微调 |
| 中慢（172 ~ 345 ms） | **0.5 V** |
| 中快（86 ~ 172 ms） | **1 V** |
| 猛转（< 86 ms） | **5 V** — 8 格扫完 18~58V |

屏幕右上角实时显示当前步进（`STEP 100 mV`），转快了它会跟着变大，能直观看到档位切换。

- **停手 600ms 后自动回到最慢档**：猛转到位再松手微调不会突然跳 5V。
- 档位边界带 ±15% 迟滞，不会在阈值附近反复跳档。
- **方向不对就在菜单里改**：`REVERSE KNOB` 一项可在 NORMAL/REV 之间切换，
  立刻生效并存 NVS，不用重烧固件。默认已设成反转（本机顺时针是"减"，与直觉相反）。

主页面显示：

```
┌────────────────────────────────────┐
│ CC3500AC52FB2            0x40 ON   │  ← 地址 + 状态
│                                    │
│            52.00 V                 │  ← 设定电压（大字，编辑时闪烁，青色→黄色）
│                                    │
│ VOUT    IOUT    POUT    TEMP       │
│ 52.14V  20.31A  1060W    38.2C     │  ← 实时遥测
│                                    │
│ LOAD    MAIN    PG#     OTW        │
│  29.9%  ON      GOOD    OK         │
│                                    │
│ VIN(AC)  IIN    PIN     EFF        │
│   230V  4.72A   1075W    98%       │
│                                    │
│ PFC 38  PRI 41  SEC 38             │
│ ST 78:00 79:0000  S1:01 S2:41      │
│ OK                                 │  ← 故障文字
└────────────────────────────────────┘
```

菜单项（8 项，行距自动收紧到 24px）：

| 项 | 右侧显示 | 说明 |
|---|---|---|
| `OUTPUT` | ON / OFF | 开关主输出 |
| `ILIMIT` | 当前 68.0A | **进限流设置子页**（见第五节第 6 章） |
| `CLEAR FAULT` | > | 先读状态再 Clear_Faults |
| `RESTART` | > | 关 2.2s 再开 |
| `SAVE DEFAULT` | > | 把当前**电压**存入电源 NVM |
| `REVERSE KNOB` | REV / NORM | 编码器方向反转 |
| `DETAIL` | > | 寄存器详情页 |
| `BACK` | | 返回主页面 |

---

## 五、关键实现说明（改代码前必读）

### 1. PEC 是强制的，而且读写的覆盖范围不一样

datasheet p.18：**"The rectifier will not respond to commands without the trailing PEC."**

- CRC-8，多项式 `x⁸+x²+x+1`（0x07），初值 0，不反射、无末尾异或
- **写**：`PEC = CRC(addr+W, cmd, data...)`
- **读**：`PEC = CRC(addr+W, cmd, addr+R, data...)` ← **读地址字节要算进去**

`pmbus_xfer()` 里两个方向是分开算的，改的时候别把读方向也按写方向算 —— 会全部校验失败。

### 2. 输出电压的线性格式跟别的量不一样

| 量 | 尾数 | 指数 |
|---|---|---|
| **Vout**（0x21 / 0x8B） | **16 位有符号** | 固定 2⁻⁹（由 `VOUT_MODE 0x20` 给出） |
| Iout / Vin / Iin / Pin / Temp | **11 位有符号** | 由各命令自己的配置决定 |

`VOUT_MODE` 读到 `0x17` → 低 5 位 `0x17 & 0x1F = 0x17`，符号扩展后 = **-9**。
所以 `raw = Vout × 512`。

datasheet p.22 的例子可以直接验证：50.45V → 50.45 × 2⁹ = 25830 = 0x64E6 → 先发 E6 再发 64。
`main.c` 的 `boot_selftest()` 和 `tools/verify_math.py` 都验过。

### 3. 线性格式的指数**编码在数据字里**，不需要猜

这是本项目踩得最深的一个坑。PMBus Part II 线性格式：

```
bit15..11 = 5 位二补码指数 E
bit10.. 0 = 11 位二补码尾数 M
value = M × 2^E
```

**每个读数自带指数**，所以 datasheet 里查不到「Iout 的指数是几」——它不是固定值。

第一版我写了个"按范围猜指数"的自校准（80~300V 取第一个候选），结果：

| 量 | 原始值 | 猜出来的 | **真实值** |
|---|---|---|---|
| Vin | `0xF9C2` | 112.5 V | **225 V**（中国市电） |
| Pin | `0x100C` | 3 W | **48 W** |

全都错得很离谱，而且看起来"还挺合理"，极难发现。改正后
`psu_linear_decode_auto()` 直接从数据字取指数，读数立刻全部合理。

**输出电压是唯一例外**：Vout 用 16 位整型尾数，指数固定由 `VOUT_MODE(0x20)` 给出
（本机读到 `0x17` → 指数 -9，即 `raw = Vout × 512`）。

datasheet p.22 的例子可直接验证：50.45V → 50.45 × 2⁹ = 25830 = 0x64E6 → 先发 E6 再发 64。

### 4. 状态寄存器有三个坑

**坑一：Status-2 的 bit6 / bit0 不是故障位。**
`bit6 = OC[hiccup=1,latch=0]` 是**响应模式配置位，默认就是 1**；
`bit0 = Remote ON/OFF` 是**引脚电平**。早期实现把这两位当故障读，结果一上电就误报 FAULT。

**坑二：真正的故障位在 Alarm-3/2/1（0xD2），不在 Status-2。**
FAN_Fault / PRIMARY Fault / OT_Shutdown / OV_Shutdown 这些都在 Alarm 里。

**坑三：`Clear_Faults (0x03)` 会清掉所有状态，所以必须先读再清。**
`psu_clear_faults()` 里顺序是「先 `psu_read_status()` 并打日志 → 再发 0x03」，
反过来的话故障信息就永久丢了。

### 5. 时序约束（都已在代码里满足）

| 约束 | 出处 | 实现 |
|---|---|---|
| 连续回读 **不得快于 1 秒** | p.19 | `PSU_POLL_PERIOD_MS = 1010` |
| 从机 clock-stretch 最长 **25ms** | p.18 | `scl_wait_us = 30000`，IO 超时 120ms |
| 总线被拉低 **>35ms** 单元会主动掉线 | p.18 | `pmbus_bus_recover()` |
| 总线空闲 **>5s** 从机自复位（可能丢一条命令） | p.19 | 轮询间隔 1s，不会触发 |
| 改电压响应时间 **400~600ms** | p.2 | `PSU_VOUT_SETTLE_MS = 450` |
| 重启需 **OFF ≥2s** | p.14 | `psu_restart()` 等 2200ms |
| Alert# 后要等 **>2s** 再回读 | p.19 | 用 1s 轮询，配合 Clear_Faults |

### 6. 输出电流：只有"过流保护点"，没有恒流设定值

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
- 它不会"稳定输出 20A"——限流是保护行为，不是工作模式。

**三个必须知道的限制：**

1. **低线输入（100~120VAC）完全不可调**，固定 30A。只有高线（200~240VAC）才能调。
2. **电压越高可用电流越小**。p.4 的负载包络：`Io = 1.596*Vo + 0.275`（Vo<42V）。

   | 输出电压 | 52V | 53V | 54V | 56V | 58V |
   |---|---|---|---|---|---|
   | 最大电流 | 67.3A | 66A | 65A | 62.7A | 60.3A |

3. **写 `0x46` 是改保护点，不是改输出**。设成 10A 后接大负载会直接进限流/关断。

实测（本机）：`ioc 20` → 回读 20.00A，`ioc 10` → 10.00A，`ioc 68` → 68.00A，全部精确一致。

#### 屏幕上操作

菜单 → **`ILIMIT`** 进入限流子页（菜单行右侧直接显示当前值，如 `68.0A`）：

```
SET LIMIT
        68.0 A          ← 大字号，旋转调整（0.1A/格，不加速）
PSU 0x46 NOW   STEP
   68.0        0.1 A     ← 左边是电源寄存器当前实际值，右边是步进

[>] EDIT VALUE           ← 选中：旋转调值
    SAVE TO PSU NVM  NVM ← 选中后短按 = 写入 0x46 + 存入 NVM
    BACK
```

- **旋转**：调限流值（0.1A/格，**不加速**——保护值要精确，转快就跳会调不准）
- **短按**（在 EDIT VALUE 上）：把值下发到电源 `0x46`，**不写 Flash**
- **短按**（在 SAVE TO PSU NVM 上）：先下发再 `0x17` 存入电源 NVM
- **长按**：返回菜单；未下发的修改丢弃

调整过但还没下发的值，标题会显示 `SET LIMIT * UNAPPLIED` 并反显闪烁，
不会让你误以为已经生效。

#### 串口命令

```
ioc          ← 读 0x46 / 0x4A 当前值
ioc 20       ← 把过流关断点设为 20A（只写寄存器，不写 NVM）
iow 15       ← 把过流告警点设为 15A
saveioc      ← 把当前过流点存入电源 NVM（0x17 参数=0x46）
```

### 7. 故障位是粘滞的，不能直接拿来判断"当前是否正常"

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
故障横幅因此分三种：

| 情况 | 显示 |
|---|---|
| 完全正常、无历史故障 | 绿竖条 + `SYSTEM OK` |
| **在正常供电，但有粘滞历史故障** | 黄竖条 + `OK (FAULT LATCHED - PRESS CLEAR)` |
| 真的有问题（电压对不上/过温/离线） | 整条红/黄填充 + 具体故障名 |

验证：`python tools\test_fault_logic.py`（13 项，含真实案例回放）。

### 8. ⚠️ 本板必须用 bit-bang，不能用 ESP-IDF 的 i2c_master 外设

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

### 9. 上电不自动写 `VOUT_COMMAND`

datasheet p.13 / p.22 明确：**一旦写过 0x21，Vprog 引脚的硬件设定就永久失效**
（直到 AC 断电）。所以固件默认「上电只读不写」，保持可预期行为 ——
屏幕显示的是电源真实设定值，只有你按确认键才会写。

确需上电自动恢复的话，把 `settings.auto_on_boot` 置 true。

### 10. 电压的掉电记忆（重点）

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

#### 要记住必须显式发 `Store_user_code (0x17)`

p.22：*"Changes the user default setting of a single register."* 参数 = 要保存的命令码。

| 命令 | 作用 |
|---|---|
| `save` | 把当前电压存入电源 NVM（`0x17` + 数据 `0x21`） |
| `unsave` | 从用户默认值恢复（`0x18` + `0x21`） |
| `factory` | 恢复出厂全部参数（`0x12`，危险） |

菜单里也有 **`SAVE DEFAULT`** 项，可以不连电脑直接在屏幕上操作。

**验证方式（不依赖物理断电）**：存 24V → `set 52` → `unsave` →
实际输出回落到 24.0V，说明 `0x17` 确实写进去了。
（已实测通过，随后用户实际断电重启也确认保持住了。）

⚠️ **`0x17` 是写电源内部 Flash，有擦写寿命**，所以固件做成**手动触发**，
没有做成"每次调电压就自动保存"。若改成停止调节 N 秒后自动存，
旋钮每转一格就写一次 Flash，会加速磨损 NVM。
另外"掉电回 52V"在很多场景下反而是安全行为——避免上次设的 58V
意外加在下次接上的负载上。

### 11. 地址

`0100 A3 A2 A1 A0` → 0x40~0x4F。由 Unit_ID（A3A2）+ Rack_ID（A1A0）两个引脚的分压决定。
固件启动顺序：**NVS 记住的地址 → 全段扫描 → 扫到就记住**。

> 实测：Unit_ID 悬空时是 **0x4B**；短接 LGND 后变成 **0x48**（A1A0 从 `11` 变 `00`）。
> 固件会自动跟随，不用改代码。

---

## 六、代码结构

```
cc3500_ctrl/
├── main/
│   ├── main.c        主循环：编码器状态机 / 上电流程 / 页面切换
│   ├── pmbus.c/.h    PMBus 底层：PEC、bit-bang 收发、扫描、电气自检
│   ├── psu.c/.h      业务层：命令封装、遥测、安全钳位、故障解析
│   ├── ui.c/.h       320×240 界面：主页 / 菜单 / 详情，内容签名去重刷新
│   ├── ec11.c/.h     编码器：正交解码 + 短按/长按状态机
│   ├── st7789.c/.h   ST7789 驱动（沿用 ECA 项目）
│   ├── settings.c/.h NVS 持久化
│   ├── cli.c/.h      串口命令行
│   ├── logbuf.c/.h   日志环形缓冲
│   ├── net.c/.h      网络占位（以后接网页）
│   └── font5x7.h     完整 ASCII 5×7 字库
├── tools/                  # 上位机辅助脚本（Python）
│   ├── psu.py             串口命令工具（推荐，避开 PowerShell 编码问题）
│   ├── shot.py            屏幕截图（抓帧缓冲 → PNG）
│   ├── dsh_mon.py         原始串口日志抓取
│   ├── verify_math.py     PMBus 数学独立验证（20 项）
│   ├── test_accel.py      编码器加速逻辑验证（14 项）
│   └── test_fault_logic.py 故障判定逻辑验证（13 项）
├── docs/                   # 文档与截图
│   ├── 01_main.png        主页面截图
│   ├── 02_menu.png        菜单截图
│   ├── 03_detail.png      详情页截图
│   ├── 04_ilimit.png      限流页截图
│   └── （datasheet 全文未包含，版权归 OmniOn Power）
├── build.ps1              一键构建/烧录
├── partitions.csv
├── sdkconfig.defaults
├── .gitignore
└── README.md              本文档
```

### 构建

```powershell
cd D:\AI\power\cc3500_ctrl
.\build.ps1                 # 编译
.\build.ps1 -Flash COM8     # 编译并烧录
.\build.ps1 -Flash COM8 -Menu   # 编译、烧录并监视
```

`build.ps1` 会自动加载 ESP-IDF 5.5.2 环境（`IDF_TOOLS_PATH=d:\ESP32\ESPIDFtools`）。

### ⚠️ 已踩过的坑

**① 不要开 PSRAM。** 这块板子的 octal PSRAM 与默认配置不匹配，一旦
`CONFIG_SPIRAM=y` 就会在 `cpu_start` 阶段直接 `abort()` 反复重启：

```
E (209) octal_psram: PSRAM chip is not connected, or wrong PSRAM line mode
E cpu_start: Failed to init external RAM!
abort() was called at PC 0x42002a5f on core 0
```

本项目只用 ~350KB 内部 RAM，完全不需要 PSRAM。`sdkconfig.defaults` 里已注明。

**② 抓串口日志不要用 PowerShell 的 `SerialPort` + `Set-Content -Encoding UTF8`。**
两个问题：一是它的 DTR/RTS 处理会意外把 ESP32 自动复位电路按在复位态（一个字节都读不到），
二是 `Set-Content -Encoding UTF8` 会把 0x80-0xFF 重新编码，中文日志全变成 `?`。

**③ PowerShell 控制台会用 GBK 重新解释 UTF-8 输出**，看起来像"设备吐乱码"，
其实是显示问题 —— 抓到的原始字节是 100% 可打印 ASCII。用 `tools/psu.py` 或
设 `$env:PYTHONIOENCODING='utf-8'` 即可。

```powershell
$env:PYTHONIOENCODING='utf-8'
python tools\psu.py status
python tools\psu.py hwtest
```

---

## 七、命令行命令表

| 命令 | 作用 |
|---|---|
| `help` | 命令列表 |
| `hwtest` | **I2C 电气自检（排查接线首选）**：上拉/拉低/回高/扫描 |
| `scan` | 扫描 0x40~0x4F + 总线电平诊断 |
| `status` | 状态快照（电压/电流/功率/温度/状态寄存器） |
| `stats` | I²C 统计（tx/rx/PEC 错误/NACK/耗时） |
| `pec` | PEC 算法自检 |
| `dump` | 全部寄存器原始值 + 指数试探解码 |
| `reconnect` | 重新探测电源 |
| `poll` | 立刻做一次遥测 |
| `set <V>` | 设定输出电压（如 `set 48.5`） |
| `vout` | 回读 `VOUT_COMMAND(0x21)` |
| `on` / `off` | 主输出开/关 |
| `restart` | OFF 2.2s 再 ON |
| `clear` | 先读状态再 `Clear_Faults` |
| `cal` | 指数自校准（需带载 >150W） |
| `exp <i> <v> <p> <t>` | 手动指定指数 |
| `speed <hz>` | 改 I²C 速率 |
| `pullup <0\|1>` | 内部弱上拉开关 |
| `addr <0xNN>` | 强制指定地址 |
| `step <mV>` | 编码器每格步进 |
| `ioc [<A>]` | 读/写输出过流保护点 `0x46`（0~68A，仅高线） |
| `iow [<A>]` | 读/写过流告警点 `0x4A` |
| `saveioc` | 把过流保护点存入电源 NVM |
| `save` | 把当前**电压**存入电源 NVM（掉电保持） |
| `unsave` | 从用户默认值恢复电压 |
| `factory` | 恢复电源出厂设置（危险） |
| `shot` | 导出屏幕截图（PPM，约 230KB / 20 秒） |
| `page <0-3>` | 强制切页（调试用：0=主页 1=菜单 2=详情 3=限流） |

---

## 八、验证状态与剩余项

### 已验证（实机）

| 项目 | 结果 |
|---|---|
| 编译 | 0 错误 0 警告，bin `0x598c0` 字节（分区余量 83%） |
| I²C 通信 | bit-bang，PEC 零错误、零 NACK（数百次事务） |
| 设备识别 | `GE-CP` / `CC3500AC52FB2` / SN `18CS38045977`，地址自动扫描为 `0x48` |
| 电压设定 | 18.01 / 20.33 / 24.01 / 48.52 / 52.03 / 58.02 V 全部与设定一致 |
| 输出开关 | ON/OFF 有效（`78:40` = OUTPUT OFF，Vout 归零） |
| 掉电记忆 | `save` 后用户实测断电重启，24V 保持 ✅ |
| 过流保护点 | `ioc 20/10/5/15/68` 写入后回读全部精确一致 |
| 清故障 | 先读后清，粘滞位成功归零 |
| 旋钮加速 | 逻辑经 14 项单元测试验证（未做手感实调） |
| 屏幕 | 四页布局经帧缓冲截图逐像素验证 |

单元测试（`python tools\xxx.py`）：`verify_math` 20 项、`test_accel` 14 项、
`test_fault_logic` 13 项 —— **全部通过**。

### 尚未验证（需要外部条件）

1. **限流真实行为**：只验证了 `0x46` 写入与回读，**没有带载验证**"超过阈值真的
   拉低电压"。需要能到几百瓦的负载（电子负载或大功率电阻）。建议设一个较低值
   （如 5A）再加负载，观察电压是否被拉下来。
2. **Iout / 效率读数**：现在空载 `Iout=0`，电流量程与 `EFF` 未经真实负载校核。
3. **旋钮加速手感**：阈值是按常见 20 定位编码器设的（0.1/0.5/1/5V），
   实际转一下若觉得档位切换不跟手，改 `accel.c` 里的 `B1/B2/B3` 与 `STEP_MV[]`。

### 可选扩展

- **WiFi 网页控制**：`net.c` 里 `net_init/net_tick/net_ready` 三个接口已留好，
  业务层 `psu.c` 完全不用改，直接调 `psu_set_vout_mv()` /
  `psu_output_on_off()` / `psu_set_oc_fault_limit()` 即可。
- **Protocol 引脚**：以后若出现"突然完全不通"，先查这个引脚是否被误接了电阻
  （接 1k~5k 会进 RS485 模式，PMBus 完全不响应）。

### 自检命令速查

```powershell
# 抓串口（推荐用这个包装，避免 PowerShell 控制台的 GBK 乱码）
python tools\psu.py hwtest      # 电气自检：上拉/拉低/扫描
python tools\psu.py status      # 状态快照
python tools\psu.py bbtest      # 硬件外设 vs bit-bang 对照
python tools\psu.py dump        # 全部寄存器原始值 + 自动指数解码
python tools\psu.py "set 48.5"  # 设电压
python tools\psu.py on          # 开输出
```

> ⚠️ 不要用 PowerShell 的 `System.IO.Ports.SerialPort` 抓日志：
> 它的 DTR/RTS 处理会把 ESP32 自动复位电路按在复位态（一个字节都读不到），
> 而且 `Set-Content -Encoding UTF8` 会把 0x80-0xFF 重新编码，中文全变 `?`。

---

## 许可 / 致谢

本项目基于 **MIT License** 开源 —— 可自由使用、修改、分发与商用，只需保留版权声明。
完整条款见 [`LICENSE`](LICENSE)。

> **Copyright (c) 2026 MiX1024**

屏幕驱动（`st7789.c/.h`）与编码器/日志缓冲沿用之前的
[ADAU1452 ESP32 控制器](https://github.com/MiX1024/adau1452-esp32-controller) 项目（MIT）。

PMBus 实现依据 OmniOn **CC3500AC52FB/FB2 Datasheet Rev 7.8** 与 PMBus 1.2 规范独立编写。

> ⚠️ 本仓库**不包含** OmniOn 的 datasheet 原文或其全文提取。datasheet 版权归
> OmniOn Power Inc. 所有，请从官方渠道获取：OmniOn Power CC3500AC52FB/FB2 Datasheet。
> 本文档中引用的页码与原文均用于说明实现依据。
