#include <stdio.h>
#include <string.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs_flash.h"

#include "pmbus.h"
#include "psu.h"
#include "settings.h"
#include "st7789.h"
#include "ec11.h"
#include "ui.h"
#include "accel.h"
#include "logbuf.h"
#include "cli.h"
#include "net.h"

static const char *TAG = "main";

/* 屏幕刷新周期：内容没变时 ui_render 内部会直接返回，这里给 100ms 足够 */
#define UI_PERIOD_MS        100
/* 断线重连周期 */
#define RECONNECT_MS        3000

static ui_view_t s_view;
static accel_t   s_accel;

static inline uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/*
 * 调试钩子：串口 `page 0|1|2` 强制切页，仅用于截图和布局验证。
 * 正常使用还是靠编码器：旋转调电压 / 短按确认 / 长按进菜单。
 */
void app_force_page(int page)
{
    if (page < 0 || page > 3) {
        return;
    }
    s_view.page = (ui_page_t)page;
    s_view.edit_active = false;
    s_view.menu_edit = false;
    s_view.hold_pct = 0;
    s_view.toast[0] = '\0';
    if (s_view.page == UI_PAGE_ILIMIT) {
        /* 从当前 0x46 值起步 */
        const psu_state_t *p = psu_get();
        s_view.il_sel = UI_IL_STEP;
        s_view.il_dirty = false;
        s_view.il_ma100 = (int32_t)lroundf(
            (p->iout_limit_valid ? p->iout_limit : 68.0f) * 100.0f);
    }
}

/* ------------------------------------------------------------------ */
/* 动作                                                               */
/* ------------------------------------------------------------------ */
static void do_apply_vout(void)
{
    const psu_state_t *p = psu_get();
    if (!p->present) {
        ui_toast(&s_view, now_ms(), "NO LINK - NOT SAVED");
        return;
    }
    const esp_err_t r = psu_set_vout_mv(s_view.edit_mv, true);
    if (r == ESP_OK) {
        settings_set_vout_mv(s_view.edit_mv);
        ui_toast(&s_view, now_ms(), "SET %d.%02dV OK",
                 (int)(s_view.edit_mv / 1000), (int)((s_view.edit_mv % 1000) / 10));
    } else {
        ui_toast(&s_view, now_ms(), "WRITE FAIL %s", esp_err_to_name(r));
    }
}

static void do_output_toggle(void)
{
    const psu_state_t *p = psu_get();
    if (!p->present) {
        ui_toast(&s_view, now_ms(), "NO LINK");
        return;
    }
    const bool target = !p->output_on;
    const esp_err_t r = psu_output_on_off(target);
    ui_toast(&s_view, now_ms(), "%s -> %s", target ? "OUT ON" : "OUT OFF",
             (r == ESP_OK) ? "OK" : esp_err_to_name(r));
}

static void do_clear_faults(void)
{
    const esp_err_t r = psu_clear_faults();
    ui_toast(&s_view, now_ms(), "CLEAR -> %s",
             (r == ESP_OK) ? "OK" : esp_err_to_name(r));
}

static void do_restart(void)
{
    ui_toast(&s_view, now_ms(), "RESTART...");
    ui_render(psu_get(), &s_view, now_ms());
    const esp_err_t r = psu_restart();
    ui_toast(&s_view, now_ms(), "RESTART -> %s",
             (r == ESP_OK) ? "OK" : esp_err_to_name(r));
}

