#include "psu.h"
#include "pmbus.h"
#include "settings.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"

static const char *TAG = "psu";

static psu_state_t s;
static psu_extra_t s_extra;

/* 上次轮询时刻（毫秒，来自 esp_timer 以便不受 tick 影响） */
static int64_t s_last_poll_us = 0;

/* ------------------------------------------------------------------ */
/* 线性格式解码                                                        */
/* ------------------------------------------------------------------ */
/*
 * ⚠️⚠️ PMBus 线性格式的指数是**编码在数据字里**的，不需要猜！
 *
 *   bit15..11 = 5 位二补码指数 E
 *   bit10.. 0 = 11 位二补码尾数 M
 *   value = M × 2^E
 *
 * 这是 PMBus Part II 规范的定义。datasheet 之所以没写 "Iout 的指数是几"，
 * 是因为它压根不是一个固定值 —— 每个读数自带指数。
 *
 * 早期我写了一个"按范围猜指数"的自校准（80~300V 取第一个候选），结果把
 * Vin=0xF9C2 猜成 112.5V（真实 225V）、Pin=0x100C 猜成 3W（真实 48W）。
 * 全都错得很离谱，而且看起来"还挺合理"，非常难发现。
 *
 * 输出电压是唯一的例外：Vout 用 16 位整型尾数，指数固定由 VOUT_MODE 给出。
 */
float psu_linear_decode(uint16_t raw, int8_t exp)
{
    int32_t m = (int32_t)(raw & 0x07FF);        /* 低 11 位是尾数 */
    if (m & 0x0400) {
        m -= 0x0800;                            /* 符号扩展：11 位 */
    }
    return (float)m * powf(2.0f, (float)exp);
}

/* 从数据字里取出指数（5 位二补码，bit15..11） */
int8_t psu_linear_exp(uint16_t raw)
{
    int8_t e = (int8_t)((raw >> 11) & 0x1F);
    if (e & 0x10) {
        e = (int8_t)(e - 0x20);                 /* 5 位二补码符号扩展 */
    }
    return e;
}

/* 直接从数据字解出数值（自动取内置指数）—— 遥测应该用这个 */
float psu_linear_decode_auto(uint16_t raw)
{
    return psu_linear_decode(raw, psu_linear_exp(raw));
}

float psu_linear_to_float(uint16_t raw, int8_t exp)
{
    return psu_linear_decode(raw, exp);
}

/* 输出电压专用：16 位整型尾数（不是 11 位！），指数固定 -9 */
int32_t psu_vout_to_raw(float volts)
{
    const float scale = powf(2.0f, (float)(-s.vout_exp));   /* 2^9 = 512 */
    return (int32_t)lroundf(volts * scale);
}

float psu_raw_to_vout(int32_t raw)
{
    /* 16 位有符号 */
    int32_t v = raw & 0xFFFF;
    if (v & 0x8000) {
        v -= 0x10000;
    }
    return (float)v * powf(2.0f, (float)s.vout_exp);
}

/* ------------------------------------------------------------------ */
/* 位解析                                                              */
/* ------------------------------------------------------------------ */
/*
 * ⚠️ 寄存器语义（务必对照 datasheet p.24-26）：
 *
 *  STATUS_BYTE (0x78)   —— 标准，可读
 *      bit7 busy / bit6 OUTPUT OFF / bit5 VOUT_OV / bit4 IOUT_OC /
 *      bit3 VIN_UV / bit2 TEMP / bit1 CML / bit0 none
 *
 *  Status-2 (0xD1 第 1 字节) —— **不是实时故障**！是配置/历史标志：
 *      bit7 PEC Error（sticky，收到过坏 PEC 才置位）
 *      bit6 OC[hiccup=1, latch=0]  ← **响应模式配置位，默认就是 1**
 *      bit5 Invalid_Instruction
 *      bit3 OR'ing Test Failed
 *      bit1 Data_out_of_range
 *      bit0 Remote ON/OFF [HI=1]  ← 引脚电平，不是故障
 *  早期实现把 bit6/bit0 当成故障，结果一上电就误报 —— 这里已改正。
 *
 *  Status-1 (0xD1 第 2 字节) —— 实时状态 + 部分故障：
 *      bit7 OT[Hiccup=1,latch=0]（响应模式配置位）
 *      bit6 OR'ing_Test_OK / bit5 Internal_Fault / bit4 Shutdown
 *      bit3 Service LED ON / bit2 External_Fault / bit1 LEDs_Test_ON
 *      bit0 Output ON (ON=1)     ← 最可靠的"输出是否在带载"标志
 *
 *  Alarm-3 / Alarm-2 / Alarm-1 (0xD2, 4 字节 = A3 A2 A1 + 保留)
 *      —— 真正的故障/告警位在这里。
 */
static void decode_status_bits(psu_state_t *st)
{
    /*
     * Output ON：用 Status-1 bit0。但注意 Status-1 bit0 是 "Output ON (ON=1)"，
     * 而在 PMBus 里它也可能表示"主输出被使能但尚未建立"。
     * 结合 STATUS_BYTE bit6（OUTPUT OFF）一起判断更稳。
     */
    st->output_on = ((st->status1 & 0x01) != 0) && ((st->st_byte & 0x40) == 0);

    st->fault_pin = (st->st_byte & 0x20) != 0;
    st->pg_ok = ((st->st_word & 0x0800) == 0);
}

