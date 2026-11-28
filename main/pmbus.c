#include "pmbus.h"

#include <string.h>

#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_timer.h"

#define I2C_PORT            0
#define I2C_IO_TIMEOUT_MS   120   /* 从机 clock-stretch 最长 25ms，留足余量 */

static const char *TAG = "pmbus";

static i2c_master_bus_handle_t s_bus = NULL;
static i2c_master_dev_handle_t s_dev = NULL;
static uint8_t  s_dev_addr = 0;          /* 当前 s_dev 绑定的 7 位地址 */
static uint32_t s_hz = PMBUS_DEFAULT_HZ;
static bool     s_pullup = true;
static SemaphoreHandle_t s_mtx = NULL;

static pmbus_stats_t s_stats;

/* bit-bang 模式开关（定义在末尾，这里先声明） */
static bool s_bb_mode;

/* ---------- 前向声明：bit-bang 实现在文件末尾 ---------- */
static esp_err_t bb_xfer(uint8_t addr7, const uint8_t *wbuf, size_t wlen,
                         uint8_t *rbuf, size_t rlen);
static void bb_pins_init(void);
static void bb_start(void);
static void bb_stop(void);
static bool bb_write_byte(uint8_t b);
static uint8_t bb_read_byte(bool ack);
static void bb_delay(void);
static bool bb_scl_release_wait(void);
static void bb_sda(int v);
static void bb_scl(int v);

/* ------------------------------------------------------------------ */
/* PEC：CRC-8, poly 0x07, init 0x00, 不反射、无末尾异或                */
/* 自检向量：pmbus_pec("123456789",9) == 0xF4                          */
/* ------------------------------------------------------------------ */
uint8_t pmbus_pec(const uint8_t *data, size_t len)
{
    uint8_t crc = 0x00;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            if (crc & 0x80) {
                crc = (uint8_t)((crc << 1) ^ 0x07);
            } else {
                crc = (uint8_t)(crc << 1);
            }
        }
    }
    return crc;
}

/* ------------------------------------------------------------------ */
/* 设备句柄管理                                                        */
/* ------------------------------------------------------------------ */
static esp_err_t dev_attach(uint8_t addr7)
{
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = addr7,
        .scl_speed_hz    = s_hz,
        /* 从机会 stretch 到 25ms；值 0 表示用驱动默认值（偏小），这里显式放宽 */
        .scl_wait_us     = 30000,
    };
    esp_err_t ret = i2c_master_bus_add_device(s_bus, &cfg, &s_dev);
    if (ret == ESP_OK) {
        s_dev_addr = addr7;
    } else {
        ESP_LOGE(TAG, "绑定设备 0x%02X@%luHz 失败: %s", addr7,
                 (unsigned long)s_hz, esp_err_to_name(ret));
    }
    return ret;
}

/* 确保 s_dev 绑定的就是 addr7（每换个地址都要重建句柄） */
static esp_err_t ensure_dev(uint8_t addr7)
{
    if (s_bus == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_dev != NULL && s_dev_addr == addr7) {
        return ESP_OK;
    }
    if (s_dev != NULL) {
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
        s_dev_addr = 0;
    }
    return dev_attach(addr7);
}

static inline void lock(void)
{
    if (s_mtx) {
        xSemaphoreTakeRecursive(s_mtx, portMAX_DELAY);
    }
}

static inline void unlock(void)
{
    if (s_mtx) {
        xSemaphoreGiveRecursive(s_mtx);
    }
}

/* ------------------------------------------------------------------ */
/* 初始化 / 扫描 / 恢复                                                */
/* ------------------------------------------------------------------ */
esp_err_t pmbus_init(void)
{
    if (s_mtx == NULL) {
        s_mtx = xSemaphoreCreateRecursiveMutex();
        if (s_mtx == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_bus != NULL) {
        return ESP_OK;
    }

    /* 默认走 bit-bang：本板实测 i2c_master 外设发不出波形 */
    s_bb_mode = true;

    /*
     * ⚠️ 关掉 i2c.master 的逐次报错日志。
     * 没有外部上拉时每次扫描都会刷 "I2C software timeout / probe device timeout"，
     * 115200 下每秒几十行、把有用信息全冲掉。错误我们自己在 stats 里统计。
     */
    esp_log_level_set("i2c.master", ESP_LOG_NONE);

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port          = I2C_PORT,
        .sda_io_num        = PMBUS_SDA_GPIO,
        .scl_io_num        = PMBUS_SCL_GPIO,
        .clk_source        = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority     = 0,
        .trans_queue_depth = 4,
        .flags.enable_internal_pullup = s_pullup,
    };
    esp_err_t ret = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "i2c_new_master_bus 失败: %s", esp_err_to_name(ret));
        return ret;
    }

    ESP_LOGI(TAG, "PMBus 总线就绪：SDA=GPIO%d SCL=GPIO%d %lu Hz（内部弱上拉=%d）",
             PMBUS_SDA_GPIO, PMBUS_SCL_GPIO, (unsigned long)s_hz, (int)s_pullup);
    return ESP_OK;
}

