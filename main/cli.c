#include "cli.h"
#include "pmbus.h"
#include "psu.h"
#include "settings.h"
#include "st7789.h"
#include "ui.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "esp_log.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"

static const char *TAG = "cli";

#define CLI_UART        UART_NUM_0
#define CLI_BUF         256
#define CLI_TASK_STACK  4096
#define CLI_TASK_PRIO   3

static void out(const char *s)
{
    uart_write_bytes(CLI_UART, s, strlen(s));
}

static void outf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void outf(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        uart_write_bytes(CLI_UART, buf, (n < (int)sizeof(buf)) ? n : (int)sizeof(buf) - 1);
    }
}

/*
 * 读一个 word 并打印原始值 + 解码。
 *
 * ⚠️ Vout 相关的命令（0x8B / 0x21）是**特例**：16 位整型尾数，指数由
 *    VOUT_MODE(0x20) 固定给出（本机 -9），**没有**内嵌在数据字里。
 *    其余遥测（Iout/Vin/Iin/Pin/Temp）才是"指数在 bit15..11"。
 *    之前这里一律按内置指数解，导致 VOUT 显示成 26688V 这种荒谬值。
 */
static void dump_word(uint8_t cmd, const char *name)
{
    const psu_state_t *p = psu_get();
    uint16_t raw = 0;
    const esp_err_t ret = pmbus_read_word(p->addr, cmd, &raw);
    if (ret != ESP_OK) {
        outf("  %-22s FAIL %s\n", name, esp_err_to_name(ret));
        return;
    }

    const bool is_vout = (cmd == PMBUS_CMD_READ_VOUT ||
                          cmd == PMBUS_CMD_VOUT_COMMAND);
    if (is_vout) {
        outf("  %-22s raw=0x%04X  (16位整型尾数, 指数=%d 来自 VOUT_MODE) -> %.3f V\n",
             name, raw, p->vout_exp,
             psu_raw_to_vout((int32_t)raw));
    } else {
        outf("  %-22s raw=0x%04X  内置指数=%+d -> %.3f\n",
             name, raw, psu_linear_exp(raw), psu_linear_decode_auto(raw));
    }
}

static void cmd_status(void)
{
    const psu_state_t *p = psu_get();
    char buf[200];
    psu_format_status(p, buf, sizeof(buf));
    outf("  %s\n", buf);
    outf("  present=%d addr=0x%02X state=%s on=%d pg=%d otw=%d\n",
         (int)p->present, p->addr, psu_state_name(p->state),
         (int)p->output_on, (int)p->pg_ok, (int)p->otw);
    outf("  78:%02X 79:%04X S1:%02X S2:%02X A1:%02X A2:%02X A3:%02X\n",
         p->st_byte, p->st_word, p->status1, p->status2,
         p->alarm1, p->alarm2, p->alarm3);
    outf("  Vout=%.3fV Iout=%.3fA Pin=%.0fW Vin=%.0fV Iin=%.2fA Tmax=%.0fC\n",
         p->vout, p->iout, p->pin, p->vin, p->iin, p->temp_max);
    /*
     * ⚠️ 这里必须**真读寄存器**，不能拿 s.vout_set 反算。
     *    之前显示的是固件缓存的"本地设定值"，做完 unsave（0x18）之后
     *    电源实际已经回到 NVM 里的 24V，但这一行还显示 52V，
     *    看起来像"恢复失败"——差一点就被误导。
     */
    float hw_v = 0.0f;
    const esp_err_t hw_r = psu_read_vout_command(&hw_v);
    if (hw_r == ESP_OK) {
        outf("  0x21 实际回读=%.2fV (raw=0x%04X)  vout_mode=0x%02X exp=%d\n",
             hw_v, (unsigned)(uint16_t)psu_vout_to_raw(hw_v),
             p->vout_mode, p->vout_exp);
    } else {
        outf("  0x21 读取失败：%s\n", esp_err_to_name(hw_r));
    }
    outf("  NVS 缓存设定=%.2fV（仅本地显示用，不代表寄存器）\n", p->vout_set);
    outf("  协议: PMBus 线性格式（指数内置于数据字）  Vout 指数=%d（来自 VOUT_MODE）\n",
         p->vout_exp);
}

