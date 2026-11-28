#pragma once

/*
 * psu.h —— CC3500AC52FB2 电源的业务层（PMBus 命令封装 + 遥测 + 安全钳位）
 *
 * 设计要点：
 *   - 所有写操作都会做**范围钳位**（输出电压 18..58V，FB2 机型），
 *     并且写后立刻回读校验，失败会重试并上报。
 *   - 遥测按 datasheet 要求**不超过 1 秒一次**（"Successive read backs ...
 *     should not be attempted at intervals faster than every one second"）。
 *   - 优先用厂商私有 Status_summary (0xD0) 一次拿 11 字节：
 *     Status-2/1、Alarm-3/2/1、Vout、Iout、Temp，省事务数。
 *   - 故障判断：**必须先读状态再 Clear_Faults**，否则会丢故障信息。
 */

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- PMBus 命令码（CC3500AC52FB2 支持的部分） ---------------- */
#define PMBUS_CMD_OPERATION            0x01
#define PMBUS_CMD_ON_OFF_CONFIG        0x02
#define PMBUS_CMD_CLEAR_FAULTS         0x03
#define PMBUS_CMD_WRITE_PROTECT        0x10
#define PMBUS_CMD_RESTORE_DEFAULT_ALL  0x12
#define PMBUS_CMD_STORE_USER_CODE      0x17
#define PMBUS_CMD_RESTORE_USER_CODE    0x18
#define PMBUS_CMD_VOUT_MODE            0x20
#define PMBUS_CMD_VOUT_COMMAND         0x21
#define PMBUS_CMD_VOUT_OV_FAULT_LIMIT  0x40
#define PMBUS_CMD_VOUT_OV_WARN_LIMIT   0x42
#define PMBUS_CMD_VOUT_UV_WARN_LIMIT   0x43
#define PMBUS_CMD_VOUT_UV_FAULT_LIMIT  0x44
#define PMBUS_CMD_IOUT_OC_FAULT_LIMIT  0x46
#define PMBUS_CMD_IOUT_OC_WARN_LIMIT   0x4A
#define PMBUS_CMD_OT_FAULT_LIMIT       0x4F
#define PMBUS_CMD_OT_WARN_LIMIT        0x51
#define PMBUS_CMD_VIN_OV_FAULT_LIMIT   0x55
#define PMBUS_CMD_STATUS_BYTE          0x78
#define PMBUS_CMD_STATUS_WORD          0x79
#define PMBUS_CMD_STATUS_VOUT          0x7A
#define PMBUS_CMD_STATUS_IOUT          0x7B
#define PMBUS_CMD_STATUS_INPUT         0x7C
#define PMBUS_CMD_STATUS_TEMPERATURE   0x7D
#define PMBUS_CMD_STATUS_CML           0x7E
#define PMBUS_CMD_READ_VIN             0x88
#define PMBUS_CMD_READ_IIN             0x89
#define PMBUS_CMD_READ_VOUT            0x8B
#define PMBUS_CMD_READ_IOUT            0x8C
#define PMBUS_CMD_READ_TEMP_PFC        0x8D
#define PMBUS_CMD_READ_TEMP_DC_PRI     0x8E
#define PMBUS_CMD_READ_TEMP_DC_SEC     0x8F
#define PMBUS_CMD_READ_PIN             0x97
#define PMBUS_CMD_MFR_ID               0x99
#define PMBUS_CMD_MFR_MODEL            0x9A
#define PMBUS_CMD_MFR_REVISION         0x9B
#define PMBUS_CMD_MFR_SERIAL           0x9E
/* 私有命令 */
#define PMBUS_CMD_STATUS_SUMMARY       0xD0   /* 11 字节：S2,S1,A3,A2,A1,V(2),I(2),T(2) */
#define PMBUS_CMD_STATUS_UNIT          0xD1   /* 2 字节：Status-2, Status-1 */
#define PMBUS_CMD_STATUS_ALARM         0xD2   /* 4 字节：Alarm-3..Alarm-1 */
#define PMBUS_CMD_READ_INPUT           0xD4   /* 5 字节：Vin(2), Pin(2) */
#define PMBUS_CMD_READ_FW_REV          0xD5
#define PMBUS_CMD_READ_RUN_TIMER       0xD6
#define PMBUS_CMD_STATUS_BUS           0xD7
#define PMBUS_CMD_TAKE_OVER_BUS        0xD8
#define PMBUS_CMD_READ_TEMP_EXHAUST    0xDA
#define PMBUS_CMD_READ_TEMP_INLET      0xDB

