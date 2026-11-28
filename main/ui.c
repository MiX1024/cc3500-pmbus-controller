#include "ui.h"
#include "st7789.h"
#include "pmbus.h"
#include "psu.h"
#include "settings.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "ui";

/* ================================================================== */
/* 配色                                                               */
/* ================================================================== */
/*
 * 廉价 TN 屏的视角偏差会让**色相**严重漂移，但亮度基本可信。
 * 所以：状态不能只靠颜色区分，必须"颜色 + 位置/形状/文字"双编码。
 * 值一律白色（亮度最高、最稳），颜色只留给状态和可编辑提示。
 */
#define C_BG        0x0000
/*
 * ⚠️ 不再用"整条深灰底"做状态栏和选中行。
 * 之前顶部一条 C_HEAD 灰带 + 菜单选中行又一条灰带，两条同色调的宽带
 * 在廉价 TN 屏上对比度低、边界发糊，看起来"很晕"。
 * 现在改成：**纯黑底 + 1px 细线分隔 + 左侧 4px 青色竖条**表示选中。
 * 黑底最干净，细线只做分区，青色竖条只指"当前项"——三者职责不重叠。
 */
#define C_HEAD      0x0000   /* 状态栏不再填充，与背景同色（保留名字免得改太多） */
#define C_RULE      0x2945   /* 1px 分隔线：暗灰，够看见又不抢眼 */
#define C_LABEL     0x8410   /* 标签/单位：50% 灰 */
#define C_VALUE     0xFFFF   /* 测量值：白 */
#define C_SETPT     0x07FF   /* 青色：可编辑设定值 / 选中标记（唯一用青色的地方） */
#define C_OK        0x07E0
#define C_WARN      0xFFE0   /* 用纯黄而不是橙：TN 上橙色亮度余量不足 */
#define C_FAULT     0xF800
#define C_EDIT_BG   0x07FF   /* 编辑态：青色填充 + 黑字（反显，不闪没了） */

/* ================================================================== */
/* 布局：全部由字体度量推导，杜绝"文字压住下一行"                      */
/* ================================================================== */
/*
 * 5x7 字库：字符格 6*scale 宽 × 8*scale 高。
 *
 * ⚠️ 之前的 bug：field() 在 y 画 8px 标签、在 y+9 画 16px 数值，
 *    实际占 y..y+24（25px），但行距只有 20~22px —— 每行的数值底部
 *    都被下一行的标签盖掉 4~6px。OTW 盖住 30C、PG# OK 压住 PIN 48W
 *    都是这个原因。
 *    现在所有纵向位置都由下面这些宏算出来，不再手写魔数。
 */
#define LH(scale)     (8 * (scale))          /* 一行文字的高度 */
#define PAIR_H(sv)    (LH(1) + 2 + LH(sv))   /* 标签+数值 占用的总高 */
#define PITCH(sv)     (PAIR_H(sv) + 6)       /* 相邻两组的行距 */

/* 顶部状态条 */
#define HEAD_Y        0
#define HEAD_H        18
#define HEAD_TEXT_Y   5

/* 设定值（主角） */
#define SET_LABEL_Y   22
#define SET_VALUE_Y   32
#define SET_SCALE     5
#define SET_VALUE_H   LH(SET_SCALE)          /* 40 */

/* 主读数（VOUT / IOUT） */
#define RD_LABEL_Y    (SET_VALUE_Y + SET_VALUE_H + 8)      /* 80 */
#define RD_VALUE_Y    (RD_LABEL_Y + LH(1) + 2)            /* 90 */
#define RD_SCALE      3
#define RD_VALUE_H    LH(RD_SCALE)                         /* 24 */

/* 次读数（POUT / TEMP / MODE） */
#define SUB_LABEL_Y   (RD_VALUE_Y + RD_VALUE_H + 8)       /* 122 */
#define SUB_VALUE_Y   (SUB_LABEL_Y + LH(1) + 2)           /* 132 */
#define SUB_SCALE     2
#define SUB_VALUE_H   LH(SUB_SCALE)                        /* 16 */

/* 故障条 */
#define BANNER_Y      (SUB_VALUE_Y + SUB_VALUE_H + 8)     /* 156 */
#define BANNER_H      22