static void cmd_stats(void)
{
    pmbus_stats_t s;
    pmbus_get_stats(&s);
    outf("  tx=%lu rx=%lu pec_err=%lu nack=%lu other=%lu last=%dus last_err=%s\n",
         (unsigned long)s.tx, (unsigned long)s.rx, (unsigned long)s.pec_err,
         (unsigned long)s.nack, (unsigned long)s.other_err,
         (int)s.last_us, esp_err_to_name(s.last_err));
    outf("  speed=%luHz pullup=%d sda_level=%d\n",
         (unsigned long)pmbus_speed(), (int)pmbus_internal_pullup(),
         pmbus_bus_stuck() ? 0 : 1);
}

static void cmd_scan(void)
{
    bool sda = true, scl = true;
    pmbus_bus_levels(&sda, &scl);
    outf("  空闲电平：SDA=%d SCL=%d\n", (int)sda, (int)scl);
    outf("  诊断：%s\n", pmbus_bus_diagnosis());

    uint8_t found[16];
    size_t n = 0;
    pmbus_scan(found, sizeof(found), &n);
    outf("  扫描 0x40..0x4F：找到 %u 个\n", (unsigned)n);
    for (size_t i = 0; i < n && i < 16; i++) {
        const bool ok = pmbus_present(found[i]);
        outf("    0x%02X  %s\n", found[i], ok ? "读通(PEC OK)" : "ACK 但读不通(PEC/上拉?)");
    }
    if (n == 0) {
        out("  未发现设备。按此顺序检查：\n");
        out("    1) SDA/SCL 各接一个 2.2k~4.7k 上拉到 3.3V（电源内部没有上拉！）\n");
        out("    2) ESP32 的 GND 接电源的 LGND（不是 Vout-）\n");
        out("    3) GPIO15=SDA -> 电源 SDA_0（或 SDA_1），GPIO16=SCL -> SCL_0（或 SCL_1）\n");
        out("    4) 电源需要 AC 上电或至少 5VA 待机供电，I2C 部分才工作\n");
        out("    5) Protocol 引脚必须悬空（no-connect）才是 Analog/PMBus 模式\n");
        out("    6) Unit_ID 不能悬空：悬空=Invalid(3.3V)，需接电阻到 LGND 才能得到有效地址\n");
    }
}

static void cmd_bbtest(void)
{
    pmbus_bbtest_t t;
    const esp_err_t r = pmbus_bb_compare(&t);
    if (r != ESP_OK) {
        outf("  bbtest 失败：%s\n", esp_err_to_name(r));
        return;
    }

    out("\n  ===== 硬件 I2C 外设 vs 软件 bit-bang =====\n");
    outf("  空闲电平           SDA=%d SCL=%d\n", (int)t.sda_high, (int)t.scl_high);
    outf("  硬件外设扫描到     %d 个\n", t.i2c_scan_found);
    outf("  软件 bit-bang 扫到 %d 个", t.devices_found);
    if (t.devices_found) {
        outf("（首个 0x%02X）", t.first_addr);
    }
    out("\n  ------------------------------------------\n");

    if (t.devices_found > 0 && t.i2c_scan_found == 0) {
        out("  → 结论：**硬件外设发不出波形，bit-bang 能通**。\n");
        out("    问题在 ESP-IDF 的 i2c_master 配置或引脚占用，不在接线。\n");
        out("    常见原因：GPIO 被别的外设占用 / SW2 拨在 USB 档 / 需要重新初始化总线。\n");
    } else if (t.devices_found > 0 && t.i2c_scan_found > 0) {
        out("  → 两者都能扫到，硬件外设正常。\n");
    } else if (t.devices_found == 0 && t.i2c_scan_found == 0) {
        out("  → 两种方式都扫不到：说明信号确实没送到从机，是接线/供电问题。\n");
        out("    重点查：\n");
        out("    1) 电源是否上电？（I2C 部分由 5VA 待机供电，AC 不上电也该有）\n");
        out("    2) GND 是否真的连到电源 LGND？用万用表量一下 ESP32 GND 与电源\n");
        out("       LGND 之间的电阻，应接近 0Ω。\n");
        out("    3) SDA/SCL 有没有接反？GPIO15 必须接 SDA，GPIO16 必须接 SCL。\n");
        out("    4) 是否接到了 SDA_0/SCL_0（电源默认用 I2C_0）。\n");
        out("    5) Protocol 引脚是否悬空（不悬空就进 RS485 模式了）。\n");
        out("    6) 上拉是接到 3.3V 还是 5V？接 5V 时 ESP32 侧可能被钳位。\n");
        out("    7) 线是否插在 26 针 D-Sub 的正确针脚上（pin 10 = SDA_0,\n");
        out("       pin 19 = SCL_0，注意是「从电源背面看」的编号）。\n");
    }
    out("\n");
}