/* Operation(0x01) 只支持这两个值 */
#define PMBUS_OPERATION_OFF            0x00
#define PMBUS_OPERATION_ON             0x80

/* ---------------- 机型范围 ---------------- */
#define PSU_VOUT_MIN_V       18.0f    /* FB2: 18V */
#define PSU_VOUT_MAX_V       58.0f    /* FB2: 58V（FB 机型是 53V） */
#define PSU_VOUT_DEFAULT_V   52.0f
#define PSU_VOUT_DISPLAY_MAX 60.0f

/* 电压写入后的等待：datasheet 说响应时间 400~600ms */
#define PSU_VOUT_SETTLE_MS   450

/* 遥测周期（datasheet 要求 ≥1s） */
#define PSU_POLL_PERIOD_MS   1010

typedef enum {
    PSU_STATE_ABSENT = 0,   /* 总线上找不到电源 */
    PSU_STATE_OFF,          /* 通讯正常，主输出 OFF */
    PSU_STATE_ON,           /* 主输出 ON，正常 */
    PSU_STATE_WARN,         /* 有 warning（OTW / UV warn / OC warn 等） */
    PSU_STATE_FAULT,        /* 有 fault（可能已关机/锁定） */
} psu_status_t;

typedef struct {
    /* --- 链路 --- */
    bool     present;             /* 通讯是否正常 */
    uint8_t  addr;                /* 7 位地址 */
    uint32_t ok_count;            /* 累计成功轮询次数 */
    uint32_t err_count;           /* 累计失败轮询次数 */

    /* --- 身份 --- */
    char     mfr_id[16];          /* 0x99，6 字符 */
    char     mfr_model[20];       /* 0x9A，16 字符 */
    char     mfr_serial[20];      /* 0x9E */
    uint16_t vout_mode;           /* 0x20 原始值 */
    int8_t   vout_exp;            /* 输出电压指数（FB2 恒为 -9） */

    /* --- 遥测 --- */
    float    vout;                /* 输出电压 V */
    float    iout;                /* 输出电流 A */
    float    vin;                 /* 输入电压 VAC */
    float    iin;                 /* 输入电流 A */
    float    pin;                 /* 输入功率 W */
    float    pout;                /* 输出功率 W（vout*iout 计算） */
    float    temp_pfc;            /* 0x8D */
    float    temp_dc_pri;         /* 0x8E */
    float    temp_dc_sec;         /* 0x8F */
    float    temp_max;            /* 上面三者的最大值 */

    /* --- 设定值 --- */
    float    vout_set;            /* 目标电压（本地设定，NV 保存） */
    float    iout_limit;          /* 过流保护点 0x46（本地缓存，A） */
    bool     iout_limit_valid;    /* 是否已成功读到/写过 0x46 */

    /* --- 状态 --- */
    psu_status_t  state;
    psu_status_t  state_prev;
    uint8_t  st_byte;             /* 0x78 */
    uint16_t st_word;             /* 0x79 */
    uint8_t  status1, status2;    /* 0xD1 */
    uint8_t  alarm1, alarm2, alarm3;
    bool     output_on;           /* 主输出是否 ON */
    bool     fault_pin;           /* Fault# 位（STATUS_BYTE bit5 / 私有位） */
    bool     otw;                 /* 过温告警位 */
    bool     pg_ok;               /* POWER_GOOD# 未取反 = 正常 */

    /* --- 指数（线性格式解码用，可自校准） --- */
    int8_t   exp_iout, exp_vin, exp_pin, exp_temp;
    bool     exp_calibrated;      /* 是否已通过 V*I≈Pin 自校准 */

    /* --- 事件 --- */
    uint32_t last_ok_ms;          /* 最近成功轮询时刻（xTaskGetTickCount 毫秒） */
    uint32_t fault_events;        /* 累计进入 fault 次数 */
    uint8_t  cal_attempts;        /* 指数自动校准已尝试次数（防止空载时刷日志） */
} psu_state_t;