/* 输入侧（底部三级信息，填满 240px 屏的下半部分） */
#define IN_LABEL_Y    (BANNER_Y + BANNER_H + 6)           /* 184 */
#define IN_VALUE_Y    (IN_LABEL_Y + LH(1) + 2)            /* 192 */
#define IN_SCALE      2

/* 操作提示 */
#define HINT_Y        216

/* Toast 覆盖提示行（转瞬即逝的消息优先于常驻提示） */
#define TOAST_Y       HINT_Y

/* 长按进度条 */
#define HOLD_BAR_Y    230

/* 列 x 坐标 */
#define COL1_X        8
#define COL2_X        118
#define COL3_X        228

/* 闪烁周期（编辑态反显切换） */
#define EDIT_FLASH_MS 450

static char s_last_sig[640];
static bool s_first = true;

/* ================================================================== */
/* 基础绘制                                                           */
/* ================================================================== */
static inline uint16_t state_color(psu_status_t st)
{
    switch (st) {
    case PSU_STATE_ON:    return C_OK;
    case PSU_STATE_OFF:   return C_LABEL;
    case PSU_STATE_WARN:  return C_WARN;
    case PSU_STATE_FAULT: return C_FAULT;
    default:              return C_FAULT;
    }
}

/*
 * ⚠️ 为什么所有文字函数都要带 bg 参数：
 *
 * st7789_draw_char() 是"点阵填空"实现 —— 每个字符格是 6×8 像素，
 * 笔画位置画 fg，其余位置画 bg。如果在一整块深灰底（C_HEAD）上
 * 用 C_BG（黑）当 bg 写字，每个字符格就会出现一个**黑色方块**，
 * 看起来像"字后面有黑块"。顶部状态条、菜单选中行都踩过这个坑。
 *
 * 规则：**文字函数的 bg 必须等于它所在底面的颜色**。
 *   - 黑底上写字      -> text()
 *   - 深灰条/选中行上 -> text_on(..., C_HEAD)
 *   - 故障条/编辑反显 -> text_on(..., 条的颜色)
 */
static void text(int x, int y, const char *s, uint16_t fg, int scale)
{
    st7789_draw_text(x, y, s, fg, C_BG, scale);
}

/* 在指定底色的色块上写字（bg 必须与块一致，否则出黑块） */
static void text_on(int x, int y, const char *s, uint16_t fg, uint16_t bg, int scale)
{
    st7789_draw_text(x, y, s, fg, bg, scale);
}

/* 黑色底面上的右对齐 */
static void text_right(int x_right, int y, const char *s, uint16_t fg, int scale)
{
    text(x_right - st7789_text_width(s, scale), y, s, fg, scale);
}


/* 标签（小灰字，黑底） */
static void label(int x, int y, const char *s)
{
    text(x, y, s, C_LABEL, 1);
}

/*
 * 标签 + 数值。占位高度严格等于 PAIR_H(scale)，调用方按 PITCH(scale)
 * 安排纵向位置就不会重叠。
 */
static void pair(int x, int y, const char *lab, const char *val,
                 uint16_t fg, int scale)
{
    label(x, y, lab);
    text(x, y + LH(1) + 2, val, fg, scale);
}

/* ================================================================== */
/* 顶部状态条                                                         */
/* ================================================================== */
/*
 * 纯黑底 + 下方 1px 细线。不填充灰带 —— 灰带在 TN 屏上会和背景糊成
 * 一片，而且和菜单选中行形成"两条灰带"，看着晕。
 *
 * ⚠️ 左侧标题由调用方给（"CC3500AC52FB2" / "MENU" / "DETAIL"）。
 *    之前三个页面各自写标题，但 draw_main/draw_menu/draw_detail 都是
 *    在 ui_render 里先调 draw_header 再画本页内容 —— 结果菜单页又画了
 *    一遍 "MENU"，只覆盖掉前面 4 个字符，"CC3500AC52FB2" 的残余
 *    "00AC52FB2" 留在屏幕上，成了 "MENU00AC52FB2"。
 *    现在标题只在这里画一次。
 */