static bool bits_have_fault(const psu_state_t *st)
{
    /* 标准 STATUS_BYTE 的故障位（bit5..bit1） */
    if (st->st_byte & 0x3E) {
        return true;
    }
    /* Status-1：Internal_Fault(b5) / Shutdown(b4) / External_Fault(b2)
     * ⚠️ bit7 是 OT 响应模式配置位（默认 1），bit6 是 OR'ing_Test_OK（1=正常），
     *    都不能当故障。实测本机上电时 S1=0x81，若把 bit7 当故障会一上电就误报。 */
    if (st->status1 & 0x34) {
        return true;
    }
    /* Status-2：Invalid_Instruction(b5) / OR'ing Test Failed(b3) / Data_out_of_range(b1)
     * ⚠️ b6 是 OC 响应模式配置位（默认 1）、b7 是 PEC 历史标志、b0 是 Remote ON/OFF 引脚。
     *    实测本机 S2=0xD0（=b7+b6+b4），全是配置/引脚位，不能报故障。 */
    if (st->status2 & 0x2A) {
        return true;
    }
    /* Alarm-3：Interlock open(b7) / Fuse fail(b6) / PFC-DC comm(b5) /
     *          DC-I2C comm(b4) / AC monitor comm(b3) / Or'ing fault(b0) */
    if (st->alarm3 & 0xF9) {
        return true;
    }
    /* Alarm-2：FAN_Fault(b7) / No_Primary(b6) / Primary_OT(b5) / DC-DC_OT(b4) /
     *          Thermal sensor failed(b2) / Power_Delivery(b0) */
    if (st->alarm2 & 0xF5) {
        return true;
    }
    /* Alarm-1：PRIMARY Fault(b6) / OT_Shutdown(b5) / OV_Shutdown(b2) */
    if (st->alarm1 & 0x64) {
        return true;
    }
    return false;
}

static bool bits_have_warn(const psu_state_t *st)
{
    if (st->otw) {
        return true;
    }
    /* Alarm-1 的告警位：POWER LIMIT(b7) / OT_Warning(b4) / IN OVERCURRENT(b3) /
     *                  VOUT_out_of_limits(b1) / VIN_out_of_limits(b0) */
    if (st->alarm1 & 0x9B) {
        return true;
    }
    /* Alarm-2 的告警位：Vo lower than BUS(b3) / Stby_out_of_limits(b1) */
    if (st->alarm2 & 0x0A) {
        return true;
    }
    return false;
}