typedef struct {
    /* 上一次 poll 的耗时（us），供 UI/CLI 显示 */
    uint32_t poll_us;
    /* 最近一次写入结果 */
    esp_err_t last_write_err;
} psu_extra_t;

/* 初始化：扫地址 → 读身份/模式 → 首次遥测。成功返回 ESP_OK 且 s.present=true。 */
esp_err_t psu_init(void);

/* 强制重新探测（地址扫描 + 身份读取）。UI 上显示 OFFLINE 后每几秒调一次。 */
esp_err_t psu_reconnect(void);

/* 周期遥测（内部限速到 PSU_POLL_PERIOD_MS）。主循环里可以随便调。 */
void psu_poll(void);

/* 立刻做一次完整遥测（不受限速影响，CLI / 手动刷新用） */
esp_err_t psu_poll_now(void);

/* 取只读状态快照 */
const psu_state_t *psu_get(void);

/* 输出电压设定：从毫伏整数起步（避免 float 抖动），内部钳位到 [min,max]。
 * on_off=false 时只记录目标值不写电源（用于"编辑中"）。
 * 写入成功后回读校验；失败重试 3 次。 */
esp_err_t psu_set_vout_mv(int32_t mv, bool apply_now);
esp_err_t psu_set_vout(float volts, bool apply_now);

/* 主输出开关。ON 前会先确认当前设定电压（若从未写过 0x21，则不写，靠默认/Vprog）。 */
esp_err_t psu_output_on_off(bool on);
/* OFF 保持 ≥2s 再 ON（datasheet 的复位/重启要求） */
esp_err_t psu_restart(void);

/* 先读全部状态 → 再 Clear_Faults（顺序不能反，否则丢故障信息）。
 * 内部会把故障摘要写进日志缓冲。 */
esp_err_t psu_clear_faults(void);

/* 读全部状态寄存器（不写任何东西），结果进 s */
esp_err_t psu_read_status(void);

/* 先读电压设定寄存器回读值（0x21），用于校验 */
esp_err_t psu_read_vout_command(float *volts);

/* ---- 掉电保存（电源侧 NVM）----
 *
 * ⚠️ datasheet p.18 明确：
 *   "Non-volatile memory is used to store configuration settings. **Not all
 *    settings programmed into the device are automatically saved** into this
 *    non-volatile memory. Only those specifically identified as capable of
 *    being stored can be saved."
 *
 * 也就是说 Vout_command(0x21) 只是**易失的运行寄存器**：写进去立刻生效，
 * 但 AC 断电再上电就丢了，会回到 Vprog 引脚决定的默认值（本机 = 52V）。
 * 想让电源记住，必须显式发 Store_user_code(0x17)。
 *
 * 0x17 的语义（p.22）：
 *   "Store_user_code (0x17): Changes the user default setting of a single
 *    register."  —— 把某个寄存器当前值写进 NVM，成为"用户默认值"。
 * 参数就是**要保存的那个命令码**（这里是 0x21）。
 *
 * 注意这是写电源内部 NVM，Flash 有擦写寿命，**不要频繁调用**
 * （只在用户明确"存为默认"时调一次）。
 */
esp_err_t psu_store_vout_default(void);
esp_err_t psu_restore_vout_default(void);
/* 恢复出厂（0x12）—— 会把所有参数打回工厂值，慎用 */
esp_err_t psu_restore_factory(void);