/*
 * 总线电气状态诊断。
 *
 * 这是排查"完全收不到应答"最有用的一个函数：
 *   空闲时 SDA/SCL 都应为高（上拉把它拉高）。
 *   两个都低  -> 上拉缺失（或线接反/短路）
 *   只有一个低 -> 该线被从机或外部器件 hold 住
 *   都为高    -> 电气正常，问题在协议层（地址/PEC）
 */
void pmbus_bus_levels(bool *sda, bool *scl)
{
    if (sda) *sda = gpio_get_level(PMBUS_SDA_GPIO) != 0;
    if (scl) *scl = gpio_get_level(PMBUS_SCL_GPIO) != 0;
}

const char *pmbus_bus_diagnosis(void)
{
    bool sda = true, scl = true;
    pmbus_bus_levels(&sda, &scl);

    if (sda && scl) {
        return "总线电平正常（SDA=1 SCL=1）";
    }
    if (!sda && !scl) {
        return "SDA/SCL 双双为低：几乎可以确定没有外部上拉电阻（或线接反/短路）";
    }
    if (!scl) {
        return "SCL 被拉低：时钟线被 hold（从机忙 / 无上拉 / 短路）";
    }
    return "SDA 被拉低：数据线被 hold（从机未释放 / 无上拉 / 短路）";
}

/*
 * 检测"外部上拉电阻是否存在"。
 *
 * 原理：把引脚改成「仅内部下拉」（ESP32 内部约 45kΩ），然后读电平。
 *   - 外部有 4.7k 上拉到 3.3V：分压 = 3.3 × 45/(45+4.7) ≈ 2.97V -> 读 1
 *   - 外部没有上拉：        内部下拉直接把线拉到 0      -> 读 0
 * 这样即使总线"看起来是高的"（被内部弱上拉抬起），也能分辨出到底有没有外部上拉。
 *
 * 这是排查"扫不到设备"最有力的一个判据：没有外部上拉时，ESP32 内部那 45k
 * 在 100kHz 下波形爬不起来，从机根本认不到起始条件。
 */
static bool pin_has_external_pullup(gpio_num_t pin)
{
    gpio_set_pull_mode(pin, GPIO_PULLDOWN_ONLY);
    esp_rom_delay_us(2000);          /* 等 RC 稳定 */
    const int lvl = gpio_get_level(pin);
    gpio_set_pull_mode(pin, GPIO_PULLUP_ONLY);   /* 恢复 */
    esp_rom_delay_us(500);
    return lvl != 0;
}

void pmbus_pullup_test(bool *sda_pull, bool *scl_pull)
{
    const bool s = pin_has_external_pullup(PMBUS_SDA_GPIO);
    const bool c = pin_has_external_pullup(PMBUS_SCL_GPIO);
    if (sda_pull) *sda_pull = s;
    if (scl_pull) *scl_pull = c;
}

esp_err_t pmbus_bus_hwtest(pmbus_hwtest_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    /* 1) 空闲电平（此时仍是内部上拉） */
    pmbus_bus_levels(&out->sda_high, &out->scl_high);

    /* 2) 外部上拉检测 */
    pmbus_pullup_test(&out->sda_ext_pullup, &out->scl_ext_pullup);

    /* 3) 主控能不能把线拉低（验证 ESP32 侧驱动与线路连通） */
    gpio_set_direction(PMBUS_SDA_GPIO, GPIO_MODE_INPUT_OUTPUT_OD);
    gpio_set_direction(PMBUS_SCL_GPIO, GPIO_MODE_INPUT_OUTPUT_OD);
    gpio_set_level(PMBUS_SDA_GPIO, 0);
    gpio_set_level(PMBUS_SCL_GPIO, 0);
    esp_rom_delay_us(2000);
    out->sda_can_pull_low = (gpio_get_level(PMBUS_SDA_GPIO) == 0);
    out->scl_can_pull_low = (gpio_get_level(PMBUS_SCL_GPIO) == 0);

    /* 放开，恢复总线 */
    gpio_set_level(PMBUS_SDA_GPIO, 1);
    gpio_set_level(PMBUS_SCL_GPIO, 1);
    esp_rom_delay_us(2000);
    out->sda_releases = (gpio_get_level(PMBUS_SDA_GPIO) != 0);
    out->scl_releases = (gpio_get_level(PMBUS_SCL_GPIO) != 0);

    /* 4) 扫描：区分"完全没人应答"和"有人应答但协议不对" */
    uint8_t found[16];
    size_t n = 0;
    pmbus_scan(found, sizeof(found), &n);
    out->devices_found = (uint8_t)n;
    out->first_addr = (n > 0) ? found[0] : 0;

    /* 恢复由 I2C 驱动管理引脚 */
    i2c_master_bus_reset(s_bus);

    return ESP_OK;
}