/* ------------------------------------------------------------------ */
/* 读全部状态（不写任何东西）                                          */
/* ------------------------------------------------------------------ */
esp_err_t psu_read_status(void)
{
    if (!s.present) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t a = s.addr;
    esp_err_t ret;

    uint8_t b = 0;
    uint8_t temp_st = 0;

    /* 标准状态 */
    if (pmbus_read_byte_raw(a, PMBUS_CMD_STATUS_BYTE, &b) == ESP_OK) {
        s.st_byte = b;
    }
    uint16_t w = 0;
    if (pmbus_read_word(a, PMBUS_CMD_STATUS_WORD, &w) == ESP_OK) {
        s.st_word = w;
    }
    if (pmbus_read_byte_raw(a, PMBUS_CMD_STATUS_TEMPERATURE, &temp_st) == ESP_OK) {
        s.otw = (temp_st & 0x40) != 0;      /* OT Warning */
    }

    /* 私有：Status-2 + Status-1
     * ⚠️ 0xD1 是**普通 read word**，不是 block read！
     * datasheet 原文：“Status_unit (0xD1): This command returns the STATUS-2 and
     * STATUS-1 register values using the **standard 'read' format**.”
     * 而 >2 字节（如 0xD0/0xD2/0x99…）才是 SMBus block read。
     * 早期这里误用 block read，把 Status-2 的值（0x50）当成了字节计数。 */
    uint16_t unit_w = 0;
    if (pmbus_read_word(a, PMBUS_CMD_STATUS_UNIT, &unit_w) == ESP_OK) {
        s.status2 = (uint8_t)(unit_w & 0xFF);
        s.status1 = (uint8_t)(unit_w >> 8);
    }

    /* 私有：Alarm-3, Alarm-2, Alarm-1（block read，4 字节） */
    uint8_t alarm[4];
    size_t n = 0;
    ret = pmbus_read_block(a, PMBUS_CMD_STATUS_ALARM, alarm, sizeof(alarm), &n);
    if (ret == ESP_OK && n >= 3) {
        s.alarm3 = alarm[0];
        s.alarm2 = alarm[1];
        s.alarm1 = alarm[2];
    }

    decode_status_bits(&s);

    if (bits_have_fault(&s)) {
        s.state = PSU_STATE_FAULT;
    } else if (bits_have_warn(&s)) {
        s.state = PSU_STATE_WARN;
    } else if (s.output_on) {
        s.state = PSU_STATE_ON;
    } else {
        s.state = PSU_STATE_OFF;
    }

    if (s.state == PSU_STATE_FAULT && s.state_prev != PSU_STATE_FAULT) {
        s.fault_events++;
        ESP_LOGE(TAG, "电源进入故障态：STATUS_BYTE=0x%02X WORD=0x%04X "
                      "S1=0x%02X S2=0x%02X A1=0x%02X A2=0x%02X A3=0x%02X",
                 s.st_byte, s.st_word, s.status1, s.status2,
                 s.alarm1, s.alarm2, s.alarm3);
    }
    s.state_prev = s.state;
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 指数                                                               */
/* ------------------------------------------------------------------ */
/*
 * 历史上这里有一套"用效率交叉验证反推指数"的自校准逻辑。
 * 现在证明完全没必要 —— 指数就在数据字里（见 psu_linear_decode 的注释）。
 * 保留函数只为兼容 CLI 的 cal 命令：它现在只做一个"读数可信度检查"。
 */
bool psu_try_calibrate_exponents(void)
{
    const uint8_t a = s.addr;
    uint16_t raw_vin = 0, raw_pin = 0, raw_iin = 0;

    if (pmbus_read_word(a, PMBUS_CMD_READ_VIN, &raw_vin) != ESP_OK) return false;
    if (pmbus_read_word(a, PMBUS_CMD_READ_PIN, &raw_pin) != ESP_OK) return false;
    if (pmbus_read_word(a, PMBUS_CMD_READ_IIN, &raw_iin) != ESP_OK) return false;

    const float vin  = psu_linear_decode_auto(raw_vin);
    const float pin  = psu_linear_decode_auto(raw_pin);
    const float iin  = psu_linear_decode_auto(raw_iin);
    const float vin_iin = vin * iin;

    /* Vin × Iin 应该与 Pin 接近（差一个功率因数/效率的修正），
     * 用这个来验证"解码方式是否正确"，而不是去反推指数。 */
    const bool plausible = (vin > 50.0f && vin < 300.0f) &&
                           (pin >= 0.0f && pin < 4200.0f);
    const float ratio = (pin > 1.0f) ? (vin_iin / pin) : 0.0f;

    ESP_LOGI(TAG, "读数检查：Vin=%.1fV Iin=%.2fA Pin=%.1fW  "
                  "Vin*Iin=%.1fVA 比值=%.2f（应接近 1，偏低是功率因数）",
             vin, iin, pin, vin_iin, ratio);
    s.exp_calibrated = plausible;
    return plausible;
}

/* ------------------------------------------------------------------ */
/* 遥测                                                                */
/* ------------------------------------------------------------------ */
esp_err_t psu_poll_now(void)
{
    const int64_t t0 = esp_timer_get_time();

    if (!s.present) {
        return ESP_ERR_INVALID_STATE;
    }

    const uint8_t a = s.addr;

    /* 私有 Status_summary(0xD0)：Status-2, Status-1, Alarm-3, Alarm-2,
     * Alarm-1, Vout(2), Iout(2), Temp(2) = 11 字节，一次拿全 */
    uint8_t sum[12];
    size_t n = 0;
    if (pmbus_read_block(a, PMBUS_CMD_STATUS_SUMMARY, sum, sizeof(sum), &n) == ESP_OK && n >= 11) {
        s.status2 = sum[0];
        s.status1 = sum[1];
        s.alarm3  = sum[2];
        s.alarm2  = sum[3];
        s.alarm1  = sum[4];
        s.vout = psu_raw_to_vout((int32_t)(uint16_t)(sum[5] | ((uint16_t)sum[6] << 8)));
        s.iout = psu_linear_decode_auto((uint16_t)(sum[7] | ((uint16_t)sum[8] << 8)));
        s.temp_dc_sec = psu_linear_decode_auto((uint16_t)(sum[9] | ((uint16_t)sum[10] << 8)));
        s.temp_max = s.temp_dc_sec;
    } else {
        s.err_count++;
        s_extra.poll_us = (uint32_t)(esp_timer_get_time() - t0);
        return ESP_FAIL;
    }

    uint16_t raw = 0;

    /* 输入侧：全部用 psu_linear_decode_auto（指数在数据字里） */
    if (pmbus_read_word(a, PMBUS_CMD_READ_VIN, &raw) == ESP_OK) {
        s.vin = psu_linear_decode_auto(raw);
        s.exp_vin = psu_linear_exp(raw);
    }
    if (pmbus_read_word(a, PMBUS_CMD_READ_IIN, &raw) == ESP_OK) {
        s.iin = psu_linear_decode_auto(raw);
    }
    if (pmbus_read_word(a, PMBUS_CMD_READ_PIN, &raw) == ESP_OK) {
        s.pin = psu_linear_decode_auto(raw);
        s.exp_pin = psu_linear_exp(raw);
    }

    /* 三路温度 */
    if (pmbus_read_word(a, PMBUS_CMD_READ_TEMP_PFC, &raw) == ESP_OK) {
        s.temp_pfc = psu_linear_decode_auto(raw);
        if (s.temp_pfc > s.temp_max) s.temp_max = s.temp_pfc;
    }
    if (pmbus_read_word(a, PMBUS_CMD_READ_TEMP_DC_PRI, &raw) == ESP_OK) {
        s.temp_dc_pri = psu_linear_decode_auto(raw);
        if (s.temp_dc_pri > s.temp_max) s.temp_max = s.temp_dc_pri;
    }

    s.pout = s.vout * s.iout;

    /* 状态 */
    psu_read_status();

    s.ok_count++;
    s.last_ok_ms = (uint32_t)(esp_timer_get_time() / 1000);
    s_extra.poll_us = (uint32_t)(esp_timer_get_time() - t0);
    s_last_poll_us = esp_timer_get_time();

    /*
     * 指数现在不需要"校准"了（内置在数据字里）。
     * 保留这一段只为在第一次拿到数据时做一次合理性检查，之后不再重复。
     */
    if (s.cal_attempts == 0) {
        s.cal_attempts = 1;
        const bool ok = (s.vin > 50.0f && s.vin < 300.0f);
        s.exp_calibrated = ok;
        ESP_LOGI(TAG, "首次读数：Vin=%.1fV Iin=%.2fA Pin=%.0fW Vout=%.2fV Iout=%.2fA "
                      "T=%.0f/%.0f/%.0f°C  %s",
                 s.vin, s.iin, s.pin, s.vout, s.iout,
                 s.temp_pfc, s.temp_dc_pri, s.temp_dc_sec,
                 ok ? "合理" : "异常（检查解码）");
    }
    return ESP_OK;
}

void psu_poll(void)
{
    if (!s.present) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (now - s_last_poll_us < (int64_t)PSU_POLL_PERIOD_MS * 1000) {
        return;
    }
    psu_poll_now();
}

/* ------------------------------------------------------------------ */
/* 连接 / 身份                                                         */
/* ------------------------------------------------------------------ */
static bool read_block_str(uint8_t cmd, char *out, size_t cap)
{
    uint8_t buf[32];
    size_t n = 0;
    if (pmbus_read_block(s.addr, cmd, buf, sizeof(buf), &n) != ESP_OK || n == 0) {
        return false;
    }
    size_t k = 0;
    for (size_t i = 0; i < n && k + 1 < cap; i++) {
        const char c = (char)buf[i];
        if (c >= 0x20 && c <= 0x7E) {       /* 只保留可打印 ASCII */
            out[k++] = c;
        }
    }
    out[k] = '\0';
    /* 去掉尾部空格 */
    while (k > 0 && out[k - 1] == ' ') {
        out[--k] = '\0';
    }
    return k > 0;
}

esp_err_t psu_reconnect(void)
{
    s.present = false;
    s.addr = 0;

    if (pmbus_init() != ESP_OK) {
        return ESP_FAIL;
    }

    /* 1) 优先用 NVS 里记住的地址 */
    const uint8_t saved = settings_get_addr();
    if (saved >= PMBUS_ADDR_MIN && saved <= PMBUS_ADDR_MAX) {
        if (pmbus_present(saved)) {
            s.addr = saved;
            ESP_LOGI(TAG, "在记住的地址 0x%02X 上找到电源", saved);
        }
    }

    /* 2) 没找到就扫描 */
    if (s.addr == 0) {
        uint8_t found[16];
        size_t cnt = 0;
        pmbus_scan(found, 16, &cnt);
        if (cnt == 0) {
            bool sda = true, scl = true;
            pmbus_bus_levels(&sda, &scl);
            ESP_LOGW(TAG, "扫描 0x40..0x4F 未发现设备。SDA=%d SCL=%d  %s",
                     (int)sda, (int)scl, pmbus_bus_diagnosis());
            ESP_LOGW(TAG, "检查：电源内部无 I2C 上拉，需外接 2.2k~4.7k 到 3.3V；"
                          "GND 必须接 LGND；Protocol 引脚需悬空；Unit_ID 不能悬空");
            s.state = PSU_STATE_ABSENT;
            return ESP_ERR_NOT_FOUND;
        }
        /* 有多个就取第一个能正常读的 */
        for (size_t i = 0; i < cnt && i < 16; i++) {
            if (pmbus_present(found[i])) {
                s.addr = found[i];
                settings_set_addr(s.addr);
                break;
            }
        }
        if (s.addr == 0) {
            ESP_LOGE(TAG, "扫描到的设备读不通（PEC/上拉问题？）");
            s.state = PSU_STATE_ABSENT;
            return ESP_FAIL;
        }
    }

    s.present = true;

    /* 恢复 NVS 里的指数设置（若有） */
    const settings_t *st = settings_get();
    s.exp_iout = st->exp_iout;
    s.exp_vin  = st->exp_vin;
    s.exp_pin  = st->exp_pin;
    s.exp_temp = st->exp_temp;
    s.exp_calibrated = st->exp_calibrated;

    /* 输出侧常量指数：直接读 0x20 */
    uint8_t mode = 0;
    if (pmbus_read_byte_raw(s.addr, PMBUS_CMD_VOUT_MODE, &mode) == ESP_OK) {
        s.vout_mode = mode;
        int8_t e = (int8_t)(mode & 0x1F);
        if (e & 0x10) {
            e = (int8_t)(e - 0x20);        /* 5 位二补码符号扩展 */
        }
        s.vout_exp = e;
        ESP_LOGI(TAG, "VOUT_MODE=0x%02X（格式=%u 指数=%d）", mode, (unsigned)(mode >> 5), e);
    } else {
        s.vout_exp = -9;                    /* datasheet 明确 FB2 是 2^-9 */
        s.vout_mode = 0x17;
        ESP_LOGW(TAG, "读 VOUT_MODE 失败，按 datasheet 用 2^-9");
    }

    /* 身份 */
    if (read_block_str(PMBUS_CMD_MFR_ID, s.mfr_id, sizeof(s.mfr_id))) {
        ESP_LOGI(TAG, "Mfr_ID      = %s", s.mfr_id);
    }
    if (read_block_str(PMBUS_CMD_MFR_MODEL, s.mfr_model, sizeof(s.mfr_model))) {
        ESP_LOGI(TAG, "Mfr_Model   = %s", s.mfr_model);
    }
    if (read_block_str(PMBUS_CMD_MFR_SERIAL, s.mfr_serial, sizeof(s.mfr_serial))) {
        ESP_LOGI(TAG, "Mfr_Serial  = %s", s.mfr_serial);
    }

    /* 当前电压设定（0x21 回读） */
    uint16_t raw21 = 0;
    if (pmbus_read_word(s.addr, PMBUS_CMD_VOUT_COMMAND, &raw21) == ESP_OK) {
        s.vout_set = psu_raw_to_vout((int32_t)(uint16_t)raw21);
        ESP_LOGI(TAG, "当前 VOUT_COMMAND = %.3f V (raw=0x%04X)", s.vout_set, raw21);
    } else {
        s.vout_set = PSU_VOUT_DEFAULT_V;
    }

    /* 当前过流保护点（0x46 回读），供屏幕显示与菜单编辑 */
    {
        float amps = 0.0f;
        if (psu_read_oc_fault_limit(&amps) == ESP_OK) {
            s.iout_limit = amps;
            s.iout_limit_valid = true;
            ESP_LOGI(TAG, "当前 Iout_OC_fault_limit = %.2f A", amps);
        } else {
            s.iout_limit = 68.0f;
            s.iout_limit_valid = false;
        }
    }

    psu_poll_now();
    return ESP_OK;
}

esp_err_t psu_init(void)
{
    memset(&s, 0, sizeof(s));
    memset(&s_extra, 0, sizeof(s_extra));
    s.state = PSU_STATE_ABSENT;
    s.vout_exp = -9;
    s.vout_mode = 0x17;
    s.vout_set = PSU_VOUT_DEFAULT_V;

    /* 指数现在从数据字里自动取（见 psu_linear_exp），这几个字段只用于显示 */
    s.exp_iout = 0;
    s.exp_vin  = 0;
    s.exp_pin  = 0;
    s.exp_temp = 0;

    esp_err_t ret = psu_reconnect();
    if (ret != ESP_OK) {
        s.present = false;
    }
    return ret;
}

const psu_state_t *psu_get(void) { return &s; }

/* ------------------------------------------------------------------ */
/* 写操作                                                              */
/* ------------------------------------------------------------------ */
esp_err_t psu_read_vout_command(float *volts)
{
    if (!s.present) {
        return ESP_ERR_INVALID_STATE;
    }
    uint16_t raw = 0;
    esp_err_t ret = pmbus_read_word(s.addr, PMBUS_CMD_VOUT_COMMAND, &raw);
    if (ret == ESP_OK && volts) {
        *volts = psu_raw_to_vout((int32_t)(uint16_t)raw);
    }
    return ret;
}

esp_err_t psu_set_vout_mv(int32_t mv, bool apply_now)
{
    /* 钳位：FB2 = 18..58V */
    int32_t lo = (int32_t)(PSU_VOUT_MIN_V * 1000.0f);
    int32_t hi = (int32_t)(PSU_VOUT_MAX_V * 1000.0f);
    if (mv < lo) mv = lo;
    if (mv > hi) mv = hi;

    s.vout_set = (float)mv / 1000.0f;

    if (!apply_now) {
        return ESP_OK;
    }
    if (!s.present) {
        return ESP_ERR_INVALID_STATE;
    }

    const int32_t raw = psu_vout_to_raw(s.vout_set);
    esp_err_t last = ESP_FAIL;

    for (int attempt = 0; attempt < 3; attempt++) {
        last = pmbus_write_word(s.addr, PMBUS_CMD_VOUT_COMMAND, (uint16_t)raw);
        if (last == ESP_OK) {
            break;
        }
        ESP_LOGW(TAG, "写 VOUT_COMMAND 失败（第 %d 次）：%s", attempt + 1,
                 esp_err_to_name(last));
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (last != ESP_OK) {
        s_extra.last_write_err = last;
        return last;
    }

    /* 回读校验 */
    vTaskDelay(pdMS_TO_TICKS(30));
    float back = 0;
    if (psu_read_vout_command(&back) == ESP_OK) {
        const float diff = fabsf(back - s.vout_set);
        if (diff > 0.35f) {
            ESP_LOGW(TAG, "VOUT_COMMAND 回读不一致：写 %.3f V 读 %.3f V", s.vout_set, back);
        } else {
            ESP_LOGI(TAG, "输出电压设定为 %.2f V（raw=0x%04X，回读 %.3f V）",
                     s.vout_set, (uint16_t)raw, back);
        }
    }

    /* datasheet：响应时间 400~600ms，等它稳一下再让调用者读遥测 */
    vTaskDelay(pdMS_TO_TICKS(PSU_VOUT_SETTLE_MS));
    psu_poll_now();
    s_extra.last_write_err = ESP_OK;
    return ESP_OK;
}

esp_err_t psu_set_vout(float volts, bool apply_now)
{
    return psu_set_vout_mv((int32_t)lroundf(volts * 1000.0f), apply_now);
}

esp_err_t psu_output_on_off(bool on)
{
    if (!s.present) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t op = on ? PMBUS_OPERATION_ON : PMBUS_OPERATION_OFF;
    esp_err_t ret = pmbus_write_byte(s.addr, PMBUS_CMD_OPERATION, op);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "写 OPERATION=%s 失败：%s", on ? "ON" : "OFF", esp_err_to_name(ret));
        s_extra.last_write_err = ret;
        return ret;
    }
    ESP_LOGW(TAG, "已命令主输出 %s", on ? "ON" : "OFF");
    vTaskDelay(pdMS_TO_TICKS(150));
    psu_poll_now();
    s_extra.last_write_err = ESP_OK;
    return ESP_OK;
}