/*
 * 屏幕截图：把帧缓冲按 PPM(P6) 从串口吐出来。
 *
 * 为什么这么做：调 UI 布局时"改完烧录再拍照"太慢，而且照片有摩尔纹、
 * 反光、透视变形，看不出像素级问题（比如标签压住数值）。
 * 直接读帧缓冲输出成图片，就能在电脑上按 1:1 像素检查布局。
 *
 * 帧缓冲是小端 RGB565（st7789 写入时已做过 swap16，这里读出来的
 * uint16_t 是"高字节在前"的原始数据，需要再 swap 回来才是 RGB565 值）。
 *
 * 输出格式（PPM P6，电脑上任何看图软件都能开）：
 *   P6\n320 240\n255\n<每像素 3 字节 RGB，共 230400 字节>
 *
 * ⚠️ 约 230KB，115200 下需要 20 秒左右。抓的时候别按其它键。
 */
static void cmd_screenshot(void)
{
    uint16_t *fb = st7789_framebuffer();
    if (fb == NULL) {
        out("  帧缓冲未初始化（屏幕初始化失败？）\n");
        return;
    }

    /*
     * ⚠️ 必须先冻结渲染再传。
     *    230KB 在 115200 下要 20 秒，而主循环每秒一次的遥测更新会触发
     *    全屏重绘、改写这块帧缓冲 —— 传出去的就是"拼了好几帧"的残影。
     */
    ui_set_paused(true);
    vTaskDelay(pdMS_TO_TICKS(40));

    /* 先发一个标记行，方便脚本定位二进制数据的起点 */
    out("\n@@SCREENSHOT_BEGIN@@\n");
    vTaskDelay(pdMS_TO_TICKS(30));

    char hdr[32];
    const int hn = snprintf(hdr, sizeof(hdr), "P6\n%d %d\n255\n",
                            ST7789_WIDTH, ST7789_HEIGHT);
    uart_write_bytes(CLI_UART, hdr, hn);

    /* 逐行转换并发送，每行 320*3 = 960 字节 */
    static uint8_t line[ST7789_WIDTH * 3];
    for (int y = 0; y < ST7789_HEIGHT; y++) {
        const uint16_t *row = &fb[y * ST7789_WIDTH];
        for (int x = 0; x < ST7789_WIDTH; x++) {
            /* 帧缓冲里是 swap16 过的，再 swap 回来得到真正的 RGB565 */
            const uint16_t raw = row[x];
            const uint16_t c = (uint16_t)((raw >> 8) | (raw << 8));
            const uint8_t r = (uint8_t)(((c >> 11) & 0x1F) * 255 / 31);
            const uint8_t g = (uint8_t)(((c >> 5) & 0x3F) * 255 / 63);
            const uint8_t b = (uint8_t)((c & 0x1F) * 255 / 31);
            line[x * 3 + 0] = r;
            line[x * 3 + 1] = g;
            line[x * 3 + 2] = b;
        }
        uart_write_bytes(CLI_UART, (const char *)line, sizeof(line));
    }

    out("\n@@SCREENSHOT_END@@\n");

    /* 恢复渲染（下一帧会因为签名不同而自动重绘） */
    ui_set_paused(false);
}

