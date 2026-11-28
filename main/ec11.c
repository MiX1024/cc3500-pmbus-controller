#include "ec11.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "portmacro.h"

#define PIN_A    ((gpio_num_t)EC11_PIN_A)
#define PIN_B    ((gpio_num_t)EC11_PIN_B)
#define PIN_BTN  ((gpio_num_t)EC11_PIN_BTN)

/*
 * 判定"两次读取之间隔了很久，之前的间隔历史不算数"的阈值。
 * 超过这个时间说明用户已经停手，下一格应该按"慢速"处理（精细步进）。
 */
#define EC11_IDLE_RESET_MS   400

static const char *TAG = "ec11";

/* --- 旋转 --- */
static volatile int32_t s_phase = 0;        /* 当前格内的正交相位（0..3 / 0..-3） */
static volatile int32_t s_detents = 0;      /* 待读取的格数（未做方向修正） */
static volatile int      s_state = 0;       /* (A<<1)|B */
static volatile int64_t  s_last_detent_us = 0;
static volatile uint32_t s_last_interval_ms = 0;
static volatile bool     s_invert = false;

/* --- 按键 --- */
static volatile int s_btn_state = 1;            /* 1 = 释放, 0 = 按下 */
static volatile int64_t s_press_us = 0;
static volatile bool s_long_fired = false;
static volatile bool s_short_pending = false;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/*
 * 一格完成时记录时间戳，用来算"转得多快"。
 * 只在 ISR 里调用。
 */
static inline void IRAM_ATTR note_detent(void)
{
    const int64_t now = esp_timer_get_time();
    if (s_last_detent_us != 0) {
        const int64_t d = now - s_last_detent_us;
        if (d > 0 && d < (int64_t)EC11_IDLE_RESET_MS * 1000) {
            s_last_interval_ms = (uint32_t)(d / 1000);
        } else {
            s_last_interval_ms = 0;      /* 间隔太长，视作没历史 */
        }
    } else {
        s_last_interval_ms = 0;
    }
    s_last_detent_us = now;
}

/* 正交编码状态机：状态 = (A<<1)|B，00->01->11->10->00 为正转 */
static void IRAM_ATTR enc_isr(void *arg)
{
    (void)arg;
    const int a = gpio_get_level(PIN_A);
    const int b = gpio_get_level(PIN_B);
    const int s = (a << 1) | b;

    static const int8_t trans[4][4] = {
        {  0,  1, -1,  0 },  /* from 00 */
        { -1,  0,  0,  1 },  /* from 01 */
        {  1,  0,  0, -1 },  /* from 10 */
        {  0, -1,  1,  0 },  /* from 11 */
    };
    const int d = trans[s_state][s];
    s_state = s;

    if (d == 0) {
        return;
    }

    /*
     * 用"相位累加到 ±COUNTS_PER_DETENT 就落一格"的方式计数，
     * 避免在 ISR 里做除法（xtensa 没有硬件除法，__divsi3 是函数调用）。
     * 加减法在方向反转时也能自然抵消，比"每 4 个计数取模"更稳。
     */
    s_phase += d;
    if (s_phase >= EC11_COUNTS_PER_DETENT) {
        s_phase -= EC11_COUNTS_PER_DETENT;
        portENTER_CRITICAL_ISR(&s_mux);
        s_detents++;
        portEXIT_CRITICAL_ISR(&s_mux);
        note_detent();
    } else if (s_phase <= -EC11_COUNTS_PER_DETENT) {
        s_phase += EC11_COUNTS_PER_DETENT;
        portENTER_CRITICAL_ISR(&s_mux);
        s_detents--;
        portEXIT_CRITICAL_ISR(&s_mux);
        note_detent();
    }
}

static void IRAM_ATTR btn_isr(void *arg)
{
    (void)arg;
    const int level = gpio_get_level(PIN_BTN);

    if (level == 0 && s_btn_state == 1) {
        s_btn_state = 0;
        s_press_us = esp_timer_get_time();
        s_long_fired = false;
    } else if (level == 1 && s_btn_state == 0) {
        s_btn_state = 1;
        if (!s_long_fired) {
            s_short_pending = true;
        }
        s_long_fired = false;
    }
}

void ec11_init(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << PIN_A) | (1ULL << PIN_B) | (1ULL << PIN_BTN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);

    s_state = (gpio_get_level(PIN_A) << 1) | gpio_get_level(PIN_B);
    s_btn_state = gpio_get_level(PIN_BTN);

    gpio_install_isr_service(0);

    gpio_set_intr_type(PIN_A, GPIO_INTR_ANYEDGE);
    gpio_set_intr_type(PIN_B, GPIO_INTR_ANYEDGE);
    gpio_isr_handler_add(PIN_A, enc_isr, NULL);
    gpio_isr_handler_add(PIN_B, enc_isr, NULL);

    gpio_set_intr_type(PIN_BTN, GPIO_INTR_ANYEDGE);
    gpio_isr_handler_add(PIN_BTN, btn_isr, NULL);

    ESP_LOGI(TAG, "EC11 就绪（A=%d B=%d BTN=%d，每格 %d 计数，长按 %dms）",
             EC11_PIN_A, EC11_PIN_B, EC11_PIN_BTN,
             EC11_COUNTS_PER_DETENT, EC11_LONG_PRESS_MS);
}

void ec11_read(ec11_rotation_t *out)
{
    if (out == NULL) {
        return;
    }
    out->detents = 0;
    out->interval_ms = 0;

    portENTER_CRITICAL(&s_mux);
    const int32_t n = s_detents;
    s_detents = 0;
    portEXIT_CRITICAL(&s_mux);

    if (n == 0) {
        return;
    }

    out->detents = s_invert ? -n : n;

    /*
     * 间隔只对"格数很少"的情况有意义：一次读到 5 格说明主循环轮询
     * 跟不上、已经合并了多格，此时的 s_last_interval_ms 只是最后两格
     * 的间隔，不能代表整体速度。但仍然可以用——因为快速转动时最后
     * 两格间隔本来就小，正好对应"快"。
     */
    const int64_t now = esp_timer_get_time();
    if (s_last_detent_us != 0 &&
        (now - s_last_detent_us) < (int64_t)EC11_IDLE_RESET_MS * 1000) {
        out->interval_ms = s_last_interval_ms;
    } else {
        out->interval_ms = 0;      /* 停手了，下次按慢速处理 */
    }
}

bool ec11_button_down(void)
{
    return s_btn_state == 0;
}

uint32_t ec11_button_hold_ms(void)
{
    if (s_btn_state != 0) {
        return 0;
    }
    const int64_t d = esp_timer_get_time() - s_press_us;
    return (d > 0) ? (uint32_t)(d / 1000) : 0;
}

ec11_btn_evt_t ec11_button_event(void)
{
    if (s_btn_state == 0 && !s_long_fired) {
        if (ec11_button_hold_ms() >= EC11_LONG_PRESS_MS) {
            s_long_fired = true;
            s_short_pending = false;
            return EC11_BTN_LONG;
        }
    }
    if (s_short_pending) {
        s_short_pending = false;
        return EC11_BTN_SHORT;
    }
    return EC11_BTN_NONE;
}

void ec11_set_invert(bool invert) { s_invert = invert; }
bool ec11_get_invert(void) { return s_invert; }