esp_err_t psu_restart(void)
{
    if (!s.present) {
        return ESP_ERR_INVALID_STATE;
    }
    /* datasheet：必须 OFF ≥2 秒再 ON 才算真正复位 */
    esp_err_t ret = psu_output_on_off(false);
    if (ret != ESP_OK) {
        return ret;
    }
    ESP_LOGW(TAG, "重启流程：保持 OFF 2.2 秒…");
    vTaskDelay(pdMS_TO_TICKS(2200));
    return psu_output_on_off(true);
}

/* ------------------------------------------------------------------ */
/* 掉电保存（电源侧 NVM）                                             */
/* ------------------------------------------------------------------ */
/*
 * 实测结论（本机 CC3500AC52FB2）：
 *   - 只发 Vout_command(0x21) 设 24V → AC 断电再上电 → 回到 52V。
 *     这不是故障，是 datasheet p.18 规定的行为：0x21 是易失运行寄存器。
 *   - 要记住必须发 Store_user_code(0x17)，参数是"要实现默认值的命令码"。
 *
 * ⚠️ 0x17 会写电源内部 Flash，有寿命限制。只在用户明确要求
 *    "存为默认"时调用一次，绝不能放进轮询或每次调电压都调。
 */
/* ------------------------------------------------------------------ */
/* 输出电流：过流保护点                                               */
/* ------------------------------------------------------------------ */
/*
 * 这几个量的线性格式指数同样**内嵌在数据字里**，所以直接用 auto 解码。
 * 写的时候要按同样的指数编码回去：先读一次拿到指数，再按该指数算尾数。
 */