static void draw_header(const psu_state_t *p, const char *title, const char *right_text)
{
    text(2, HEAD_TEXT_Y, title, C_LABEL, 1);
    st7789_fill_rect(0, HEAD_H - 1, ST7789_WIDTH, 1, C_RULE);

    if (right_text) {
        text_right(ST7789_WIDTH - 4, HEAD_TEXT_Y, right_text, C_LABEL, 1);
        return;
    }

    char buf[24];
    if (!p->present) {
        text_right(ST7789_WIDTH - 4, HEAD_TEXT_Y, "NO LINK", C_FAULT, 1);
        return;
    }

    /* 右侧：输出状态 + 地址（颜色 + 文字双编码，不靠颜色单打独斗） */
    snprintf(buf, sizeof(buf), "0x%02X", p->addr);
    text_right(ST7789_WIDTH - 4, HEAD_TEXT_Y, p->output_on ? "ON" : "OFF",
               p->output_on ? C_OK : C_LABEL, 1);
    text_right(ST7789_WIDTH - 32, HEAD_TEXT_Y, buf, C_LABEL, 1);
}

/* ================================================================== */
/* 主页面                                                             */
/* ================================================================== */
static void draw_main(const psu_state_t *p, const ui_view_t *v, uint32_t now_ms)
{
    char buf[48];

    /* ---------- 设定电压（主角） ---------- */
    const int32_t shown_mv = v->edit_active ? v->edit_mv
                                             : (int32_t)lroundf(p->vout_set * 1000.0f);
    snprintf(buf, sizeof(buf), "%d.%02d",
             (int)(shown_mv / 1000), (int)((shown_mv % 1000) / 10));

    label(COL1_X, SET_LABEL_Y, v->edit_active ? "SET  (EDITING)" : "SET");

    /* 右侧显示当前步进：转快了会变成 0.5V / 1V / 5V，用户能感知到
     * ⚠️ 必须用**独立的缓冲区**。之前这里复用了 buf，把已经格式化好的
     *    设定值字符串冲掉了，结果 40px 大字显示成 "STEP 100 mV"。 */
    if (v->step_mv > 0) {
        char stepbuf[24];
        snprintf(stepbuf, sizeof(stepbuf), "STEP %ld mV", (long)v->step_mv);
        text_right(ST7789_WIDTH - 6, SET_LABEL_Y, stepbuf,
                   v->edit_active ? C_SETPT : C_LABEL, 1);
    }

    const int num_w = st7789_text_width(buf, SET_SCALE);
    const int unit_w = st7789_text_width("V", 3);
    const int total_w = num_w + 10 + unit_w;
    const int x_num = (ST7789_WIDTH - total_w) / 2;

    if (v->edit_active && (((now_ms / EDIT_FLASH_MS) % 2) == 1)) {
        /*
         * 编辑态用**反显**而不是"整个消失"：
         * 40px 的大字忽隐忽现很累眼，而且会短暂看不到当前值。
         * 反显（青底黑字）一样醒目，且数字始终可见。
         */
        st7789_fill_rect(x_num - 6, SET_VALUE_Y - 4,
                         num_w + 12, SET_VALUE_H + 8, C_EDIT_BG);
        text_on(x_num, SET_VALUE_Y, buf, C_BG, C_EDIT_BG, SET_SCALE);
    } else {
        text(x_num, SET_VALUE_Y, buf, C_SETPT, SET_SCALE);
    }
    text(x_num + num_w + 10, SET_VALUE_Y + SET_VALUE_H - LH(3), "V", C_SETPT, 3);

    /* 分隔线 */
    st7789_fill_rect(0, RD_LABEL_Y - 6, ST7789_WIDTH, 1, C_RULE);

    /* ---------- 主读数：VOUT / IOUT ---------- */
    snprintf(buf, sizeof(buf), "%.2f", p->vout);
    pair(COL1_X, RD_LABEL_Y, "VOUT  V", buf, C_VALUE, RD_SCALE);

    snprintf(buf, sizeof(buf), "%.2f", p->iout);
    pair(COL2_X + 20, RD_LABEL_Y, "IOUT  A", buf, C_VALUE, RD_SCALE);

    /* ---------- 次读数：POUT / TEMP / MODE ---------- */
    snprintf(buf, sizeof(buf), "%.0f", p->pout);
    pair(COL1_X, SUB_LABEL_Y, "POUT  W", buf, C_VALUE, SUB_SCALE);

    snprintf(buf, sizeof(buf), "%.0f", p->temp_max);
    pair(COL2_X, SUB_LABEL_Y, "TEMP  C", buf,
         (p->temp_max > 95.0f) ? C_FAULT : ((p->temp_max > 80.0f) ? C_WARN : C_VALUE),
         SUB_SCALE);

    /* MODE：CV/CC 判断——输出端电压接近设定值就是 CV，明显偏低就是 CC */
    const bool cc = (p->vout > 1.0f) && (p->vout < p->vout_set * 0.9f);
    snprintf(buf, sizeof(buf), "%s", !p->output_on ? "--" : (cc ? "CC" : "CV"));
    pair(COL3_X + 8, SUB_LABEL_Y, "MODE", buf,
         !p->output_on ? C_LABEL : (cc ? C_WARN : C_OK), SUB_SCALE);

    /* ---------- 故障条 ----------
     * 这里只放一句人能读懂的话。寄存器 hex 移到详情页 ——
     * 它每帧都在变，会把 build_sig 的去重完全废掉，逼着屏幕一直全刷。
     *
     * 正常时**不铺色带**（整条绿底会很吵，而且和上面两条灰带一个毛病）；
     * 只有异常才整条填充 —— 那时候就是要抢眼。
     */
    /*
     * ⚠️ 关键：STATUS/ALARM 是**粘滞**的，一旦历史上有过欠压/过流就永久置位，
     *    直到 clear_faults。若直接拿它决定颜色，电源明明在正常输出 24V，
     *    屏幕却整条红底写 "SHUTDOWN"，完全误导（实测踩过）。
     *
     *    所以分三种情况：
     *      1) 实测在正常供电、只是有历史告警 -> 绿字 "OK (HIST FAULT)"
     *      2) 真的有问题（电压对不上 / 过温 / 离线）-> 整条红/黄填充
     *      3) 完全正常且无历史            -> 绿字 "SYSTEM OK"
     */
    const char *ft = psu_fault_text(p);
    const bool no_fault = (strcmp(ft, "OK") == 0);
    const bool running_ok = psu_running_normally(p);

    char banner[44];
    uint16_t fg, bg;
    bool fill = false;

    if (!p->present) {
        snprintf(banner, sizeof(banner), "PSU NOT RESPONDING");
        fg = C_VALUE; bg = C_FAULT; fill = true;
    } else if (no_fault) {
        snprintf(banner, sizeof(banner), "SYSTEM OK");
        fg = C_OK; bg = C_BG;
    } else if (running_ok) {
        /* 在正常工作，但有粘滞的历史告警没清 —— 用黄色警示而非红色报死 */
        snprintf(banner, sizeof(banner), "OK  (FAULT LATCHED - PRESS CLEAR)");
        fg = C_WARN; bg = C_BG;
    } else {
        snprintf(banner, sizeof(banner), "%s", ft);
        fg = C_VALUE; bg = (p->state == PSU_STATE_FAULT) ? C_FAULT : C_WARN;
        fill = true;
    }

    if (fill) {
        st7789_fill_rect(0, BANNER_Y, ST7789_WIDTH, BANNER_H, bg);
        text_on(10, BANNER_Y + 3, banner, fg, bg, SUB_SCALE);
    } else {
        st7789_fill_rect(0, BANNER_Y + 2, 4, BANNER_H - 4, fg);
        text(12, BANNER_Y + 3, banner, fg, SUB_SCALE);
    }

    /* ---------- 输入侧（底部） ---------- */
    snprintf(buf, sizeof(buf), "%.0f", p->vin);
    pair(COL1_X, IN_LABEL_Y, "VIN  V", buf, C_VALUE, IN_SCALE);

    snprintf(buf, sizeof(buf), "%.0f", p->pin);
    pair(COL2_X, IN_LABEL_Y, "PIN  W", buf, C_VALUE, IN_SCALE);

    /* 效率：空载时 pout=0，显示 0% 会误导（看着像故障）。
     * 负载太轻时显示 "--" 更诚实。 */
    if (p->pout < 5.0f || p->pin < 10.0f) {
        snprintf(buf, sizeof(buf), "--");
    } else {
        snprintf(buf, sizeof(buf), "%.0f%%", 100.0f * p->pout / p->pin);
    }
    pair(COL3_X + 8, IN_LABEL_Y, "EFF", buf, C_VALUE, IN_SCALE);

    /* ---------- 操作提示 ---------- */
    text(6, HINT_Y, "ROT=ADJ  PRESS=SET  HOLD=MENU", C_LABEL, 1);
}

