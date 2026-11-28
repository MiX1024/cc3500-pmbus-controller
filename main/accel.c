#include "accel.h"
#include "ec11.h"

#include <stdlib.h>

/*
 * 档位与速度的对应（dt = 相邻两格之间的时间，越小转得越快）：
 *
 *   dt <  75ms   -> 5000 mV/格   猛转，可以快速扫过 18~58V
 *   dt < 150ms   -> 1000 mV/格
 *   dt < 300ms   ->  500 mV/格
 *   dt >=300ms   ->  100 mV/格   慢转微调
 *
 * 迟滞用**对称的上/下边界**：
 *   从 N-1 升到 N ：dt <  UP[N]（= 名义边界 × 0.85，要求明显更快才升）
 *   从 N   降到 N-1：dt >  DN[N]（= 名义边界 × 1.15，要求明显更慢才降）
 *
 * ⚠️ 这里踩过一个坑：最初写成"升档要求 dt < 名义边界 × 0.8"，
 *    但候选档位本身已经是"dt 已低于名义边界"的结果，再乘 0.8 等于
 *    双重惩罚 —— dt=250ms（明明是 0.5V 档）永远升不上去，卡在 0.1V。
 *    必须用**当前档位到下一档**的边界来判断，才不会漏档。
 */
static const int32_t STEP_MV[4] = {
    ACCEL_STEP_MV_0, ACCEL_STEP_MV_1, ACCEL_STEP_MV_2, ACCEL_STEP_MV_3,
};

/* 名义边界：b[0] 不用，b[1]=300 b[2]=150 b[3]=75 */
#define B1 300
#define B2 150
#define B3  75

/* 升档上界（×0.85）与降档下界（×1.15），都按名义边界换算 */
static const uint32_t UP[4] = { 0xFFFFFFFF, (B1 * 85) / 100, (B2 * 85) / 100, (B3 * 85) / 100 };
static const uint32_t DN[4] = { 0xFFFFFFFF, (B1 * 115) / 100, (B2 * 115) / 100, (B3 * 115) / 100 };

/* 停手多久算"重新开始，回最慢档" */
#define IDLE_RESET_MS  600

void accel_reset(accel_t *a, uint32_t now_ms)
{
    a->rem_detents = 0;
    a->rem_mv = 0;
    a->t_last_ms = now_ms;
    a->tier = 0;
    a->inited = true;
}

int32_t accel_current_step_mv(const accel_t *a)
{
    return STEP_MV[a->tier & 3];
}

int32_t accel_step_mv(accel_t *a, int32_t raw_counts, uint32_t now_ms)
{
    if (!a->inited) {
        accel_reset(a, now_ms);
    }
    if (raw_counts == 0) {
        return 0;
    }

    /*
     * 把"计数"换算成"格"，但**保留余数**。
     * raw_counts 可能小于 4（慢转时每次轮询只有 1~3 个计数），
     * 必须攒着，等够一格再动。之前版本直接 /4 丢掉余数，
     * 导致慢转永远不动 —— 这是最影响手感的 bug。
     */
    a->rem_detents += raw_counts;
    const int32_t detents = a->rem_detents / EC11_COUNTS_PER_DETENT;
    a->rem_detents -= detents * EC11_COUNTS_PER_DETENT;
    if (detents == 0) {
        return 0;      /* 还没攒够一格 */
    }

    /* --- 决定档位 --- */
    const uint32_t dt = now_ms - a->t_last_ms;

    if (dt >= IDLE_RESET_MS) {
        a->tier = 0;                       /* 停手了，回最慢档 */
    } else if (labs((long)detents) >= 2) {
        a->tier = 3;                       /* 一次多格：轮询跟不上，按最快 */
    } else {
        /* 一路升到该去的档位（允许一次跨多档，否则 120ms 要好几格才追上） */
        while (a->tier < 3 && dt < UP[a->tier + 1]) {
            a->tier++;
        }
        /* 一路降到该去的档位 */
        while (a->tier > 0 && dt > DN[a->tier]) {
            a->tier--;
        }
    }

    const int32_t step = STEP_MV[a->tier];
    a->t_last_ms = now_ms;

    return detents * step;
}