static esp_err_t write_linear(uint8_t cmd, float value, const char *what)
{
    uint16_t old = 0;
    int8_t exp = -4;                       /* 兜底值 */
    if (pmbus_read_word(s.addr, cmd, &old) == ESP_OK) {
        exp = psu_linear_exp(old);
    } else {
        ESP_LOGW(TAG, "%s 读取失败，用默认指数 %d 编码", what, exp);
    }

    /* value = m * 2^exp  =>  m = value / 2^exp */
    const float scale = powf(2.0f, (float)(-exp));
    int32_t m = (int32_t)lroundf(value * scale);
    if (m < 0) m = 0;
    if (m > 0x7FF) m = 0x7FF;              /* 尾数是 11 位 */

    const uint16_t raw = (uint16_t)(((uint8_t)exp & 0x1F) << 11) | (uint16_t)(m & 0x7FF);

    esp_err_t ret = pmbus_write_word(s.addr, cmd, raw);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "写 %s=%.2fA 失败：%s", what, value, esp_err_to_name(ret));
        return ret;
    }
    vTaskDelay(pdMS_TO_TICKS(50));

    /* 回读校验 */
    uint16_t back = 0;
    if (pmbus_read_word(s.addr, cmd, &back) == ESP_OK) {
        const float bv = psu_linear_decode_auto(back);
        ESP_LOGW(TAG, "%s 设为 %.2fA，回读 %.2fA", what, value, bv);
    }
    return ESP_OK;
}