/* ------------------------------------------------------------------ */
/* 编码器 / 按键状态机                                                 */
/* ------------------------------------------------------------------ */
static void handle_input(void)
{
    const psu_state_t *p = psu_get();
    const uint32_t t = now_ms();

    /* 读旋转：拿到原始计数 + 间隔，交给加速器换算成毫伏 */
    ec11_rotation_t rot;
    ec11_read(&rot);
    const int32_t raw_counts = rot.detents * EC11_COUNTS_PER_DETENT;
    const int32_t delta_mv = accel_step_mv(&s_accel, raw_counts, t);
    const int32_t step_mv = accel_current_step_mv(&s_accel);

    const ec11_btn_evt_t evt = ec11_button_event();

    /* 长按进度条（按住时实时更新，给"即将进菜单"的反馈） */
    if (ec11_button_down()) {
        const uint32_t held = ec11_button_hold_ms();
        s_view.hold_pct = (uint8_t)((held >= EC11_LONG_PRESS_MS)
                                    ? 100 : (held * 100 / EC11_LONG_PRESS_MS));
    } else {
        s_view.hold_pct = 0;
    }

    switch (s_view.page) {
    /* ================= 主页面 ================= */
    case UI_PAGE_MAIN: {
        if (delta_mv != 0) {
            /* 旋转即进入编辑：从当前设定值起步 */
            if (!s_view.edit_active) {
                s_view.edit_active = true;
                s_view.edit_is_step = false;
                s_view.edit_mv = (int32_t)lroundf(p->vout_set * 1000.0f);
            }
            s_view.edit_mv += delta_mv;

            /* 钳位到 FB2 的 18..58V */
            const int32_t lo = (int32_t)(PSU_VOUT_MIN_V * 1000.0f);
            const int32_t hi = (int32_t)(PSU_VOUT_MAX_V * 1000.0f);
            if (s_view.edit_mv < lo) s_view.edit_mv = lo;
            if (s_view.edit_mv > hi) s_view.edit_mv = hi;
        }

        /* 把当前档位显示出来，让用户知道"转快一点会变大步进" */
        s_view.step_mv = step_mv;

        if (evt == EC11_BTN_SHORT) {
            if (s_view.edit_active) {
                do_apply_vout();
                s_view.edit_active = false;
            } else {
                s_view.edit_active = true;
                s_view.edit_is_step = false;
                s_view.edit_mv = (int32_t)lroundf(p->vout_set * 1000.0f);
                ui_toast(&s_view, t, "EDIT VOUT - ROTATE THEN PRESS");
            }
        } else if (evt == EC11_BTN_LONG) {
            s_view.page = UI_PAGE_MENU;
            s_view.menu_sel = 0;
            s_view.menu_edit = false;
            s_view.edit_active = false;
        }
        break;
    }

    /* ================= 菜单页 ================= */
    case UI_PAGE_MENU: {
        if (raw_counts != 0) {
            s_view.menu_sel += (raw_counts > 0) ? 1 : -1;
            if (s_view.menu_sel < 0) s_view.menu_sel = UI_MENU_COUNT - 1;
            if (s_view.menu_sel >= UI_MENU_COUNT) s_view.menu_sel = 0;
        }

        if (evt == EC11_BTN_SHORT) {
            switch (s_view.menu_sel) {
            case UI_MENU_OUTPUT:
                do_output_toggle();
                break;
            case UI_MENU_ILIMIT:
                /* 进限流子页：用当前 0x46 值作为编辑起点 */
                s_view.page = UI_PAGE_ILIMIT;
                s_view.il_sel = UI_IL_STEP;
                s_view.il_dirty = false;
                s_view.il_ma100 = (int32_t)lroundf(
                    (p->iout_limit_valid ? p->iout_limit : 68.0f) * 100.0f);
                break;
            case UI_MENU_CLEAR_FAULT:
                do_clear_faults();
                break;
            case UI_MENU_RESTART:
                do_restart();
                break;
            case UI_MENU_SAVE_DEFAULT: {
                const esp_err_t r = psu_store_vout_default();
                ui_toast(&s_view, t, r == ESP_OK ? "SAVED TO PSU NVM" : "SAVE FAILED");
                break;
            }
            case UI_MENU_REVERSE: {
                /* 编码器方向反转：运行时立刻生效并存 NVS */
                const bool inv = !settings_get_enc_invert();
                settings_set_enc_invert(inv);
                ec11_set_invert(inv);
                ui_toast(&s_view, t, "KNOB %s", inv ? "REVERSED" : "NORMAL");
                break;
            }
            case UI_MENU_DETAIL:
                s_view.page = UI_PAGE_DETAIL;
                break;
            case UI_MENU_BACK:
            default:
                s_view.page = UI_PAGE_MAIN;
                break;
            }
        } else if (evt == EC11_BTN_LONG) {
            s_view.page = UI_PAGE_MAIN;
        }
        break;
    }

    /* ================= 详细页 ================= */
    case UI_PAGE_DETAIL: {
        if (raw_counts != 0) {
            s_view.detail_scroll += (raw_counts > 0) ? 1 : -1;
        }
        if (evt == EC11_BTN_SHORT || evt == EC11_BTN_LONG) {
            s_view.page = UI_PAGE_MAIN;
        }
        break;
    }

    /* ================= 限流子页 ================= */
    case UI_PAGE_ILIMIT: {
        const int32_t detents_now = raw_counts / EC11_COUNTS_PER_DETENT;

        if (s_view.il_sel == UI_IL_STEP) {
            /* 编辑限流值：0.1A/格，**不加速**（保护值要精确，不能转快就跳） */
            if (detents_now != 0) {
                s_view.il_ma100 += detents_now * 10;      /* 10 = 0.1A (单位 0.01A) */
                if (s_view.il_ma100 < 0) s_view.il_ma100 = 0;
                if (s_view.il_ma100 > 6800) s_view.il_ma100 = 6800;   /* 68A */
                s_view.il_dirty = true;
            }
            if (evt == EC11_BTN_SHORT) {
                /* 短按 = 立即下发到电源 0x46（但不写 NVM） */
                const float amps = (float)s_view.il_ma100 / 100.0f;
                const esp_err_t r = psu_set_oc_fault_limit(amps);
                if (r == ESP_OK) {
                    s_view.il_dirty = false;
                    ui_toast(&s_view, t, "APPLIED %.1fA", (double)amps);
                } else {
                    ui_toast(&s_view, t, "WRITE FAIL %s", esp_err_to_name(r));
                }
            } else if (evt == EC11_BTN_LONG) {
                /* 长按回菜单；未下发的修改丢弃 */
                s_view.il_dirty = false;
                s_view.page = UI_PAGE_MENU;
            }
            break;
        }

        /* 其他项：移动光标 */
        if (detents_now != 0) {
            s_view.il_sel += (detents_now > 0) ? 1 : -1;
            if (s_view.il_sel < 0) s_view.il_sel = UI_IL_COUNT - 1;
            if (s_view.il_sel >= UI_IL_COUNT) s_view.il_sel = 0;
        }

        if (evt == EC11_BTN_SHORT) {
            if (s_view.il_sel == UI_IL_SAVE) {
                /* 存入电源 NVM。⚠️ 只在值已经下发成功后才有意义，
                 * 所以先确保寄存器是当前编辑值，再发 0x17。 */
                const float amps = (float)s_view.il_ma100 / 100.0f;
                esp_err_t r = psu_set_oc_fault_limit(amps);
                if (r == ESP_OK) {
                    s_view.il_dirty = false;
                    r = psu_store_oc_default();
                }
                ui_toast(&s_view, t, r == ESP_OK ? "SAVED %.1fA TO NVM" : "SAVE FAILED",
                         (double)amps);
            } else if (s_view.il_sel == UI_IL_BACK) {
                s_view.il_dirty = false;
                s_view.page = UI_PAGE_MENU;
            } else {
                /* 选到 STEP：旋钮回到编辑值 */
                s_view.il_sel = UI_IL_STEP;
            }
        } else if (evt == EC11_BTN_LONG) {
            s_view.il_dirty = false;
            s_view.page = UI_PAGE_MENU;
        }
        break;
    }
    }
}