/* ================================================================== */
/* 菜单页                                                             */
/* ================================================================== */
static void draw_menu(const psu_state_t *p, const ui_view_t *v, uint32_t now_ms)
{

    static const char *names[UI_MENU_COUNT] = {
        "OUTPUT", "ILIMIT", "CLEAR FAULT", "RESTART",
        "SAVE DEFAULT", "REVERSE KNOB", "DETAIL", "BACK"
    };

    /*
     * 选中行：**不填充整条色带**，只画左侧 4px 青色竖条 + 文字变青色。
     * 整条填充在 TN 屏上对比低，两条叠一起更糊；竖条定位清楚又不抢眼。
     *
     * 8 项 × 24px：28 + 7*24 = 196，+20 = 216 = HINT_Y，刚好放得下。
     * （行距必须随项数收紧：6 项时 30px、7 项 26px、现在 8 项 24px。）
     */
    const int y0 = 28;
    const int step = 24;
    for (int i = 0; i < UI_MENU_COUNT; i++) {
        const int y = y0 + i * step;
        const bool sel = (i == v->menu_sel);
        if (sel) {
            st7789_fill_rect(0, y - 3, 4, 22, C_SETPT);
        }
        text(12, y, names[i], sel ? C_SETPT : C_VALUE, SUB_SCALE);

        char vbuf[16];
        vbuf[0] = '\0';
        if (i == UI_MENU_OUTPUT) {
            snprintf(vbuf, sizeof(vbuf), "%s", p->output_on ? "ON" : "OFF");
        } else if (i == UI_MENU_ILIMIT) {
            /* 菜单里直接显示当前限流值，一眼可读 */
            if (p->iout_limit_valid) {
                snprintf(vbuf, sizeof(vbuf), "%.1fA", p->iout_limit);
            } else {
                snprintf(vbuf, sizeof(vbuf), "--");
            }
        } else if (i == UI_MENU_SAVE_DEFAULT ||
                   i == UI_MENU_CLEAR_FAULT ||
                   i == UI_MENU_RESTART) {
            snprintf(vbuf, sizeof(vbuf), ">");
        } else if (i == UI_MENU_REVERSE) {
            snprintf(vbuf, sizeof(vbuf), "%s", settings_get_enc_invert() ? "REV" : "NORM");
        } else if (i == UI_MENU_DETAIL) {
            snprintf(vbuf, sizeof(vbuf), ">");
        }
        if (vbuf[0]) {
            text_right(ST7789_WIDTH - 10, y, vbuf,
                       sel ? C_SETPT : C_LABEL, SUB_SCALE);
        }
    }

    text(6, HINT_Y, "ROT=Move  Press=OK  Hold=Back", C_LABEL, 1);
    (void)now_ms;
}