static void cmd_hwtest(void)
{
    pmbus_hwtest_t t;
    const esp_err_t r = pmbus_bus_hwtest(&t);
    if (r != ESP_OK) {
        outf("  hwtest 失败：%s\n", esp_err_to_name(r));
        return;
    }

    out("\n  ===== I2C 电气自检 =====\n");
    outf("  空闲电平           SDA=%d  SCL=%d        %s\n",
         (int)t.sda_high, (int)t.scl_high,
         (t.sda_high && t.scl_high) ? "OK" : "异常");
    outf("  外部上拉电阻       SDA=%s  SCL=%s\n",
         t.sda_ext_pullup ? "有" : "没有！", t.scl_ext_pullup ? "有" : "没有！");
    outf("  主控拉低能力       SDA=%s  SCL=%s\n",
         t.sda_can_pull_low ? "OK" : "失败", t.scl_can_pull_low ? "OK" : "失败");
    outf("  放开后回高         SDA=%s  SCL=%s\n",
         t.sda_releases ? "OK" : "被 hold 住", t.scl_releases ? "OK" : "被 hold 住");
    outf("  扫描到设备数       %u\n", (unsigned)t.devices_found);
    if (t.devices_found) {
        outf("  首个地址           0x%02X\n", t.first_addr);
    }
    out("  ------------------------\n");

    if (!t.sda_ext_pullup || !t.scl_ext_pullup) {
        out("  → 结论：没有外部上拉电阻。\n");
        out("    电源内部明确不带 I2C 上拉（datasheet p.17：“The clock, data, and\n");
        out("    Alert# lines do not have any internal pull-up resistors”）。\n");
        out("    必须在 SDA 与 3.3V、SCL 与 3.3V 之间各接一个 2.2k~4.7k 电阻。\n");
        out("    注意上拉要接到 3.3V（不能接 5V，电源的 SDA/SCL 输入上限虽标 12V，\n");
        out("    但 ESP32 侧只能承受 3.3V）。\n");
    } else if (t.devices_found == 0) {
        out("  → 上拉正常但没有设备应答，按顺序检查：\n");
        out("    1) 电源是否上电（AC 或 5VA 待机），I2C 部分需要供电才工作\n");
        out("    2) GND 是否接到电源的 LGND（不是 Vout(-)）\n");
        out("    3) SDA/SCL 是否接反，是否接到 I2C_0（SDA_0/SCL_0）\n");
        out("    4) Protocol 引脚必须悬空（no-connect）才是 PMBus 模式\n");
        out("    5) Unit_ID 不能悬空：悬空=Invalid(3.3V)。需 100k 到 LGND 才是地址 1\n");
        out("    6) 主板 SW2 是否拨到 IIC（不是 USB）\n");
    } else {
        out("  → 总线正常且有设备应答。\n");
    }
    out("\n");
}

static void cmd_pec(void)
{
    /* 自检向量：CRC-8/SMBus (poly 0x07, init 0x00) 对 "123456789" 应为 0xF4 */
    static const uint8_t v[] = {'1','2','3','4','5','6','7','8','9'};
    const uint8_t c = pmbus_pec(v, sizeof(v));
    outf("  PEC(\"123456789\") = 0x%02X  %s\n", c, (c == 0xF4) ? "OK" : "!!! 实现有误");
}