esp_err_t psu_set_oc_fault_limit(float amps)
{
    if (!s.present) {
        return ESP_ERR_INVALID_STATE;
    }
    /* 调节范围 0~68A（高线）。低线固定 30A，写不进去。 */
    if (amps < 0.0f) amps = 0.0f;
    if (amps > 68.0f) amps = 68.0f;

    esp_err_t ret = write_linear(PMBUS_CMD_IOUT_OC_FAULT_LIMIT, amps,
                                 "OC_FAULT_LIMIT(0x46)");
    if (ret == ESP_OK) {
        s.iout_limit = amps;
        s.iout_limit_valid = true;
    }
    return ret;
}

esp_err_t psu_read_oc_fault_limit(float *amps)
{
    if (!s.present || amps == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    uint16_t raw = 0;
    esp_err_t ret = pmbus_read_word(s.addr, PMBUS_CMD_IOUT_OC_FAULT_LIMIT, &raw);
    if (ret == ESP_OK) {
        *amps = psu_linear_decode_auto(raw);
    }
    return ret;
}

esp_err_t psu_set_oc_warn_limit(float amps)
{
    if (!s.present) {
        return ESP_ERR_INVALID_STATE;
    }
    if (amps < 0.0f) amps = 0.0f;
    if (amps > 67.3f) amps = 67.3f;
    return write_linear(PMBUS_CMD_IOUT_OC_WARN_LIMIT, amps, "OC_WARN_LIMIT(0x4A)");
}

esp_err_t psu_read_oc_warn_limit(float *amps)
{
    if (!s.present || amps == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    uint16_t raw = 0;
    esp_err_t ret = pmbus_read_word(s.addr, PMBUS_CMD_IOUT_OC_WARN_LIMIT, &raw);
    if (ret == ESP_OK) {
        *amps = psu_linear_decode_auto(raw);
    }
    return ret;
}

esp_err_t psu_store_oc_default(void)
{
    if (!s.present) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Store_user_code(0x17)，参数 = 要保存的命令码 0x46 */
    esp_err_t ret = pmbus_write_byte(s.addr, PMBUS_CMD_STORE_USER_CODE,
                                     PMBUS_CMD_IOUT_OC_FAULT_LIMIT);
    if (ret == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(300));
        ESP_LOGW(TAG, "已把 OC_FAULT_LIMIT 存入电源 NVM");
    }
    return ret;
}

esp_err_t psu_store_vout_default(void)
{
    if (!s.present) {
        return ESP_ERR_INVALID_STATE;
    }

    /* 先确认当前 0x21 的值确实是我们想要的（避免把没写成功的值存成默认） */
    float back = 0.0f;
    if (psu_read_vout_command(&back) == ESP_OK) {
        if (fabsf(back - s.vout_set) > 0.35f) {
            ESP_LOGW(TAG, "存储前校验不一致：0x21 回读 %.2fV，本地设定 %.2fV",
                     back, s.vout_set);
        }
        ESP_LOGI(TAG, "把 %.2fV 存入电源 NVM 作为用户默认值…", back);
    }

    /*
     * Store_user_code(0x17)：Write Byte，数据 = 要保存的命令码（0x21）。
     * 数据手册 p.22：“Changes the user default setting of a single register.”
     */
    esp_err_t ret = pmbus_write_byte(s.addr, PMBUS_CMD_STORE_USER_CODE,
                                     PMBUS_CMD_VOUT_COMMAND);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Store_user_code 失败：%s", esp_err_to_name(ret));
        s_extra.last_write_err = ret;
        return ret;
    }

    /* 电源写 NVM 需要时间，等它落盘再回读 */
    vTaskDelay(pdMS_TO_TICKS(300));

    ESP_LOGW(TAG, "已存入电源 NVM（掉电后上电将保持该电压）");
    s_extra.last_write_err = ESP_OK;
    return ESP_OK;
}