/* ================================================================== */
/* 限流子页                                                           */
/* ================================================================== */
/*
 * 显示的是"过流保护点"，不是恒流设定值。
 *
 * ⚠️ 必须写清楚这是保护阈值，否则用户会以为设了 20A 就是"恒流 20A"。
 *    实际行为：负载超过 20A 后电源拉低电压限流，电压跌过 0x48 才关断。
 *
 * 布局（240px 预算）：
 *   18  header
 *   22  SET LIMIT 标签（8）
 *   32  大字号 68.0 A（40）→ 到 72
 *   80  分隔线
 *   84  当前 0x46 回读 / 步进（26）→ 到 110
 *   114 分隔线
 *   120 三项列表，22px 行距 → 到 186
 *   190 语义说明两行（8+8）
 *   216 操作提示
 */
static void draw_ilimit(const psu_state_t *p, const ui_view_t *v, uint32_t now_ms)
{
    char buf[48];

    /* ---------- 大字号电流值 ---------- */
    label(COL1_X, SET_LABEL_Y, v->il_dirty ? "SET LIMIT  *  UNAPPLIED" : "SET LIMIT");

    const int32_t ma100 = v->il_ma100;               /* 0.01A 单位 */
    snprintf(buf, sizeof(buf), "%.1f", (double)ma100 / 100.0);

    const int num_w = st7789_text_width(buf, SET_SCALE);
    const int unit_w = st7789_text_width("A", 3);
    const int total_w = num_w + 10 + unit_w;
    const int x_num = (ST7789_WIDTH - total_w) / 2;

    /* 编辑中（有未下发的修改）就反显，提示"还没写进电源" */
    if (v->il_dirty && (((now_ms / EDIT_FLASH_MS) % 2) == 1)) {
        st7789_fill_rect(x_num - 6, SET_VALUE_Y - 4,
                         num_w + 12, SET_VALUE_H + 8, C_EDIT_BG);
        text_on(x_num, SET_VALUE_Y, buf, C_BG, C_EDIT_BG, SET_SCALE);
    } else {
        text(x_num, SET_VALUE_Y, buf, C_SETPT, SET_SCALE);
    }
    text(x_num + num_w + 10, SET_VALUE_Y + SET_VALUE_H - LH(3), "A", C_SETPT, 3);

    st7789_fill_rect(0, 78, ST7789_WIDTH, 1, C_RULE);

    /* ---------- 当前 0x46 回读 + 步进 ---------- */
    snprintf(buf, sizeof(buf), "%.1f", p->iout_limit_valid ? p->iout_limit : 0.0);
    pair(COL1_X, 84, "PSU 0x46 NOW  A", buf, C_VALUE, SUB_SCALE);
    pair(COL2_X, 84, "STEP", "0.1 A", C_VALUE, SUB_SCALE);

    st7789_fill_rect(0, 112, ST7789_WIDTH, 1, C_RULE);

    /* ---------- 三项列表（左侧青竖条表示选中） ---------- */
    static const char *items[UI_IL_COUNT] = {
        "EDIT VALUE", "SAVE TO PSU NVM", "BACK"
    };
    const int y0 = 120;
    const int step = 22;
    for (int i = 0; i < UI_IL_COUNT; i++) {
        const int y = y0 + i * step;
        const bool sel = (i == v->il_sel);
        if (sel) {
            st7789_fill_rect(0, y - 3, 4, 20, C_SETPT);
        }
        text(12, y, items[i], sel ? C_SETPT : C_VALUE, SUB_SCALE);
        if (i == UI_IL_SAVE) {
            /* 明确提示"会写电源 Flash"，别让人误按 */
            text_right(ST7789_WIDTH - 10, y, "NVM", sel ? C_SETPT : C_LABEL, 1);
        }
    }

    /* ---------- 语义说明（防止误解成恒流源） ---------- */
    text(6, 190, "OVER LIMIT: VOUT IS PULLED DOWN", C_WARN, 1);
    text(6, 202, "RANGE 0-68A  HIGH-LINE ONLY", C_LABEL, 1);

    /* ---------- 操作提示 ---------- */
    text(6, HINT_Y, "ROT=ADJ  PRESS=ACT  HOLD=BACK", C_LABEL, 1);
}