/* ---- 输出电流：只有"过流保护点"，没有恒流设定值 ----
 *
 * ⚠️ 这台电源**没有 Iout_command**。命令总表里输出电流相关的只有：
 *   0x46 Iout_OC_fault_limit   —— 过流关断点（也是恒流区的电流值）
 *   0x4A Iout_OC_warn_limit    —— 过流告警点
 *   0x48 Iout_OC_LV_fault_limit— 过载时输出电压跌到多低才真关断
 *
 * datasheet p.23 原文：
 *   "Iout_OC_fault_limit (0x46): Sets the value at which the rectifier will
 *    **shut down** at High Line. ... **The Low Line level is not adjustable,
 *    it is set at 30A.**"
 * p.24 又说明机理：
 *   "The OC Fault limit sets **where current limit is set**. The rectifier
 *    actually shuts down below the LV fault limit setting."
 *
 * 所以它是"限流保护阈值"，不是"恒流源设定值"：
 * 负载超过设定值后电源会把电压拉低来限流，电压跌过 0x48 才真正关断。
 *
 * 可调范围（datasheet 调节范围表）：0 ~ 68 A（高线输入）。
 * 低线（100~120VAC）固定 30A，怎么写都不生效。
 */
esp_err_t psu_set_oc_fault_limit(float amps);
esp_err_t psu_read_oc_fault_limit(float *amps);
esp_err_t psu_set_oc_warn_limit(float amps);
esp_err_t psu_read_oc_warn_limit(float *amps);
/* 把当前 0x46 存进电源 NVM（0x17 参数=0x46） */
esp_err_t psu_store_oc_default(void);

/* ---- 线性格式 ----
 * Vout 是特例：16 位整型尾数，指数固定由 VOUT_MODE(0x20) 给出（FB2 = -9）。
 * 其余遥测量（Iout/Vin/Iin/Pin/Temp）：指数**编码在数据字的高 5 位**，
 * 用 psu_linear_decode_auto() 直接解，不要自己猜指数。 */
int32_t psu_vout_to_raw(float volts);
float   psu_raw_to_vout(int32_t raw);
float   psu_linear_to_float(uint16_t raw, int8_t exp);

/* 通用解码（给定指数） */
float   psu_linear_decode(uint16_t raw, int8_t exp);
/* 取出数据字里的 5 位二补码指数（bit15..11） */
int8_t  psu_linear_exp(uint16_t raw);
/* 自动解码（指数取自数据字）—— 遥测一律用这个 */
float   psu_linear_decode_auto(uint16_t raw);

/* 把 state 转成一行人类可读文字（中文/英文混排，用于日志与 CLI） */
void psu_format_status(const psu_state_t *s, char *buf, size_t n);
/* 故障位解析成短字符串（无故障返回 "OK"） */
const char *psu_fault_text(const psu_state_t *s);

/*
 * 是否"其实在正常工作，只是有粘滞的历史故障没清"。
 *
 * 为什么需要它：PMBus 的 STATUS/ALARM 寄存器是**粘滞的**，一旦置位就一直保持
 * 到 clear_faults。所以只要历史上出过一次欠压/过流，屏幕就会一直红着报
 * "SHUTDOWN"，即使电源此刻正在正常输出。
 *
 * 判据：输出已开 && 实测电压接近设定值(±5% 且 ±1V 内) && 无过温 && 无实时 OV/OC。
 * 满足就说明"在正常供电，只是有历史告警待清"，应该提示得温和一些。
 */
bool psu_running_normally(const psu_state_t *s);
/* state -> 3 字母状态名（屏幕用大写，如 "ON " "OFF" "FLT" "----"） */
const char *psu_state_name(psu_status_t st);

/* 读数合理性检查（历史遗留名字，现在不反推指数了） */
bool psu_try_calibrate_exponents(void);

#ifdef __cplusplus
}
#endif