static void cmd_dump(void)
{
    out("  读标准遥测（指数内置于数据字 bit15..11，自动解码）：\n");
    dump_word(PMBUS_CMD_READ_VOUT, "READ_VOUT(0x8B)");
    dump_word(PMBUS_CMD_READ_IOUT, "READ_IOUT(0x8C)");
    dump_word(PMBUS_CMD_READ_VIN,  "READ_VIN(0x88)");
    dump_word(PMBUS_CMD_READ_IIN,  "READ_IIN(0x89)");
    dump_word(PMBUS_CMD_READ_PIN,  "READ_PIN(0x97)");
    dump_word(PMBUS_CMD_READ_TEMP_PFC,    "TEMP_PFC(0x8D)");
    dump_word(PMBUS_CMD_READ_TEMP_DC_PRI, "TEMP_DC_PRI(0x8E)");
    dump_word(PMBUS_CMD_READ_TEMP_DC_SEC, "TEMP_DC_SEC(0x8F)");
    dump_word(PMBUS_CMD_VOUT_COMMAND,     "VOUT_COMMAND(0x21)");
    dump_word(PMBUS_CMD_VOUT_MODE,        "VOUT_MODE(0x20)");

    const psu_state_t *p = psu_get();
    out("  块读（私有命令）：\n");
    static const struct { uint8_t cmd; const char *name; } blocks[] = {
        {PMBUS_CMD_MFR_ID,       "MFR_ID(0x99)"},
        {PMBUS_CMD_MFR_MODEL,    "MFR_MODEL(0x9A)"},
        {PMBUS_CMD_MFR_REVISION, "MFR_REV(0x9B)"},
        {PMBUS_CMD_MFR_SERIAL,   "MFR_SERIAL(0x9E)"},
        {PMBUS_CMD_STATUS_SUMMARY, "STATUS_SUM(0xD0)"},
        
        {PMBUS_CMD_STATUS_ALARM, "STATUS_ALARM(0xD2)"},
        {PMBUS_CMD_READ_INPUT,   "READ_INPUT(0xD4)"},
        {PMBUS_CMD_READ_FW_REV,  "FW_REV(0xD5)"},
        {PMBUS_CMD_READ_RUN_TIMER, "RUN_TIMER(0xD6)"},
    };
    for (size_t i = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++) {
        uint8_t buf[32];
        size_t n = 0;
        const esp_err_t ret = pmbus_read_block(p->addr, blocks[i].cmd, buf, sizeof(buf), &n);
        if (ret != ESP_OK) {
            outf("    %-20s FAIL %s\n", blocks[i].name, esp_err_to_name(ret));
            continue;
        }
        outf("    %-20s [%u] ", blocks[i].name, (unsigned)n);
        for (size_t k = 0; k < n; k++) {
            outf("%02X ", buf[k]);
        }
        /* 顺带把 ASCII 打出来，方便看型号/序列号 */
        out(" | ");
        for (size_t k = 0; k < n; k++) {
            const char c = (char)buf[k];
            uart_write_bytes(CLI_UART, (c >= 0x20 && c <= 0x7E) ? &c : ".", 1);
        }
        out("\n");
    }

    /* 标准单字节状态 */
    static const struct { uint8_t cmd; const char *name; } bytes[] = {
        {PMBUS_CMD_STATUS_BYTE, "STATUS_BYTE(0x78)"},
        {PMBUS_CMD_STATUS_VOUT, "STATUS_VOUT(0x7A)"},
        {PMBUS_CMD_STATUS_IOUT, "STATUS_IOUT(0x7B)"},
        {PMBUS_CMD_STATUS_INPUT, "STATUS_INPUT(0x7C)"},
        {PMBUS_CMD_STATUS_TEMPERATURE, "STATUS_TEMP(0x7D)"},
        {PMBUS_CMD_STATUS_CML, "STATUS_CML(0x7E)"},
        {PMBUS_CMD_ON_OFF_CONFIG, "ON_OFF_CONFIG(0x02)"},
        {PMBUS_CMD_STATUS_BUS, "STATUS_BUS(0xD7)"},
    };
    out("  单字节：\n");
    for (size_t i = 0; i < sizeof(bytes) / sizeof(bytes[0]); i++) {
        uint8_t b = 0;
        const esp_err_t ret = pmbus_read_byte_raw(p->addr, bytes[i].cmd, &b);
        if (ret == ESP_OK) {
            outf("    %-22s 0x%02X\n", bytes[i].name, b);
        } else {
            outf("    %-22s FAIL %s\n", bytes[i].name, esp_err_to_name(ret));
        }
    }
}