/* ================================================================== */
/* 详情页                                                             */
/* ================================================================== */
/*
 * ⚠️ 单列放不下：需要 11 行 × 22px = 242px，超出一屏。
 *    改成两栏（左：输入侧 + 温度；右：型号 + 设定 + 寄存器）。
 *
 * 宽度预算（scale 2 => 每字符 12px）：
 *   左栏 x=6   ，到 x=160 之前 => 最多 12 字符
 *   右栏 x=160 ，到 x=320       => 最多 13 字符
 *   "CC3500AC52FB2" 正好 13 字符 = 156px，160+156=316 < 320，刚好放得下。
 *   之前右栏用 168 就溢出了 4px。
 */
static void draw_detail(const psu_state_t *p, const ui_view_t *v, uint32_t now_ms)
{
    char buf[48];
    pmbus_stats_t st;
    pmbus_get_stats(&st);


    const int pitch = LH(2) + 6;      /* 22 */
    int yl = 24;
    int yr = 24;
    const int XL = 6;
    const int XR = 160;

    /* ---------- 左栏：输入侧 + 温度 ---------- */
    #define L(fmt, ...) do { \
        snprintf(buf, sizeof(buf), fmt, ##__VA_ARGS__); \
        text(XL, yl, buf, C_VALUE, 2); \
        yl += pitch; \
    } while (0)

    L("VIN %3.0f V", p->vin);
    L("IIN %5.2f A", p->iin);
    L("PIN %4.0f W", p->pin);
    if (p->pout >= 5.0f && p->pin >= 10.0f) {
        L("EFF %3.0f%%", 100.0f * p->pout / p->pin);
    } else {
        L("EFF  --");
    }
    /* 三路温度用 scale 1 一行放完：17 字符 × 6px = 102px，稳稳在左栏内。
     * 用 scale 2 的话 "PFC31 PRI34 SEC34" 有 17 字符 = 204px，一定压到右栏。 */
    snprintf(buf, sizeof(buf), "PFC%2.0f  PRI%2.0f  SEC%2.0f",
             p->temp_pfc, p->temp_dc_pri, p->temp_dc_sec);
    text(XL, yl, buf, C_VALUE, 1);
    yl += LH(1) + 8;
    #undef L

    /* ---------- 右栏：身份 + 设定 + 寄存器 ---------- */
    #define R(fmt, ...) do { \
        snprintf(buf, sizeof(buf), fmt, ##__VA_ARGS__); \
        text(XR, yr, buf, C_VALUE, 2); \
        yr += pitch; \
    } while (0)

    R("%s", p->mfr_model[0] ? p->mfr_model : "-");
    R("%s", p->mfr_serial[0] ? p->mfr_serial : "-");
    R("CMD %5.2f V", p->vout_set);
    R("RAW %04X E%+d", (unsigned)(uint16_t)psu_vout_to_raw(p->vout_set), p->vout_exp);
    R("78:%02X 79:%04X", p->st_byte, p->st_word);
    R("S1:%02X S2:%02X", p->status1, p->status2);
    R("A3:%02X A2:%02X", p->alarm3, p->alarm2);
    #undef R

    /* ---------- 底部：总线统计（用 scale 1，全宽，不会撞车） ---------- */
    const int y_bus = (yl > yr ? yl : yr) + 2;
    snprintf(buf, sizeof(buf), "BUS tx%lu rx%lu pec%lu nack%lu",
             (unsigned long)st.tx, (unsigned long)st.rx,
             (unsigned long)st.pec_err, (unsigned long)st.nack);
    text(6, y_bus, buf, C_LABEL, 1);

    text(6, HINT_Y, "PRESS OR HOLD TO GO BACK", C_LABEL, 1);
    (void)v;
    (void)now_ms;
}

