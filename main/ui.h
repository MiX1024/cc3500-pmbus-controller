#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "psu.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ui.h —— 320×240 ST7789 界面
 *
 * 交互（见 main.c 的状态机）：
 *   主页面：旋转 = 调电压（数值闪烁，进入编辑）；短按 = 确认写入；
 *           长按 = 进菜单
 *   菜单页：旋转 = 移动光标；短按 = 执行/进入；长按 = 返回
 *   详细页：长按/短按 = 返回
 *
 * 设计要点：屏幕只在**内容变化**时整屏刷新（内容签名比较），
 * 静态时不产生任何 SPI 流量，既不闪也不占 CPU。
 */

typedef enum {
    UI_PAGE_MAIN = 0,
    UI_PAGE_MENU,
    UI_PAGE_DETAIL,
    UI_PAGE_ILIMIT,      /* 限流（过流保护点）子页 */
} ui_page_t;

/* 菜单项（顺序即屏幕顺序，main.c 按它分发动作） */
typedef enum {
    UI_MENU_OUTPUT = 0,     /* 主输出 ON/OFF */
    UI_MENU_ILIMIT,         /* 进限流设置子页 */
    UI_MENU_CLEAR_FAULT,    /* 清故障 */
    UI_MENU_RESTART,        /* 关 2s 再开（重启整流器输出） */
    UI_MENU_SAVE_DEFAULT,   /* 把当前电压存入电源 NVM（掉电保持） */
    UI_MENU_REVERSE,        /* 编码器方向反转 */
    UI_MENU_DETAIL,         /* 进详细遥测页 */
    UI_MENU_BACK,           /* 返回 */
    UI_MENU_COUNT
} ui_menu_item_t;

/* 限流子页的项 */
typedef enum {
    UI_IL_STEP = 0,         /* 编码器步进（不加速，0.1A/格） */
    UI_IL_SAVE,             /* 存入电源 NVM（是/否） */
    UI_IL_BACK,             /* 返回 */
    UI_IL_COUNT
} ui_ilimit_item_t;

typedef struct {
    ui_page_t page;

    /* --- 编辑状态（主页面调电压 / 菜单里调步进） --- */
    bool     edit_active;      /* true = 数值闪烁中 */
    bool     edit_is_step;     /* true = 编辑的是步进值，false = 编辑电压 */
    int32_t  edit_mv;          /* 编辑中的值（mV） */

    /* --- 菜单 --- */
    int      menu_sel;
    bool     menu_edit;        /* 菜单里正在编辑数值 */

    /* --- 限流子页 ---
     * i_current 是"编辑中的电流值"（0.01A 为单位，避免浮点抖动）；
     * i_dirty 表示改过但还没下发到电源。 */
    int      il_sel;           /* 当前选中项 UI_IL_* */
    int32_t  il_ma100;         /* 编辑中的限流值，单位 0.01A */
    bool     il_dirty;         /* 改过、尚未写入电源 0x46 */

    /* --- 详细页 --- */
    int      detail_scroll;

    /* --- 提示条（一次性短消息，如 "SAVED 52.00V"） --- */
    char     toast[40];
    uint32_t toast_until_ms;

    /* --- 长按进度（0..100，画进度条提示即将进菜单） --- */
    uint8_t  hold_pct;

    /* --- 当前编码器步进（mV），让屏幕能提示"转快会加大步进" --- */
    int32_t  step_mv;
} ui_view_t;

void ui_init(void);

/* 渲染一帧。now_ms 用 esp_timer 毫秒，用于闪烁与 toast 计时。 */
void ui_render(const psu_state_t *psu, const ui_view_t *v, uint32_t now_ms);

/*
 * 暂停/恢复渲染。
 *
 * 为什么需要：截屏命令要花约 20 秒把 230KB 帧缓冲从串口吐出去。
 * 这段时间主循环仍在跑，每秒一次的遥测更新会触发全屏重绘，
 * **改写了正在往外传的帧缓冲** —— 存出来的图片就成了"好几帧拼起来"
 * 的样子（文字出现重影/半截）。加了这个开关，截屏期间冻结渲染即可。
 */
void ui_set_paused(bool paused);
bool ui_is_paused(void);

/* 设置一条 toast 提示（显示 1.5 秒） */
void ui_toast(ui_view_t *v, uint32_t now_ms, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/*
 * 调试钩子：强制切页（供串口 CLI 的 `page 0|1|2` 用）。
 * 只用于截图/验证，正常操作还是走编码器。
 * 实现在 main.c（它持有 s_view）。
 */
void app_force_page(int page);

#ifdef __cplusplus
}
#endif