static void cmd_help(void)
{
    out("\n=== CC3500 PMBus 控制台 ===\n");
    out("  help                 显示本帮助\n");
    out("  status               当前状态快照\n");
    out("  stats                I2C/PEC 统计\n");
    out("  scan                 扫描 0x40..0x4F + 总线电平诊断\n");
    out("  hwtest               I2C 电气自检（上拉/拉低/扫描）\n");
    out("  bbtest               硬件外设 vs 软件 bit-bang 对照（区分驱动/接线问题）\n");
    out("  shot                 导出屏幕截图（PPM P6，约 230KB / 20 秒）\n");
    out("  page <0|1|2|3>       强制切页（0=主页 1=菜单 2=详情 3=限流，调试用）\n");
    out("  pec                  PEC 算法自检\n");
    out("  dump                 全部寄存器原始值（含指数试探）\n");
    out("  reconnect            重新探测电源\n");
    out("  poll                 立刻做一次遥测\n");
    out("  set <V>              设定输出电压，如 set 48.5\n");
    out("  vout                 读回 VOUT_COMMAND(0x21)\n");
    out("  on | off             主输出 ON / OFF\n");
    out("  restart              OFF 2.2s 再 ON\n");
    out("  clear                读状态后 Clear_Faults\n");
    out("  ioc [<A>]            读/写输出过流保护点 0x46（0~68A，仅高线）\n");
    out("  iow [<A>]            读/写过流告警点 0x4A\n");
    out("  saveioc              把过流保护点存入电源 NVM\n");
    out("  save                 把当前电压存入电源 NVM（掉电保持，慎用/少用）\n");
    out("  unsave               从用户默认值恢复电压\n");
    out("  factory              恢复电源出厂设置（危险）\n");
    out("  cal                  指数自校准（需带载 >150W）\n");
    out("  exp <iout> <vin> <pin> <temp>   手动指定指数\n");
    out("  speed <hz>           改 I2C 速率（100000 / 400000）\n");
    out("  pullup <0|1>         内部弱上拉开关\n");
    out("  addr <0xNN>          强制指定电源地址\n");
    out("  step <mV>            编码器每格步进\n");
    out("\n");
}