/* ================================================================== */
/* Toast / 长按进度                                                   */
/* ================================================================== */
static void draw_toast(const ui_view_t *v, uint32_t now_ms)
{
    if (v->toast[0] == '\0' || now_ms > v->toast_until_ms) {
        return;
    }
    /* toast 也用"细线 + 竖条"，不填充整条 */
    st7789_fill_rect(0, TOAST_Y, ST7789_WIDTH, 1, C_RULE);
    st7789_fill_rect(0, TOAST_Y + 3, 4, 16, C_SETPT);
    text(12, TOAST_Y + 3, v->toast, C_VALUE, SUB_SCALE);
}

static void draw_hold_bar(const ui_view_t *v)
{
    st7789_fill_rect(0, HOLD_BAR_Y, ST7789_WIDTH, 8, C_BG);
    if (v->hold_pct == 0) {
        return;
    }
    const int w = (ST7789_WIDTH * (int)v->hold_pct) / 100;
    st7789_fill_rect(0, HOLD_BAR_Y, w, 8,
                     (v->hold_pct >= 100) ? C_OK : C_WARN);
}

/* ================================================================== */
/* 对外接口                                                           */
/* ================================================================== */
void ui_init(void)
{
    s_first = true;
    s_last_sig[0] = '\0';
    st7789_fill(C_BG);
    st7789_flush();
    ESP_LOGI(TAG, "UI 就绪 (%dx%d)", ST7789_WIDTH, ST7789_HEIGHT);
}

void ui_toast(ui_view_t *v, uint32_t now_ms, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(v->toast, sizeof(v->toast), fmt, ap);
    va_end(ap);
    v->toast_until_ms = now_ms + 1600;
}