esp_err_t pmbus_scan(uint8_t *found, size_t cap, size_t *count)
{
    if (s_bus == NULL || count == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *count = 0;

    /*
     * 扫描也按当前传输方式走。
     * ⚠️ 早期这里固定用 i2c_master_probe()，结果在"硬件外设发不出波形"的板子上
     *    永远扫不到设备 —— 而 bit-bang 明明能扫到。扫描和读写必须用同一条路径，
     *    否则会出现"能扫描到但读不通"或反过来的假象。
     */
    if (s_bb_mode) {
        const int n = pmbus_bb_scan(found, cap);
        *count = (n > 0) ? (size_t)n : 0;
        return ESP_OK;
    }

    for (uint8_t a = PMBUS_ADDR_MIN; a <= PMBUS_ADDR_MAX; a++) {
        /* 探测只发地址（写位），电源不需要 PEC 就会 ACK */
        if (i2c_master_probe(s_bus, a, 30) == ESP_OK) {
            if (found != NULL && *count < cap) {
                found[*count] = a;
            }
            (*count)++;
            ESP_LOGW(TAG, "扫描发现设备：0x%02X (7 位)", a);
        }
    }
    return ESP_OK;
}

bool pmbus_present(uint8_t addr7)
{
    if (s_bus == NULL) {
        return false;
    }
    uint8_t b = 0;
    /* 读 Status_Byte(0x78) 确认：真 ACK 且 PEC 正确才算在线。
     * （命令码表在 psu.h，这里只用字面量，避免 pmbus <-> psu 循环依赖） */
    if (pmbus_read_byte_raw(addr7, 0x78, &b) == ESP_OK) {
        return true;
    }
    /* 读失败也可能只是 PEC 时序问题：退一步只看是否有 ACK */
    return pmbus_bb_probe(addr7);
}

bool pmbus_bus_stuck(void)
{
    /* SDA 被拉低说明有从机在 hold 总线 */
    return gpio_get_level(PMBUS_SDA_GPIO) == 0;
}

esp_err_t pmbus_bus_recover(void)
{
    if (s_bus == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGW(TAG, "尝试总线恢复");
    i2c_master_bus_reset(s_bus);
    vTaskDelay(pdMS_TO_TICKS(5));
    if (pmbus_bus_stuck()) {
        ESP_LOGE(TAG, "总线仍被拉低（SDA=0），请检查接线/上拉");
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 速率 / 上拉                                                         */
/* ------------------------------------------------------------------ */
uint32_t pmbus_speed(void) { return s_hz; }
bool pmbus_internal_pullup(void) { return s_pullup; }

esp_err_t pmbus_set_speed(uint32_t hz)
{
    if (hz < 10000 || hz > 1000000) {
        return ESP_ERR_INVALID_ARG;
    }
    if (hz == s_hz) {
        return ESP_OK;
    }

    lock();
    const uint32_t old_hz = s_hz;
    const uint8_t  old_addr = s_dev_addr;

    s_hz = hz;
    if (s_dev != NULL) {
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
        s_dev_addr = 0;
    }
    esp_err_t ret = ESP_OK;
    if (old_addr != 0) {
        ret = dev_attach(old_addr);        /* 用新频率重新挂上 */
        if (ret != ESP_OK) {
            /* 回滚，绝不能让总线处于「没有设备句柄」的状态 */
            s_hz = old_hz;
            s_dev_addr = 0;
            if (dev_attach(old_addr) != ESP_OK) {
                ESP_LOGE(TAG, "回滚 I2C 频率也失败了");
            }
        }
    }
    unlock();

    if (ret == ESP_OK) {
        ESP_LOGW(TAG, "PMBus 速率改为 %lu Hz", (unsigned long)hz);
    }
    return ret;
}

esp_err_t pmbus_set_internal_pullup(bool on)
{
    const gpio_pull_mode_t mode = on ? GPIO_PULLUP_ONLY : GPIO_FLOATING;
    esp_err_t e1 = gpio_set_pull_mode(PMBUS_SDA_GPIO, mode);
    esp_err_t e2 = gpio_set_pull_mode(PMBUS_SCL_GPIO, mode);
    if (e1 != ESP_OK) return e1;
    if (e2 != ESP_OK) return e2;
    s_pullup = on;
    ESP_LOGW(TAG, "PMBus 内部弱上拉：%s", on ? "开（约45k，仅应急）" : "关（依赖外部上拉）");
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 事务原语                                                            */
/* ------------------------------------------------------------------ */
static void stat_err(esp_err_t ret)
{
    s_stats.last_err = ret;
    if (ret == ESP_ERR_TIMEOUT) {
        s_stats.nack++;
    } else {
        s_stats.other_err++;
    }
}

void pmbus_get_stats(pmbus_stats_t *out)
{
    if (out) {
        *out = s_stats;
    }
}

void pmbus_reset_stats(void)
{
    memset(&s_stats, 0, sizeof(s_stats));
}

esp_err_t pmbus_xfer(uint8_t addr7, const uint8_t *wbuf, size_t wlen,
                     uint8_t *rbuf, size_t rlen)
{
    if (s_bus == NULL || addr7 < PMBUS_ADDR_MIN || addr7 > PMBUS_ADDR_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (wlen == 0 || wlen + 1 > 32 || rlen + 1 > 32) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (rbuf != NULL && rlen == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    /*
     * 组报文：[wbuf..., PEC]
     * 写方向 PEC 覆盖「写地址字节 + 命令 + 数据」。
     */
    uint8_t msg[33];
    {
        uint8_t seq[33];
        seq[0] = (uint8_t)(addr7 << 1);
        memcpy(&seq[1], wbuf, wlen);
        memcpy(msg, wbuf, wlen);
        msg[wlen] = pmbus_pec(seq, wlen + 1);
    }
    const size_t msg_len = wlen + 1;              /* 含 PEC */
    const size_t rd_len  = (rbuf != NULL) ? rlen + 1 : 0;   /* 数据 + PEC */

    /*
     * ⚠️⚠️ 关键：PMBus 的读和写，报文结构**不一样**。
     *
     *   写：S addr+W, cmd, data..., PEC, P     ← PEC 在末尾
     *   读：S addr+W, cmd, Sr addr+R, data..., PEC
     *        ↑ 写阶段**只有 cmd，没有 PEC**；PEC 在读的数据后面
     *
     * 早期实现给读的写阶段也塞了 PEC，结果电源把那个 PEC 字节当成
     * "第二条命令"，所有读数全错（PEC 校验永远失败、block read 的
     * count 读出 63 这种垃圾值）。这是最隐蔽的一个 bug。
     */
    const uint8_t *wphase   = (rbuf != NULL) ? wbuf : msg;
    const size_t   wph_len  = (rbuf != NULL) ? wlen : msg_len;

    const int64_t t0 = esp_timer_get_time();
    s_stats.tx++;

    uint8_t rx[33] = {0};
    esp_err_t ret;

    if (s_bb_mode) {
        lock();
        ret = bb_xfer(addr7, wphase, wph_len, rbuf ? rx : NULL, rbuf ? rd_len : 0);
        unlock();
    } else {
        ret = ensure_dev(addr7);
        if (ret == ESP_OK) {
            if (rbuf == NULL) {
                ret = i2c_master_transmit(s_dev, msg, msg_len, I2C_IO_TIMEOUT_MS);
            } else {
                ret = i2c_master_transmit_receive(s_dev, wbuf, wlen, rx, rd_len,
                                                 I2C_IO_TIMEOUT_MS);
            }
        }
    }

    s_stats.last_us = (uint32_t)(esp_timer_get_time() - t0);
    if (ret != ESP_OK) {
        stat_err(ret);
        return ret;
    }
    if (rbuf == NULL) {
        return ESP_OK;                       /* 纯写，没有 PEC 要校验 */
    }

    /*
     * 读方向 PEC 覆盖：addr+W, 命令, addr+R, 数据 —— 读完才能算。
     * （这与写方向不同，写方向不含读地址字节，是 PMBus 规范的定义。）
     */
    uint8_t seq[66];
    size_t n = 0;
    seq[n++] = (uint8_t)(addr7 << 1);            /* addr + W */
    memcpy(&seq[n], wbuf, wlen);
    n += wlen;
    seq[n++] = (uint8_t)((addr7 << 1) | 0x01);   /* addr + R */
    memcpy(&seq[n], rx, rlen);
    n += rlen;

    const uint8_t calc = pmbus_pec(seq, n);
    if (calc != rx[rlen]) {
        s_stats.pec_err++;
        s_stats.last_err = ESP_ERR_INVALID_CRC;
        ESP_LOGW(TAG, "PEC 校验失败 cmd=0x%02X 期望0x%02X 收到0x%02X",
                 wbuf[0], calc, rx[rlen]);
        return ESP_ERR_INVALID_CRC;
    }

    memcpy(rbuf, rx, rlen);
    s_stats.rx++;
    return ESP_OK;
}
esp_err_t pmbus_write_byte(uint8_t addr7, uint8_t cmd, uint8_t val)
{
    uint8_t w[2] = {cmd, val};
    return pmbus_xfer(addr7, w, 2, NULL, 0);
}

esp_err_t pmbus_write_word(uint8_t addr7, uint8_t cmd, uint16_t val)
{
    /* PMBus 规定 word 数据先发 LSB 再发 MSB */
    uint8_t w[3] = {cmd, (uint8_t)(val & 0xFF), (uint8_t)(val >> 8)};
    return pmbus_xfer(addr7, w, 3, NULL, 0);
}

esp_err_t pmbus_send_byte(uint8_t addr7, uint8_t cmd)
{
    uint8_t w[1] = {cmd};
    return pmbus_xfer(addr7, w, 1, NULL, 0);
}

esp_err_t pmbus_read_byte_raw(uint8_t addr7, uint8_t cmd, uint8_t *val)
{
    if (val == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t w[1] = {cmd};
    return pmbus_xfer(addr7, w, 1, val, 1);
}

esp_err_t pmbus_read_word(uint8_t addr7, uint8_t cmd, uint16_t *val)
{
    if (val == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t w[1] = {cmd};
    uint8_t r[2] = {0, 0};
    esp_err_t ret = pmbus_xfer(addr7, w, 1, r, 2);
    if (ret == ESP_OK) {
        *val = (uint16_t)(r[0] | ((uint16_t)r[1] << 8));   /* LSB first */
    }
    return ret;
}

/*
 * SMBus Block Read：S addr+W, cmd, Sr addr+R, count, data[count], PEC
 *
 * ⚠️ 两个坑：
 *  1) 写阶段**不能**带 PEC（跟 word read 是同一个毛病，见 pmbus_xfer 的注释）；
 *  2) 数据长度是变量，所以没法用 pmbus_xfer 的定长接口 —— 这里单独实现，
 *     用 bit-bang 先读 count，再按 count 继续读，最后把 PEC 一起校验。
 *     （不能"读满 32 字节再找 PEC"：从机在最后一个字节后会回 NAK 结束，
 *       主控多打时钟会让从机一直吐 0xFF 或直接错位。）
 */
esp_err_t pmbus_read_block(uint8_t addr7, uint8_t cmd, uint8_t *buf, size_t cap, size_t *len)
{
    if (buf == NULL || len == NULL || cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *len = 0;
    if (s_bus == NULL || addr7 < PMBUS_ADDR_MIN || addr7 > PMBUS_ADDR_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_bb_mode) {
        /* 硬件外设路径：保留原实现（同一块板子上跑不通，仅作对照） */
        esp_err_t ret = ensure_dev(addr7);
        if (ret != ESP_OK) {
            stat_err(ret);
            return ret;
        }
        const size_t want = (cap < 32) ? cap : 32;
        uint8_t rx[34];
        const size_t rlen = want + 2;
        const int64_t t0 = esp_timer_get_time();
        ret = i2c_master_transmit_receive(s_dev, &cmd, 1, rx, rlen, I2C_IO_TIMEOUT_MS);
        s_stats.last_us = (uint32_t)(esp_timer_get_time() - t0);
        s_stats.tx++;
        if (ret != ESP_OK) {
            stat_err(ret);
            return ret;
        }
        const uint8_t c = rx[0];
        if (c == 0 || c > want) {
            s_stats.other_err++;
            return ESP_ERR_INVALID_SIZE;
        }
        uint8_t seq[48];
        size_t n = 0;
        seq[n++] = (uint8_t)(addr7 << 1);
        seq[n++] = cmd;
        seq[n++] = (uint8_t)((addr7 << 1) | 0x01);
        memcpy(&seq[n], rx, (size_t)c + 1);
        n += (size_t)c + 1;
        if (pmbus_pec(seq, n) != rx[c + 1]) {
            s_stats.pec_err++;
            return ESP_ERR_INVALID_CRC;
        }
        memcpy(buf, &rx[1], c);
        *len = c;
        s_stats.rx++;
        return ESP_OK;
    }

    /* ---- bit-bang 路径 ---- */
    esp_err_t result = ESP_FAIL;
    lock();
    for (int attempt = 0; attempt < 3; attempt++) {
        bb_pins_init();

        if (!gpio_get_level(PMBUS_SDA_GPIO) || !gpio_get_level(PMBUS_SCL_GPIO)) {
            for (int i = 0; i < 9; i++) {
                bb_scl(0); bb_delay();
                bb_scl_release_wait();
            }
            bb_stop();
        }

        bb_start();
        if (!bb_write_byte((uint8_t)(addr7 << 1))) {   /* 地址 + 写 */
            bb_stop();
            result = ESP_ERR_INVALID_RESPONSE;
            esp_rom_delay_us(300);
            continue;
        }
        if (!bb_write_byte(cmd)) {                     /* 命令，不带 PEC */
            bb_stop();
            result = ESP_ERR_INVALID_RESPONSE;
            esp_rom_delay_us(300);
            continue;
        }

        /* 重复起始 -> 读 */
        bb_sda(1); bb_delay();
        bb_scl_release_wait();
        bb_start();
        if (!bb_write_byte((uint8_t)((addr7 << 1) | 0x01))) {
            bb_stop();
            result = ESP_ERR_INVALID_RESPONSE;
            esp_rom_delay_us(300);
            continue;
        }

        const uint8_t count = bb_read_byte(true);      /* count，后面还有数据 -> ACK */
        if (count == 0 || count > cap || count > 32) {
            /* 打断这次传输：读完 PEC 位置就走人 */
            bb_read_byte(false);
            bb_stop();
            result = ESP_ERR_INVALID_SIZE;
            ESP_LOGW(TAG, "block read cmd=0x%02X count=%u 异常(cap=%u)",
                     cmd, (unsigned)count, (unsigned)cap);
            esp_rom_delay_us(300);
            continue;
        }

        uint8_t data[32];
        for (size_t i = 0; i < count; i++) {
            data[i] = bb_read_byte(true);              /* 数据，继续 ACK */
        }
        const uint8_t got_pec = bb_read_byte(false);   /* PEC，最后回 NAK */
        bb_stop();

        /* PEC = CRC(addr+W, cmd, addr+R, count, data[count]) */
        uint8_t seq[48];
        size_t n = 0;
        seq[n++] = (uint8_t)(addr7 << 1);
        seq[n++] = cmd;
        seq[n++] = (uint8_t)((addr7 << 1) | 0x01);
        seq[n++] = count;
        memcpy(&seq[n], data, count);
        n += count;

        const uint8_t calc = pmbus_pec(seq, n);
        if (calc != got_pec) {
            s_stats.pec_err++;
            s_stats.last_err = ESP_ERR_INVALID_CRC;
            ESP_LOGW(TAG, "block read cmd=0x%02X PEC 失败 期望0x%02X 收到0x%02X",
                     cmd, calc, got_pec);
            result = ESP_ERR_INVALID_CRC;
            esp_rom_delay_us(300);
            continue;
        }

        memcpy(buf, data, count);
        *len = count;
        s_stats.rx++;
        result = ESP_OK;
        break;
    }
    unlock();
    return result;
}
const char *pmbus_speed_name(uint32_t hz)
{
    if (hz >= 380000) return "400K";
    if (hz >= 90000)  return "100K";
    if (hz >= 45000)  return "50K";
    return "LOW";
}

/* ================================================================== */
/* 软件位翻转（bit-bang）I2C —— 本项目的**主传输方式**                */
/*                                                                    */
/* 为什么不用 ESP-IDF 的 i2c_master 外设：                             */
/*   实测这块板子上硬件外设完全扫不到任何从机（0 个），而同样的引脚、   */
/*   同样的上拉，用纯 GPIO 翻转（bit-bang）立刻就能扫到电源（0x4B）。   */
/*   说明电源、接线、上拉都没问题，是 i2c_master 外设在这块板子上       */
/*   发不出波形（怀疑 GPIO15/16 的 IO_MUX 路由或外设状态残留）。        */
/*                                                                    */
/* 为什么 bit-bang 在这里完全够用：                                    */
/*   PMBus 规范最高 400kHz，CC3500 出厂默认还是 100kHz；一次 word      */
/*   读写也就几十个时钟，10kHz 下单次事务约 2-3ms。而 datasheet 要求   */
/*   连续回读不得快于 1 秒 —— 性能瓶颈根本不在总线上，bit-bang 的       */
/*   速度足够，换来的是"一定能通"。                                   */
/*                                                                    */
/* 时序用 esp_rom_delay_us（不受 FreeRTOS tick 影响）。                */
/* ================================================================== */

#define BB_DELAY_US   PMBUS_BB_HALF_US

/* bit-bang 模式下不需要 I2C 外设，但保留 s_bus 用于总线复位/状态查询 */


bool pmbus_bb_mode(void)  { return s_bb_mode; }
void pmbus_set_bb_mode(bool on) { s_bb_mode = on; }

/*
 * 半周期延时：固定 50us（10kHz）。
 *
 * ⚠️ 试过按设置速率自适应（25kHz/50kHz），结果通信变得不稳定 ——
 *    因为 bb_scl_release_wait() 里已经有等待逻辑，再叠加可变的半周期延时
 *    会让 SCL 高/低电平时间比例漂移，从机偶尔认错位。
 *
 *    而且这里**根本不需要快**：datasheet 要求连续回读不得快于 1 秒，
 *    一次 word 读写 2~3ms 完全够用。稳定压倒一切，固定 10kHz。
 */
static inline void bb_delay(void)
{
    esp_rom_delay_us(PMBUS_BB_HALF_US);
}

/* 把两根线都切成开漏输出（1 = 释放，靠外部上拉拉高） */
static void bb_pins_init(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << PMBUS_SDA_GPIO) | (1ULL << PMBUS_SCL_GPIO),
        .mode = GPIO_MODE_INPUT_OUTPUT_OD,   /* 开漏 + 可读 */
        .pull_up_en = GPIO_PULLUP_DISABLE,   /* 完全依赖外部上拉 */
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);
    gpio_set_level(PMBUS_SDA_GPIO, 1);
    gpio_set_level(PMBUS_SCL_GPIO, 1);
    bb_delay();
}

static inline void bb_sda(int v) { gpio_set_level(PMBUS_SDA_GPIO, v); }
static inline void bb_scl(int v) { gpio_set_level(PMBUS_SCL_GPIO, v); }
static inline int  bb_sda_read(void) { return gpio_get_level(PMBUS_SDA_GPIO); }

/* 释放 SCL 并等它真的变高（从机可能 clock-stretch，最长 25ms） */
static bool bb_scl_release_wait(void)
{
    bb_scl(1);
    for (int i = 0; i < 800; i++) {        /* 累计 ~32ms > 从机的 25ms 上限 */
        if (gpio_get_level(PMBUS_SCL_GPIO)) {
            return true;
        }
        esp_rom_delay_us(40);
    }
    return false;                          /* 超时：从机一直拉着 SCL */
}

static void bb_start(void)
{
    bb_sda(1); bb_scl_release_wait();
    bb_sda(0); bb_delay();                 /* SDA 下降沿，SCL 高 */
    bb_scl(0); bb_delay();
}

static void bb_stop(void)
{
    bb_sda(0); bb_delay();
    bb_scl_release_wait();
    bb_sda(1); bb_delay();                 /* SDA 上升沿，SCL 高 */
}

/* 发一个字节，返回 true = 从机 ACK */
static bool bb_write_byte(uint8_t b)
{
    for (int i = 7; i >= 0; i--) {
        bb_sda((b >> i) & 1);
        bb_delay();
        bb_scl_release_wait();
        bb_scl(0); bb_delay();
    }
    /* 第 9 个时钟：释放 SDA，读从机 ACK */
    bb_sda(1); bb_delay();
    bb_scl_release_wait();
    const int ack = (bb_sda_read() == 0);
    bb_scl(0); bb_delay();
    return ack;
}

/* 读一个字节，ack=true 表示主控要回 ACK（还有后续字节） */
static uint8_t bb_read_byte(bool ack)
{
    uint8_t b = 0;
    bb_sda(1);                             /* 释放，让从机驱动 */
    for (int i = 7; i >= 0; i--) {
        bb_delay();
        bb_scl_release_wait();
        b = (uint8_t)((b << 1) | (bb_sda_read() ? 1 : 0));
        bb_scl(0); bb_delay();
    }
    /* 第 9 个时钟：主控回 ACK/NAK */
    bb_sda(ack ? 0 : 1);
    bb_delay();
    bb_scl_release_wait();
    bb_scl(0); bb_delay();
    bb_sda(1);
    return b;
}

/*
 * 带重试的 bit-bang 事务。语义与 pmbus_xfer 完全一致，只是底层换成 GPIO。
 *
 * 注意重试的必要性：datasheet 说从机的 I2C 控制器在总线空闲 5 秒后会
 * 自复位，复位的那几微秒里不认命令（"the I2C µController may not recognize
 * a command sent to it"）。扫描/轮询间隔正好跨过这个窗口，所以重试一次很值。
 */
static esp_err_t bb_xfer_once(uint8_t addr7, const uint8_t *wbuf, size_t wlen,
                              uint8_t *rbuf, size_t rlen)
{
    bb_pins_init();

    /* 起始前先确认总线是空闲的（两根线都是高） */
    if (!gpio_get_level(PMBUS_SDA_GPIO) || !gpio_get_level(PMBUS_SCL_GPIO)) {
        /* 总线被 hold：打 9 个时钟放出从机 */
        for (int i = 0; i < 9; i++) {
            bb_scl(0); bb_delay();
            bb_scl_release_wait();
        }
        bb_stop();
        bb_delay();
        if (!gpio_get_level(PMBUS_SDA_GPIO) || !gpio_get_level(PMBUS_SCL_GPIO)) {
            return ESP_ERR_TIMEOUT;
        }
    }

    bb_start();

    /* 地址 + 写 */
    if (!bb_write_byte((uint8_t)(addr7 << 1))) {
        bb_stop();
        return ESP_ERR_INVALID_RESPONSE;   /* NACK */
    }

    /* 命令 / 数据 */
    for (size_t i = 0; i < wlen; i++) {
        if (!bb_write_byte(wbuf[i])) {
            bb_stop();
            return ESP_ERR_INVALID_RESPONSE;
        }
    }

    if (rbuf != NULL) {
        /* 重复起始，切到读 */
        bb_sda(1); bb_delay();
        bb_scl_release_wait();
        bb_start();

        if (!bb_write_byte((uint8_t)((addr7 << 1) | 0x01))) {
            bb_stop();
            return ESP_ERR_INVALID_RESPONSE;
        }
        for (size_t i = 0; i < rlen; i++) {
            rbuf[i] = bb_read_byte(i + 1 < rlen);   /* 最后一个字节回 NAK */
        }
    }

    bb_stop();
    return ESP_OK;
}

static esp_err_t bb_xfer(uint8_t addr7, const uint8_t *wbuf, size_t wlen,
                         uint8_t *rbuf, size_t rlen)
{
    esp_err_t ret = ESP_FAIL;
    for (int attempt = 0; attempt < 3; attempt++) {
        ret = bb_xfer_once(addr7, wbuf, wlen, rbuf, rlen);
        if (ret == ESP_OK) {
            return ESP_OK;
        }
        esp_rom_delay_us(300);
    }
    return ret;
}

bool pmbus_bb_probe(uint8_t addr7)
{
    lock();
    bb_pins_init();
    bb_start();
    const bool ack = bb_write_byte((uint8_t)(addr7 << 1));
    bb_stop();
    unlock();
    return ack;
}

int pmbus_bb_scan(uint8_t *found, size_t cap)
{
    int n = 0;
    lock();
    bb_pins_init();

    /* 先做一次总线复位：如果从机卡在半个字节里，9 个时钟能把它放出来 */
    for (int i = 0; i < 9; i++) {
        bb_scl(0); bb_delay();
        bb_scl_release_wait();
    }
    bb_stop();

    for (uint8_t a = PMBUS_ADDR_MIN; a <= PMBUS_ADDR_MAX; a++) {
        /* 每个地址试两次（从机 5 秒空闲自复位窗口可能吃掉一条命令） */
        bool ack = false;
        for (int try = 0; try < 2 && !ack; try++) {
            bb_start();
            ack = bb_write_byte((uint8_t)(a << 1));
            bb_stop();
            if (!ack) {
                esp_rom_delay_us(200);
            }
        }
        if (ack) {
            if (found != NULL && n < (int)cap) {
                found[n] = a;
            }
            n++;
            ESP_LOGW(TAG, "bit-bang 发现设备：0x%02X", a);
        }
    }

    unlock();
    return n;
}

esp_err_t pmbus_bb_compare(pmbus_bbtest_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    if (s_bus == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    pmbus_bus_levels(&out->sda_high, &out->scl_high);

    /* 先跑硬件外设扫描 */
    uint8_t f1[16];
    size_t n1 = 0;
    pmbus_scan(f1, sizeof(f1), &n1);
    out->i2c_scan_found = (int)n1;

    /* 再跑 bit-bang 扫描 */
    uint8_t f2[16];
    const int n2 = pmbus_bb_scan(f2, sizeof(f2));
    out->devices_found = n2;
    out->first_addr = (n2 > 0) ? f2[0] : 0;

    return ESP_OK;
}