static void handle(char *line)
{
    /* 去掉首尾空白 */
    while (*line == ' ' || *line == '\t') line++;
    size_t len = strlen(line);
    while (len && (line[len - 1] == '\r' || line[len - 1] == '\n' ||
                   line[len - 1] == ' ')) {
        line[--len] = '\0';
    }
    if (len == 0) {
        return;
    }

    char *cmd = line;
    char *arg = strchr(line, ' ');
    if (arg) {
        *arg++ = '\0';
        while (*arg == ' ') arg++;
    }

    const psu_state_t *p = psu_get();

    if (!strcmp(cmd, "help") || !strcmp(cmd, "?")) {
        cmd_help();
    } else if (!strcmp(cmd, "status")) {
        cmd_status();
    } else if (!strcmp(cmd, "stats")) {
        cmd_stats();
    } else if (!strcmp(cmd, "scan")) {
        cmd_scan();
    } else if (!strcmp(cmd, "hwtest")) {
        cmd_hwtest();
    } else if (!strcmp(cmd, "bbtest")) {
        cmd_bbtest();
    } else if (!strcmp(cmd, "shot") || !strcmp(cmd, "screenshot")) {
        cmd_screenshot();
    } else if (!strcmp(cmd, "page")) {
        const int pg = arg ? atoi(arg) : 0;
        app_force_page(pg);
        outf("  切到页面 %d（0=主页 1=菜单 2=详情 3=限流）\n", pg);
    } else if (!strcmp(cmd, "pec")) {
        cmd_pec();
    } else if (!strcmp(cmd, "dump")) {
        cmd_dump();
    } else if (!strcmp(cmd, "reconnect")) {
        const esp_err_t r = psu_reconnect();
        outf("  reconnect: %s (addr=0x%02X present=%d)\n", esp_err_to_name(r),
             psu_get()->addr, (int)psu_get()->present);
    } else if (!strcmp(cmd, "poll")) {
        const esp_err_t r = psu_poll_now();
        outf("  poll: %s\n", esp_err_to_name(r));
        cmd_status();
    } else if (!strcmp(cmd, "set")) {
        if (!arg) {
            out("  用法：set <电压，如 48.5>\n");
            return;
        }
        const float v = strtof(arg, NULL);
        const esp_err_t r = psu_set_vout(v, true);
        outf("  set %.2fV -> %s\n", v, esp_err_to_name(r));
        settings_set_vout_mv((int32_t)(v * 1000.0f));
    } else if (!strcmp(cmd, "vout")) {
        float v = 0;
        const esp_err_t r = psu_read_vout_command(&v);
        outf("  0x21 回读 = %.3f V (%s)\n", v, esp_err_to_name(r));
    } else if (!strcmp(cmd, "on")) {
        outf("  on -> %s\n", esp_err_to_name(psu_output_on_off(true)));
    } else if (!strcmp(cmd, "off")) {
        outf("  off -> %s\n", esp_err_to_name(psu_output_on_off(false)));
    } else if (!strcmp(cmd, "restart")) {
        outf("  restart -> %s\n", esp_err_to_name(psu_restart()));
    } else if (!strcmp(cmd, "ioc")) {
        /* 读/写输出电流过流保护点：ioc [<A>] */
        if (arg) {
            const float a = strtof(arg, NULL);
            const esp_err_t r = psu_set_oc_fault_limit(a);
            outf("  OC fault limit 设为 %.2fA -> %s\n", a, esp_err_to_name(r));
        } else {
            float a = 0, w = 0;
            const esp_err_t r1 = psu_read_oc_fault_limit(&a);
            const esp_err_t r2 = psu_read_oc_warn_limit(&w);
            outf("  Iout_OC_fault_limit(0x46) = %.2f A (%s)\n", a, esp_err_to_name(r1));
            outf("  Iout_OC_warn_limit(0x4A) = %.2f A (%s)\n", w, esp_err_to_name(r2));
            outf("  可调范围 0~68A（仅高线输入；低线固定 30A）\n");
        }
    } else if (!strcmp(cmd, "iow")) {
        const float a = arg ? strtof(arg, NULL) : 0.0f;
        if (arg) {
            const esp_err_t r = psu_set_oc_warn_limit(a);
            outf("  OC warn limit 设为 %.2fA -> %s\n", a, esp_err_to_name(r));
        } else {
            float w = 0;
            psu_read_oc_warn_limit(&w);
            outf("  Iout_OC_warn_limit(0x4A) = %.2f A\n", w);
        }
    } else if (!strcmp(cmd, "saveioc")) {
        const esp_err_t r = psu_store_oc_default();
        outf("  saveioc -> %s\n", esp_err_to_name(r));
    } else if (!strcmp(cmd, "save")) {
        /* 把当前电压存进电源 NVM，做成"用户默认值"，掉电不丢 */
        const esp_err_t r = psu_store_vout_default();
        outf("  save -> %s\n", esp_err_to_name(r));
    } else if (!strcmp(cmd, "unsave")) {
        const esp_err_t r = psu_restore_vout_default();
        outf("  unsave -> %s\n", esp_err_to_name(r));
    } else if (!strcmp(cmd, "factory")) {
        out("  ⚠️  这会恢复电源出厂设置（所有参数）\n");
        const esp_err_t r = psu_restore_factory();
        outf("  factory -> %s\n", esp_err_to_name(r));
    } else if (!strcmp(cmd, "clear")) {
        outf("  clear -> %s\n", esp_err_to_name(psu_clear_faults()));
    } else if (!strcmp(cmd, "cal")) {
        const bool ok = psu_try_calibrate_exponents();
        const psu_state_t *q = psu_get();
        outf("  cal: %s  I=%d V=%d P=%d T=%d\n", ok ? "成功" : "负载不足/未锁定",
             q->exp_iout, q->exp_vin, q->exp_pin, q->exp_temp);
        if (ok) {
            settings_set_exponents(q->exp_iout, q->exp_vin, q->exp_pin, q->exp_temp, true);
        }
    } else if (!strcmp(cmd, "exp")) {
        int a = 0, b = 0, c = 0, d = 0;
        if (sscanf(arg ? arg : "", "%d %d %d %d", &a, &b, &c, &d) == 4) {
            settings_set_exponents((int8_t)a, (int8_t)b, (int8_t)c, (int8_t)d, true);
            psu_reconnect();
            out("  已手动指定指数并重连\n");
        } else {
            out("  用法：exp <iout> <vin> <pin> <temp>，如 exp -4 -1 1 0\n");
        }
    } else if (!strcmp(cmd, "speed")) {
        const uint32_t hz = (uint32_t)strtoul(arg ? arg : "0", NULL, 10);
        const esp_err_t r = pmbus_set_speed(hz);
        if (r == ESP_OK) {
            settings_set_speed(hz);
        }
        outf("  speed %lu -> %s\n", (unsigned long)hz, esp_err_to_name(r));
    } else if (!strcmp(cmd, "pullup")) {
        const bool on = (arg && arg[0] == '1');
        outf("  pullup %d -> %s\n", (int)on, esp_err_to_name(pmbus_set_internal_pullup(on)));
        settings_set_pullup(on);
    } else if (!strcmp(cmd, "addr")) {
        const uint32_t a = (uint32_t)strtoul(arg ? arg : "0", NULL, 0);
        if (a >= PMBUS_ADDR_MIN && a <= PMBUS_ADDR_MAX) {
            settings_set_addr((uint8_t)a);
            psu_reconnect();
            outf("  地址设为 0x%02X\n", (unsigned)a);
        } else {
            out("  地址必须在 0x40..0x4F\n");
        }
    } else if (!strcmp(cmd, "step")) {
        const int32_t mv = (int32_t)strtol(arg ? arg : "0", NULL, 10);
        settings_set_step_mv(mv);
        outf("  步进 = %ld mV\n", (long)settings_get_step_mv());
    } else {
        outf("  未知命令：%s（输入 help）\n", cmd);
    }
    (void)p;
}

