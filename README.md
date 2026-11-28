# CC3500AC52FB2 数字电源控制器（ESP32-S3）

ESP32-S3 通过 **PMBus（SMBus/I²C）** 控制 OmniOn **CC3500AC52FB2** 整流器：
ST7789 屏幕显示电压/电流/功率/温度，EC11 编码器调输出电压与限流保护点。

硬件沿用之前 ADAU1452 项目的板子 —— 屏幕（GPIO9~14）、编码器（GPIO35/36/37）不变，
原来接 1452 的 I²C 两根线（GPIO15/16）现在接电源。

![主页面](docs/01_main.png)

---

## 快速开始

```powershell
.\build.ps1 -Flash COM8        # 编译并烧录

$env:PYTHONIOENCODING='utf-8'  # 避免 PowerShell 控制台 GBK 乱码
python tools\psu.py hwtest     # I²C 电气自检
python tools\psu.py status     # 状态快照
python tools\psu.py "set 24"   # 设 24V
python tools\psu.py save       # 存入电源 NVM（掉电保持）
```

设备操作：**旋转**调电压（转快步进大）· **短按**确认 · **长按**进菜单。

---

## 接线

```
ESP32-S3 GPIO15  ──┬── 电源 SDA_0
                   └── 4.7kΩ ── 3.3V      ← 必须有
ESP32-S3 GPIO16  ──┬── 电源 SCL_0
                   └── 4.7kΩ ── 3.3V      ← 必须有
ESP32-S3 GND     ───── 电源 LGND           ← 不是 Vout(-)
电源 Unit_ID     ───── LGND（短接）        ← 得到地址 0x48
电源 Protocol    ───── 悬空                ← 必须是 no-connect
```

三个容易踩的点：

- **上拉到 3.3V，不要 5V**（ESP32 引脚只能到 3.3V）。电源内部无上拉，必须外接。
- **`Protocol` 必须悬空** —— 接 1k~5k 会进 RS485 模式，PMBus 完全不响应。
- **`Unit_ID` 不能悬空** —— 悬空 = Invalid 地址；短接 LGND 得 `0x48`。

固件不依赖固定地址：启动时先试 NVS 记住的地址，不行就扫 `0x40~0x4F` 全段并记住。

---

## 界面

| 菜单 | 详情（寄存器） | 限流设置 |
|---|---|---|
| ![菜单](docs/02_menu.png) | ![详情](docs/03_detail.png) | ![限流](docs/04_ilimit.png) |

截图由 `shot` 命令把帧缓冲以 PPM 从串口导出再转 PNG，是**像素级 1:1** 的真实渲染。

### 旋钮加速

| 转动速度（相邻两格间隔） | 每格步进 |
|---|---|
| 慢（≥ 345 ms） | 0.1 V |
| 中慢（172 ~ 345 ms） | 0.5 V |
| 中快（86 ~ 172 ms） | 1 V |
| 猛转（< 86 ms） | 5 V（8 格扫完 18~58V） |

停手 600ms 自动回最慢档；边界带 ±15% 迟滞。屏幕右上角实时显示当前步进。
方向反了在菜单 `REVERSE KNOB` 里切换，立即生效并存 NVS。

### 限流设置

菜单 `ILIMIT` 进入。旋转调值（0.1A/格，**不加速**），短按下发到电源，
选 `SAVE TO PSU NVM` 才写 Flash。

> ⚠️ 这台电源**没有恒流设定值**，只有过流保护点（`0x46`，0~68A）。
> 超过阈值后电源拉低电压限流，不是"稳定输出 N A"。低线输入固定 30A 不可调。

---

## 验证状态

实测（GE-CP / CC3500AC52FB2 / SN 18CS38045977）：

| 项目 | 结果 |
|---|---|
| 编译 | 0 错误 0 警告，分区余量 83% |
| I²C | bit-bang，PEC 零错误、零 NACK |
| 电压 | 18.01 / 24.01 / 48.52 / 52.03 / 58.02 V 全部与设定一致 |
| 输出开关 | ON/OFF 有效 |
| 掉电记忆 | `save` 后断电重启，24V 保持 |
| 过流保护点 | `ioc` 写入后回读精确一致 |
| 单元测试 | 3 套共 47 项全过（`tools/verify_math.py` / `test_accel.py` / `test_fault_logic.py`） |

**尚未验证**（需要外部条件）：

1. **限流真实行为** —— 只验证了寄存器写入，没带载验证"超阈值真的拉低电压"。
   需要几百瓦负载，建议设 5A 再加负载观察。
2. **Iout / 效率读数** —— 空载 `Iout=0`，未做真实负载校核。
3. **旋钮加速手感** —— 阈值按常见 20 定位编码器设定，不跟手就改
   `accel.c` 的 `B1/B2/B3` 与 `STEP_MV[]`。

---

## 文件结构

```
main/
  main.c        主循环：编码器状态机 / 上电流程 / 页面切换
  pmbus.c/.h    PMBus 底层：PEC、bit-bang 收发、扫描、电气自检
  psu.c/.h      业务层：命令封装、遥测、安全钳位、故障解析
  ui.c/.h       320×240 界面：主页 / 菜单 / 详情 / 限流
  accel.c/.h    编码器加速（档位 + 迟滞）
  ec11.c/.h     编码器正交解码 + 短按/长按
  st7789.c/.h   ST7789 驱动
  settings.c/.h NVS 持久化
  cli.c/.h      串口命令行
  logbuf.c/.h   日志环形缓冲
  net.c/.h      网络占位（以后接网页）
tools/
  psu.py        串口命令工具
  shot.py       屏幕截图
  verify_math.py / test_accel.py / test_fault_logic.py   单元测试
docs/
  PMBUS_NOTES.md       实现细节与踩坑记录（改代码前必读）
  01~04_*.png          界面截图
```

构建：`.\build.ps1`（需 ESP-IDF 5.5.2，脚本内已配好路径）。

---

## 命令速查

| | |
|---|---|
| `hwtest` / `bbtest` / `scan` | 电气自检 / 硬件外设对照 / 扫描地址 |
| `status` / `dump` / `stats` | 状态 / 全部寄存器原始值 / I²C 统计 |
| `set <V>` / `vout` / `on` / `off` | 电压与输出控制 |
| `ioc [<A>]` / `iow [<A>]` | 过流关断点 / 告警点 |
| `save` / `saveioc` / `unsave` / `factory` | 存入电源 NVM / 恢复 |
| `clear` / `restart` | 清故障 / 关 2.2s 再开 |
| `shot` / `page <0-3>` | 截屏 / 强制切页（调试） |

完整列表见串口 `help`。

---

## 许可

MIT License，见 [`LICENSE`](LICENSE)。Copyright (c) 2026 MiX1024

屏幕驱动与编码器/日志缓冲沿用
[ADAU1452 ESP32 控制器](https://github.com/MiX1024/adau1452-esp32-controller)（MIT）。
PMBus 实现依据 OmniOn CC3500AC52FB/FB2 Datasheet Rev 7.8 与 PMBus 1.2 规范独立编写。

> 本仓库不包含 OmniOn datasheet 原文或其提取文本（版权归 OmniOn Power Inc.）。