/* ------------------------------------------------------------------ */
/* 上电流程                                                            */
/* ------------------------------------------------------------------ */
static void boot_selftest(void)
{
    /* PEC 算法自检：CRC-8/SMBus("123456789") == 0xF4 */
    static const uint8_t v[] = {'1','2','3','4','5','6','7','8','9'};
    const uint8_t c = pmbus_pec(v, sizeof(v));
    if (c == 0xF4) {
        ESP_LOGI(TAG, "PEC 自检通过（CRC-8/0x07 = 0x%02X）", c);
    } else {
        ESP_LOGE(TAG, "PEC 自检失败！算出 0x%02X，应为 0xF4", c);
    }
}

void app_main(void)
{
    logbuf_init();
    ESP_LOGI(TAG, "===== CC3500AC52FB2 数字电源控制器 =====");
    ESP_LOGI(TAG, "GPIO%d=SDA  GPIO%d=SCL  （GND 必须接电源 LGND）",
             PMBUS_SDA_GPIO, PMBUS_SCL_GPIO);

    boot_selftest();

    /* NVS */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS 损坏，擦除重建");
        nvs_flash_erase();
        nvs_flash_init();
    }
    settings_init();

    /* 屏幕最先起来：后面所有失败都能在屏幕上看到 */
    if (st7789_init() != ESP_OK) {
        ESP_LOGE(TAG, "ST7789 初始化失败（屏幕不可用，仍继续运行）");
    }
    ui_init();
    memset(&s_view, 0, sizeof(s_view));
    s_view.page = UI_PAGE_MAIN;
    s_view.edit_mv = settings_get_vout_mv();

    /* 编码器 + 加速器 */
    ec11_init();
    ec11_set_invert(settings_get_enc_invert());
    accel_reset(&s_accel, now_ms());

    /* PMBus：先按 NVS 里的速率与上拉设置 */
    (void)pmbus_init();
    if (settings_get_speed() != pmbus_speed()) {
        pmbus_set_speed(settings_get_speed());
    }
    if (settings_get_pullup() != pmbus_internal_pullup()) {
        pmbus_set_internal_pullup(settings_get_pullup());
    }

    /* 电源 */
    ret = psu_init();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "未找到电源，将每 %d 秒重试", RECONNECT_MS / 1000);

        /*
         * 第一次失败就把电气诊断打出来 —— 这是新手最容易踩的坑：
         * 电源内部**没有** I2C 上拉电阻，必须自己外接 2.2k~4.7k 到 3.3V。
         * 没有上拉时表现就是"扫描全部超时"，很容易被误判成地址不对。
         */
        bool sda = true, scl = true;
        pmbus_bus_levels(&sda, &scl);
        ESP_LOGE(TAG, "SDA=%d SCL=%d（空闲应为 1/1）", (int)sda, (int)scl);
        ESP_LOGE(TAG, "诊断：%s", pmbus_bus_diagnosis());
        ui_toast(&s_view, now_ms(), "PSU NOT FOUND - I2C NO PULLUP?");
    } else {
        const psu_state_t *p = psu_get();
        ESP_LOGW(TAG, "电源就绪：%s %s 初始 %.2fV",
                 p->mfr_id[0] ? p->mfr_id : "(no id)",
                 p->mfr_model[0] ? p->mfr_model : "(no model)",
                 p->vout_set);
        /* 显示基线跟着实际走，避免屏幕上出现一个从没写进去过的值 */
        s_view.edit_mv = (int32_t)lroundf(p->vout_set * 1000.0f);

        /*
         * ⚠️ 默认**不**在启动时写 Vout_command。
         * datasheet 明确：一旦写过 0x21，Vprog 硬件设定就永久失效（直到 AC 断电）。
         * 所以只在用户显式按键确认时才写，保持"上电即原样"的可预期行为。
         * 需要自动恢复的话，把 settings.auto_on_boot 置 true 即可。
         */
        if (settings_get_auto_on_boot()) {
            ESP_LOGW(TAG, "auto_on_boot 已开启：推送 NVS 设定 %.2fV",
                     settings_get_vout_mv() / 1000.0f);
            psu_set_vout_mv(settings_get_vout_mv(), true);
            psu_output_on_off(true);
        }
    }

    /* 串口控制台 */
    cli_init();

    /* 网络（占位） */
    net_init();

    ESP_LOGI(TAG, "启动完成。旋转=调电压（闪烁），短按=确认，长按=菜单");

    /* ------------------------------------------------------------------ */
    uint32_t last_ui = 0;
    uint32_t last_reconnect = 0;

    while (1) {
        const uint32_t t = now_ms();

        /* 断线重连 */
        const psu_state_t *p = psu_get();
        if (!p->present && (t - last_reconnect) >= RECONNECT_MS) {
            last_reconnect = t;
            if (psu_reconnect() == ESP_OK) {
                ESP_LOGW(TAG, "电源重新上线");
                s_view.edit_mv = (int32_t)lroundf(psu_get()->vout_set * 1000.0f);
                ui_toast(&s_view, t, "PSU ONLINE 0x%02X", psu_get()->addr);
            }
        }

        /* 周期遥测（内部限速 ≥1s，符合 datasheet 要求） */
        psu_poll();

        /* 输入 */
        handle_input();

        /* 网络（占位） */
        net_tick();

        /* 屏幕 */
        if ((t - last_ui) >= UI_PERIOD_MS) {
            last_ui = t;
            ui_render(psu_get(), &s_view, t);
        }

        vTaskDelay(pdMS_TO_TICKS(15));
    }
}