static void cli_task(void *arg)
{
    (void)arg;
    char line[CLI_BUF];
    size_t n = 0;

    out("\n");
    out("=========================================\n");
    out(" CC3500AC52FB2 数字电源控制器 串口控制台\n");
    out(" 输入 help 查看命令\n");
    out("=========================================\n");

    uint8_t ch;
    while (1) {
        const int r = uart_read_bytes(CLI_UART, &ch, 1, pdMS_TO_TICKS(50));
        if (r != 1) {
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            if (n > 0) {
                line[n] = '\0';
                out("\n");
                handle(line);
                n = 0;
                out("> ");
            }
        } else if (ch == 0x08 || ch == 0x7F) {
            if (n > 0) {
                n--;
                out("\b \b");
            }
        } else if (n + 1 < sizeof(line) && ch >= 0x20) {
            line[n++] = (char)ch;
            uart_write_bytes(CLI_UART, (const char *)&ch, 1);   /* 回显 */
        }
    }
}

void cli_init(void)
{
    /* UART0 已由 IDF 控制台初始化；这里只确保能读 */
    ESP_ERROR_CHECK(uart_driver_install(CLI_UART, CLI_BUF * 2, 0, 0, NULL, 0));
    uart_vfs_dev_use_driver(CLI_UART);

    xTaskCreate(cli_task, "cli", CLI_TASK_STACK, NULL, CLI_TASK_PRIO, NULL);
    ESP_LOGI(TAG, "串口控制台已启动");
    out("> ");
}
