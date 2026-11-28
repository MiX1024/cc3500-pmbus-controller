#pragma once

/*
 * settings.h —— 断电保持（NVS）
 *
 * 保存内容：
 *   - 电源 I²C 地址（扫描出来自动记住）
 *   - 输出电压设定（毫伏整数，避免 float 抖动）
 *   - 编码器每格步进（毫伏）
 *   - 遥测量的线性格式指数（自校准结果）
 *   - I²C 速率 / 内部上拉
 *   - 上电是否自动开输出
 *
 * ⚠️ 写 flash 只在「停止调节 2 秒后」做一次，避免编码器狂转时磨损 flash。
 */

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t  addr;            /* 电源 7 位地址，0 = 未确定 */
    int32_t  vout_mv;         /* 输出电压设定（mV），默认 52000 */
    int32_t  step_mv;         /* 编码器每格步进（mV），默认 100 */
    int8_t   exp_iout;
    int8_t   exp_vin;
    int8_t   exp_pin;
    int8_t   exp_temp;
    bool     exp_calibrated;
    uint32_t speed_hz;        /* I2C 速率 */
    bool     internal_pullup;
    bool     auto_on_boot;    /* 上电是否自动打开输出 */
    bool     enc_invert;      /* 编码器方向反转（顺时针=增 为 false） */
    uint16_t magic;
} settings_t;

#define SETTINGS_MAGIC   0xCC36   /* ⚠️ 改结构体字段后必须 +1，强制丢弃旧 blob */
#define SETTINGS_VER_KEY "ver"

/* 加载（不存在则写默认值）。必须在 nvs_flash_init() 之后调用。 */
esp_err_t settings_init(void);

const settings_t *settings_get(void);

/* 各字段的读改写 + 落盘 */
uint8_t  settings_get_addr(void);
void     settings_set_addr(uint8_t addr);
int32_t  settings_get_vout_mv(void);
void     settings_set_vout_mv(int32_t mv);
int32_t  settings_get_step_mv(void);
void     settings_set_step_mv(int32_t mv);
void     settings_set_exponents(int8_t iout, int8_t vin, int8_t pin, int8_t temp, bool calibrated);
uint32_t settings_get_speed(void);
void     settings_set_speed(uint32_t hz);
bool     settings_get_pullup(void);
void     settings_set_pullup(bool on);
bool     settings_get_auto_on_boot(void);
void     settings_set_auto_on_boot(bool on);
bool     settings_get_enc_invert(void);
void     settings_set_enc_invert(bool inv);

/* 恢复默认（不立即落盘） */
void settings_reset_defaults(void);

#ifdef __cplusplus
}
#endif