esp_err_t psu_restore_vout_default(void)
{
    if (!s.present) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Restore_user_code(0x18)：把该寄存器的"用户默认值"重新载入运行区 */
    esp_err_t ret = pmbus_write_byte(s.addr, PMBUS_CMD_RESTORE_USER_CODE,
                                     PMBUS_CMD_VOUT_COMMAND);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Restore_user_code 失败：%s", esp_err_to_name(ret));
        return ret;
    }
    vTaskDelay(pdMS_TO_TICKS(300));

    /*
     * ⚠️ 必须回读寄存器更新本地缓存。否则 s.vout_set 还停在旧值，
     *    屏幕/日志会显示"已恢复但数值没变"，看起来像命令失败了。
     *    （实测踩过：0x18 后电源实际已回到 24V，但缓存仍是 52V。）
     */
    float hw = 0.0f;
    if (psu_read_vout_command(&hw) == ESP_OK) {
        s.vout_set = hw;
    }
    psu_poll_now();
    ESP_LOGW(TAG, "已从用户默认值恢复电压：寄存器 %.2fV", s.vout_set);
    return ESP_OK;
}

esp_err_t psu_restore_factory(void)
{
    if (!s.present) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGW(TAG, "Restore_default_all：把电源所有参数恢复出厂值（危险）");
    esp_err_t ret = pmbus_send_byte(s.addr, PMBUS_CMD_RESTORE_DEFAULT_ALL);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Restore_default_all 失败：%s", esp_err_to_name(ret));
        return ret;
    }
    vTaskDelay(pdMS_TO_TICKS(500));
    psu_poll_now();
    return ESP_OK;
}

esp_err_t psu_clear_faults(void)
{
    if (!s.present) {
        return ESP_ERR_INVALID_STATE;
    }
    /* ⚠️ 顺序不能反：先读状态（记录到日志），再清，否则故障信息就丢了 */
    psu_read_status();
    char buf[192];
    psu_format_status(&s, buf, sizeof(buf));
    ESP_LOGW(TAG, "清故障前状态：%s", buf);

    esp_err_t ret = pmbus_send_byte(s.addr, PMBUS_CMD_CLEAR_FAULTS);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Clear_Faults 失败：%s", esp_err_to_name(ret));
        return ret;
    }
    ESP_LOGW(TAG, "已发送 Clear_Faults");
    vTaskDelay(pdMS_TO_TICKS(200));
    psu_poll_now();
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 文本化                                                              */
/* ------------------------------------------------------------------ */
const char *psu_state_name(psu_status_t st)
{
    switch (st) {
    case PSU_STATE_ABSENT: return "----";
    case PSU_STATE_OFF:    return "OFF";
    case PSU_STATE_ON:     return "ON";
    case PSU_STATE_WARN:   return "WARN";
    case PSU_STATE_FAULT:  return "FLT";
    default:               return "?";
    }
}

