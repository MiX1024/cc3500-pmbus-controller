#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* EC11 引脚（与 ECA 项目一致） */
#define EC11_PIN_A     35
#define EC11_PIN_B     36
#define EC11_PIN_BTN   37

/* 计数：正交解码，每格(detent) = 4 个计数 */
#define EC11_COUNTS_PER_DETENT  4

/* 长按判定阈值（毫秒） */
#define EC11_LONG_PRESS_MS      1200

typedef enum {
    EC11_BTN_NONE = 0,
    EC11_BTN_SHORT,   /* 按下后 < EC11_LONG_PRESS_MS 就松开 */
    EC11_BTN_LONG,    /* 按住超过阈值（在仍按住时就触发，只触发一次） */
} ec11_btn_evt_t;

/*
 * 一次读取的旋转信息。
 *
 * 为什么不只返回计数：要做"转得快步进大、转得慢步进小"的加速，
 * 就必须知道**每格之间的时间间隔**。间隔在 ISR 里打时间戳最准
 * （主循环 15ms 轮询会把多格合并，算不出间隔）。
 */
typedef struct {
    int32_t  detents;      /* 自上次读取以来的格数（已含方向修正） */
    uint32_t interval_ms;  /* 最近两格之间的平滑间隔；0 = 无历史 */
} ec11_rotation_t;

void ec11_init(void);

/* 读取旋转（含方向修正与平滑间隔），读取后清零 */
void ec11_read(ec11_rotation_t *out);

/* 取出「已发生」的按键事件（读取后清除） */
ec11_btn_evt_t ec11_button_event(void);

bool ec11_button_down(void);
uint32_t ec11_button_hold_ms(void);

/* 方向修正：true = 反转（顺时针计数递减）。可在运行时改。 */
void ec11_set_invert(bool invert);
bool ec11_get_invert(void);

#ifdef __cplusplus
}
#endif