/*
 * 内容签名：把所有会影响画面的值拼成一个字符串，相同就不重绘。
 *
 * ⚠️ 这里**故意不含**寄存器 hex 和计数器 —— 它们每帧都变，
 *    放进来会让签名永远不同，等于每帧全屏重绘（153KB SPI）。
 *    那些信息只在详情页显示，而详情页不进主循环的签名比较。
 */
static void build_sig(char *out, size_t cap, const psu_state_t *p,
                      const ui_view_t *v, uint32_t now_ms)
{
    size_t n = 0;
    #define APP(...) do { \
        if (n < cap) { \
            const int w = snprintf(out + n, cap - n, __VA_ARGS__); \
            if (w > 0) n += (size_t)w; \
        } \
    } while (0)

    APP("p%d|e%d|em%ld|ms%d|me%d|%s|%d|%d|%d|%d|",
        (int)v->page, (int)v->edit_active, (long)v->edit_mv,
        v->menu_sel, (int)v->menu_edit,
        p->present ? psu_state_name(p->state) : "NOLINK",
        (int)p->present, (int)p->addr, (int)p->output_on, (int)p->fault_events);
    APP("vu%.2f|iu%.2f|pu%.0f|tm%.0f|vs%.2f|",
        p->vout, p->iout, p->pout, p->temp_max, p->vout_set);
    APP("%s|%d|", psu_fault_text(p), (int)psu_running_normally(p));
    /* 限流页：编辑值 / dirty 标记 / 实际回读值都要进签名 */
    if (v->page == UI_PAGE_ILIMIT) {
        APP("il%ld|ild%d|ilv%d%.1f|",
            (long)v->il_ma100, (int)v->il_dirty,
            (int)p->iout_limit_valid, (double)p->iout_limit);
    }
    if (v->page == UI_PAGE_DETAIL) {
        APP("vi%.0f|ii%.2f|pi%.0f|t%.0f%.0f%.0f|s%02X%04X%02X%02X|a%02X%02X%02X|",
            p->vin, p->iin, p->pin,
            p->temp_pfc, p->temp_dc_pri, p->temp_dc_sec,
            p->st_byte, p->st_word, p->status1, p->status2,
            p->alarm3, p->alarm2, p->alarm1);
    }

    /* 编辑反显 / toast / 长按进度需要时间维度 */
    if (v->edit_active || v->hold_pct > 0 || v->toast[0] != '\0') {
        APP("b%lu|h%d|", (unsigned long)((now_ms / EDIT_FLASH_MS) % 2),
            (int)v->hold_pct);
        APP("T%s", (now_ms <= v->toast_until_ms) ? v->toast : "");
    }
    #undef APP
}

/* 截屏期间冻结渲染，避免帧缓冲被并发改写（见 ui.h 的说明） */
static volatile bool s_paused = false;

void ui_set_paused(bool paused) { s_paused = paused; }
bool ui_is_paused(void) { return s_paused; }

void ui_render(const psu_state_t *p, const ui_view_t *v, uint32_t now_ms)
{
    if (s_paused) {
        return;
    }
    char sig[sizeof(s_last_sig)];
    build_sig(sig, sizeof(sig), p, v, now_ms);

    if (!s_first && strcmp(sig, s_last_sig) == 0) {
        return;
    }
    snprintf(s_last_sig, sizeof(s_last_sig), "%s", sig);

    st7789_fill(C_BG);

    if (v->page == UI_PAGE_MENU) {
        draw_header(p, "MENU", "HOLD=BACK");
        draw_menu(p, v, now_ms);
    } else if (v->page == UI_PAGE_DETAIL) {
        draw_header(p, "DETAIL", "PRESS=BACK");
        draw_detail(p, v, now_ms);
    } else if (v->page == UI_PAGE_ILIMIT) {
        draw_header(p, "CURRENT LIMIT", "HOLD=BACK");
        draw_ilimit(p, v, now_ms);
    } else {
        draw_header(p, "CC3500AC52FB2", NULL);
        draw_main(p, v, now_ms);
    }

    draw_toast(v, now_ms);
    draw_hold_bar(v);

    st7789_flush();
    s_first = false;
}