/*
 * 故障文字（按优先级）。
 *
 * 寄存器位定义（datasheet p.26-27，务必对照原表，搞反了会误报）：
 *
 *   Status-2 (0xD1 b0)  b7 PEC Error / b6 OC模式(配置) / b5 Invalid_Instruction /
 *                       b4 x / b3 OR'ing Test Failed / b2 n/a /
 *                       b1 Data_out_of_range / b0 Remote ON/OFF(引脚)
 *   Status-1 (0xD1 b1)  b7 OT模式(配置) / b6 OR'ing_Test_OK / b5 Internal_Fault /
 *                       b4 Shutdown / b3 Service LED / b2 External_Fault /
 *                       b1 LEDs_Test / b0 Output ON
 *   Alarm-3  (0xD2 b0)  b7 Interlock open / b6 Fuse fail / b5 PFC-DC comm /
 *                       b4 DC-I2C comm / b3 AC monitor comm / b2 x / b1 x /
 *                       b0 Or'ing fault
 *   Alarm-2  (0xD2 b1)  b7 FAN_Fault / b6 No_Primary / b5 Primary_OT /
 *                       b4 DC/DC_OT / b3 Vo<BUS(告警) / b2 Thermal sensor failed /
 *                       b1 Stby_out_of_limits(告警) / b0 Power_Delivery
 *   Alarm-1  (0xD2 b2)  b7 POWER LIMIT(告警) / b6 PRIMARY Fault / b5 OT_Shutdown /
 *                       b4 OT_Warning(告警) / b3 IN OVERCURRENT(告警) /
 *                       b2 OV_Shutdown / b1 VOUT_out_of_limits(告警) /
 *                       b0 VIN_out_of_limits(告警)
 */
bool psu_running_normally(const psu_state_t *st)
{
    if (!st->present || !st->output_on) {
        return false;
    }
    /* 实测电压要真的接近设定值（空载时 vout 应 ≈ vout_set） */
    if (st->vout_set < 1.0f) {
        return false;
    }
    const float err = fabsf(st->vout - st->vout_set);
    const float tol = (st->vout_set * 0.05f) + 1.0f;
    if (err > tol) {
        return false;
    }
    /* 过温是实时物理量，可以参考 */
    if (st->otw) {
        return false;
    }
    /*
     * ⚠️ 这里**故意不检查 STATUS_* / ALARM_* 的故障位**：
     *    它们全是粘滞的（置位后要保持到 clear_faults），一旦历史上有过
     *    欠压/过流，就会永久显示"故障"，即使电源此刻正在正常输出。
     *    判断"当前是否正常供电"只能看实测电压，不能看这些锁存位。
     *    （实测踩过：清故障前 78:08/79:2008/S1:95，但实际输出 24.1V 完全正常；
     *      clear 之后立刻全部归零 → 证实是历史记录而非当前状态。）
     */
    return true;
}

const char *psu_fault_text(const psu_state_t *st)
{
    if (!st->present)          return "NO LINK";

    /* ---- 硬故障 ---- */
    if (st->alarm3 & 0x80)     return "INTERLOCK OPEN";
    if (st->alarm3 & 0x40)     return "FUSE FAIL";
    if (st->alarm3 & 0x20)     return "PFC-DC COMM";
    if (st->alarm3 & 0x10)     return "DC-I2C COMM";
    if (st->alarm3 & 0x08)     return "AC MON COMM";
    if (st->alarm3 & 0x01)     return "ORING FAULT";
    if (st->alarm2 & 0x80)     return "FAN FAULT";
    if (st->alarm2 & 0x40)     return "NO PRIMARY";
    if (st->alarm2 & 0x20)     return "PRIMARY OT";
    if (st->alarm2 & 0x10)     return "DCDC OT";
    if (st->alarm2 & 0x04)     return "TEMP SENSOR FAIL";
    if (st->alarm2 & 0x01)     return "POWER DELIVERY";
    if (st->alarm1 & 0x40)     return "PRIMARY FAULT";
    if (st->alarm1 & 0x20)     return "OT SHUTDOWN";
    if (st->alarm1 & 0x04)     return "OV SHUTDOWN";
    if (st->status1 & 0x20)    return "INTERNAL FAULT";
    if (st->status1 & 0x10)    return "SHUTDOWN";
    if (st->status1 & 0x04)    return "EXTERNAL FAULT";
    if (st->st_byte & 0x20)    return "VOUT OV";
    if (st->st_byte & 0x10)    return "IOUT OC";
    if (st->st_byte & 0x08)    return "VIN UV";
    if (st->st_byte & 0x04)    return "OT FAULT";
    if (st->st_byte & 0x02)    return "CML ERROR";

    /* ---- 通讯故障（不关机） ---- */
    if (st->status2 & 0x20)    return "INVALID CMD";
    if (st->status2 & 0x08)    return "ORING TEST FAIL";
    if (st->status2 & 0x02)    return "DATA RANGE";

    /* ---- 告警（不关机） ---- */
    if (st->otw)               return "OT WARN";
    if (st->alarm1 & 0x80)     return "POWER LIMIT";
    if (st->alarm1 & 0x10)     return "OT WARN";
    if (st->alarm1 & 0x08)     return "IN OVERCURRENT";
    if (st->alarm1 & 0x02)     return "VOUT OOL";
    if (st->alarm1 & 0x01)     return "VIN OOL";
    if (st->alarm2 & 0x08)     return "VO BELOW BUS";
    if (st->alarm2 & 0x02)     return "STBY OOL";

    return "OK";
}

void psu_format_status(const psu_state_t *st, char *buf, size_t n)
{
    if (buf == NULL || n == 0) {
        return;
    }
    snprintf(buf, n,
             "%s 0x%02X %.2fV %.2fA %.0fW  Vin%.0fVac %.2fA  Tpfc%.0f Tsec%.0f  %s",
             psu_state_name(st->state), st->addr, st->vout, st->iout, st->pout,
             st->vin, st->iin, st->temp_pfc, st->temp_dc_sec, psu_fault_text(st));
}
