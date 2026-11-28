#pragma once

/*
 * accel.h —— 编码器步进加速
 *
 * 需求：转得快步进大（单位 V），转得慢步进小（0.1V 级）。
 *
 * 做法（参考 mathertel/RotaryEncoder 的 AcceleratedRotator 与
 * ClickEncoder 的加速器思路，但用**带迟滞的阈值表**，避免在档位
 * 边界上反复抖动）：
 *
 *   两格之间的时间间隔 dt  →  档位  →  每格步进
 *     dt >= 300ms     慢        0.1 V   （一档 100mV，微调）
 *     150 <= dt < 300 中慢      0.5 V
 *     75  <= dt < 150 中快      1   V
 *     dt < 75ms       快        5   V   （可以快速扫过 18~58V）
 *     一次读到 >=2 格  直接按最快档（轮询已经跟不上，说明在猛转）
 *
 * ⚠️ 关键设计点：
 *  - **必须保留不足一格的余数**。主循环 15ms 轮询一次，慢转时每次可能
 *    只有 1~2 个计数（一格=4 计数），整除会把它丢掉 —— 表现就是
 *    "慢慢转没反应，快了才动"。这是之前版本的实bug。
 *  - **迟滞**：升档要求 dt 明显小于阈值（×0.8），降档要求明显大于
 *    阈值（×1.25），否则 dt 在 300ms 附近抖动时步进会 0.1/0.5 反复跳。
 *  - **停手复位**：超过 600ms 没有新格，下次按最慢档重新开始。否则
 *    "猛转到位再松手微调" 会突然跳 5V。
 */

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 档位步进（毫伏）。改这里就能改手感。 */
#define ACCEL_STEP_MV_0     100    /* 0.1V — 慢转微调 */
#define ACCEL_STEP_MV_1     500    /* 0.5V */
#define ACCEL_STEP_MV_2    1000    /* 1V   */
#define ACCEL_STEP_MV_3    5000    /* 5V   — 猛转快扫 */

typedef struct {
    int32_t  rem_detents;    /* 不足一格的余数（单位：格，其实恒为 0） */
    int32_t  rem_mv;         /* 不够一个步进时攒着的毫伏 */
    uint32_t t_last_ms;      /* 上次输出步进的时刻 */
    uint8_t  tier;           /* 当前档位 0..3 */
    bool     inited;
} accel_t;

void accel_reset(accel_t *a, uint32_t now_ms);

/* 输入自上次读取以来的原始计数（不是格数！），返回要加的毫伏（带符号）。
 * 返回值已经乘好方向、取好档位。调用方直接 edit_mv += 返回值 即可。 */
int32_t accel_step_mv(accel_t *a, int32_t raw_counts, uint32_t now_ms);

/* 当前档位对应的步进值（毫伏，正数），用于显示 */
int32_t accel_current_step_mv(const accel_t *a);

#ifdef __cplusplus
}
#endif
