#include "settings.h"

#include <string.h>

#include "nvs.h"
#include "nvs_flash.h"
#include "esp_log.h"

static const char *TAG = "settings";
#define NS "psu"

static settings_t s;
static bool s_ok = false;

static void defaults(settings_t *d)
{
    memset(d, 0, sizeof(*d));
    d->addr            = 0;
    d->vout_mv         = 52000;
    d->step_mv         = 100;
    d->exp_iout        = -4;
    d->exp_vin         = -1;
    d->exp_pin         = 1;
    d->exp_temp        = 0;
    d->exp_calibrated  = false;
    d->speed_hz        = 100000;
    d->internal_pullup = true;
    d->auto_on_boot    = false;
    /* 本机实机测试：旋钮顺时针是"减"，与直觉相反，所以默认反转。 */
    d->enc_invert      = true;
    d->magic           = SETTINGS_MAGIC;
}

esp_err_t settings_init(void)
{
    defaults(&s);

    nvs_handle_t h;
    esp_err_t ret = nvs_open(NS, NVS_READWRITE, &h);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open 失败: %s", esp_err_to_name(ret));
        return ret;
    }
    s_ok = true;

    size_t sz = sizeof(s);
    if (nvs_get_blob(h, "cfg", &s, &sz) == ESP_OK && sz == sizeof(s) && s.magic == SETTINGS_MAGIC) {
        ESP_LOGI(TAG, "配置已加载：addr=0x%02X vout=%ldmV step=%ldmV speed=%lu",
                 s.addr, (long)s.vout_mv, (long)s.step_mv, (unsigned long)s.speed_hz);
    } else {
        ESP_LOGW(TAG, "无有效配置，写入默认值");
        nvs_set_blob(h, "cfg", &s, sizeof(s));
        nvs_commit(h);
    }
    nvs_close(h);
    return ESP_OK;
}

static void save(void)
{
    if (!s_ok) {
        return;
    }
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (nvs_set_blob(h, "cfg", &s, sizeof(s)) == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
}

const settings_t *settings_get(void) { return &s; }

uint8_t settings_get_addr(void) { return s.addr; }
void settings_set_addr(uint8_t addr)
{
    if (s.addr == addr) return;
    s.addr = addr;
    save();
}

int32_t settings_get_vout_mv(void) { return s.vout_mv; }
void settings_set_vout_mv(int32_t mv)
{
    if (s.vout_mv == mv) return;
    s.vout_mv = mv;
    save();
}

int32_t settings_get_step_mv(void) { return s.step_mv; }
void settings_set_step_mv(int32_t mv)
{
    if (mv < 10) mv = 10;
    if (mv > 5000) mv = 5000;
    if (s.step_mv == mv) return;
    s.step_mv = mv;
    save();
}

void settings_set_exponents(int8_t iout, int8_t vin, int8_t pin, int8_t temp, bool calibrated)
{
    s.exp_iout = iout;
    s.exp_vin = vin;
    s.exp_pin = pin;
    s.exp_temp = temp;
    s.exp_calibrated = calibrated;
    save();
}

uint32_t settings_get_speed(void) { return s.speed_hz; }
void settings_set_speed(uint32_t hz)
{
    if (s.speed_hz == hz) return;
    s.speed_hz = hz;
    save();
}

bool settings_get_pullup(void) { return s.internal_pullup; }
void settings_set_pullup(bool on)
{
    if (s.internal_pullup == on) return;
    s.internal_pullup = on;
    save();
}

bool settings_get_enc_invert(void) { return s.enc_invert; }
void settings_set_enc_invert(bool inv)
{
    if (s.enc_invert == inv) return;
    s.enc_invert = inv;
    save();
}

bool settings_get_auto_on_boot(void) { return s.auto_on_boot; }
void settings_set_auto_on_boot(bool on)
{
    if (s.auto_on_boot == on) return;
    s.auto_on_boot = on;
    save();
}

void settings_reset_defaults(void)
{
    defaults(&s);
    save();
}
