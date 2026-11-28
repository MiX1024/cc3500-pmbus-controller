#pragma once

/*
 * pmbus.h —— PMBus/SMBus 底层（CC3500AC52FB2 用）
 *
 * 关键约束（来自 datasheet Rev 7.8）：
 *   1. **PEC 强制**：不带 PEC 的报文电源不应答（"The rectifier will not respond
 *      to commands without the trailing PEC"）。写、读、块读全部要带 CRC-8。
 *   2. PEC 多项式 C(x)=x^8+x^2+x+1（0x07），初值 0，不反射、无末尾异或。
 *      计算范围包含**写地址字节**；读操作还要把**读地址字节**算进去。
 *   3. 7 位地址固定为 0x40..0x4F（0100 A3 A2 A1 A0），由 Unit_ID/Rack_ID 分压决定。
 *   4. 从机可 clock-stretch 最长 25ms；总线被拉低 >35ms 单元会主动掉线；
 *      总线空闲 >5s 从机会自复位（自复位窗口内可能丢一条命令）。
 *   5. 100kHz / 400kHz 都支持，**出厂默认 100kHz**。
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* CC3500 的地址空间：0100 A3 A2 A1 A0 */
#define PMBUS_ADDR_MIN      0x40
#define PMBUS_ADDR_MAX      0x4F
/* 全局广播地址（只允许写，绝不能读） */
#define PMBUS_ADDR_BROADCAST 0x00

/* 默认 I2C 引脚（沿用 ECA 接 1452 的那两根线，现在接电源 SDA/SCL） */
#define PMBUS_SDA_GPIO      15
#define PMBUS_SCL_GPIO      16

/* 默认速率：按 datasheet 出厂值 100kHz。
 * 实测有外部上拉后可提到 400kHz（见 pmbus_set_speed / settings） */
#define PMBUS_DEFAULT_HZ    100000

typedef struct {
    uint32_t tx;          /* 已发送事务数 */
    uint32_t rx;          /* 成功接收事务数 */
    uint32_t pec_err;     /* PEC 校验失败次数 */
    uint32_t nack;        /* 从机 NACK / 无应答次数 */
    uint32_t other_err;   /* 其它错误（超时、总线忙等） */
    uint32_t last_us;     /* 最近一次事务耗时（微秒） */
    esp_err_t last_err;   /* 最近一次错误码 */
} pmbus_stats_t;

/* 初始化 I2C 主机总线（只建总线，不绑定具体从机地址） */
esp_err_t pmbus_init(void);

/* 扫描 0x40..0x4F，把有应答的地址写入 found[]，返回找到的个数。
 * 注意：扫描只发地址（write 位），不需要 PEC。 */
esp_err_t pmbus_scan(uint8_t *found, size_t cap, size_t *count);

/* 探测某个 7 位地址是否有应答（内部会真正读一次寄存器以确认不是"假 ACK"） */
bool pmbus_present(uint8_t addr7);

/* 返回总线是否已经被 PSU 拉死（SDA 一直低），并尝试总线恢复（发 9 个时钟） */
bool pmbus_bus_stuck(void);
esp_err_t pmbus_bus_recover(void);

/* 读 SDA/SCL 的真实空闲电平（true = 高）。
 * 诊断"完全收不到应答"时最有用：空闲时两根线都必须是高。 */
void pmbus_bus_levels(bool *sda, bool *scl);
/* 一句话中文诊断结论（内部调用 pmbus_bus_levels） */
const char *pmbus_bus_diagnosis(void);

/* 检测外部上拉电阻是否存在（把引脚改成内部下拉，看能否被拉高）。
 * 外部 4.7k 上拉 -> 分压约 3.0V -> true；没有外部上拉 -> 0V -> false。 */
void pmbus_pullup_test(bool *sda_pull, bool *scl_pull);

typedef struct {
    bool     sda_high;          /* 空闲电平（内部上拉时） */
    bool     scl_high;
    bool     sda_ext_pullup;    /* 外部上拉检测结果 */
    bool     scl_ext_pullup;
    bool     sda_can_pull_low;  /* 主控能否把线拉低（线路连通性） */
    bool     scl_can_pull_low;
    bool     sda_releases;      /* 放开后能否回到高 */
    bool     scl_releases;
    uint8_t  devices_found;     /* 扫描到的设备数 */
    uint8_t  first_addr;
} pmbus_hwtest_t;

/* 完整电气自检（会短暂改写 GPIO 方向，结束后恢复总线） */
esp_err_t pmbus_bus_hwtest(pmbus_hwtest_t *out);

/* ---------- 软件位翻转（bit-bang）I2C ----------
 *
 * 为什么需要它：ESP-IDF 的 i2c_master 外设在某些情况下（引脚被 USB/JTAG 占用、
 * 时钟配置、外设状态残留）会完全发不出波形，表现和"没接设备"一模一样。
 * 用纯 GPIO 翻转一个扫描，就能把"硬件/接线问题"和"驱动问题"彻底分开。
 *
 * 时序用 esp_rom_delay_us 做，10kHz 级别足够稳。
 */
#define PMBUS_BB_HALF_US   50     /* 半周期 50us -> 10kHz */

/* bit-bang 是否作为主传输方式（默认 true）。
 * 本板实测 ESP-IDF 的 i2c_master 外设发不出波形，bit-bang 能通。
 * 切回硬件外设用 CLI 的 `bb 0`。 */
bool pmbus_bb_mode(void);
void pmbus_set_bb_mode(bool on);

/* 用 bit-bang 扫描 0x40..0x4F，返回 ACK 的个数；found[] 写入地址 */
int pmbus_bb_scan(uint8_t *found, size_t cap);

/* bit-bang 探测单个地址（只发地址字节，看 ACK） */
bool pmbus_bb_probe(uint8_t addr7);

typedef struct {
    int      devices_found;   /* bit-bang 扫描找到的个数 */
    uint8_t  first_addr;
    int      i2c_scan_found;  /* 硬件 I2C 外设扫描找到的个数（对照） */
    bool     sda_high;
    bool     scl_high;
} pmbus_bbtest_t;

/* 对照测试：同时用硬件外设和 bit-bang 扫描，结论写进 out */
esp_err_t pmbus_bb_compare(pmbus_bbtest_t *out);

/* 速率（Hz）。改速率会重建设备句柄。 */
uint32_t pmbus_speed(void);
esp_err_t pmbus_set_speed(uint32_t hz);
/* 内部弱上拉开关（没有外部上拉时能勉强通讯，但 400kHz 下不可靠） */
esp_err_t pmbus_set_internal_pullup(bool on);
bool pmbus_internal_pullup(void);

/* ---------- PMBus 事务（全部自动带 PEC 并校验） ---------- */

/* Write Byte：S addr+W, cmd, data, PEC, P */
esp_err_t pmbus_write_byte(uint8_t addr7, uint8_t cmd, uint8_t val);

/* Write Word：S addr+W, cmd, dataL, dataH, PEC, P */
esp_err_t pmbus_write_word(uint8_t addr7, uint8_t cmd, uint16_t val);

/* Send Byte（无数据）：S addr+W, cmd, PEC, P （如 Clear_Faults 0x03） */
esp_err_t pmbus_send_byte(uint8_t addr7, uint8_t cmd);

/* Read Byte：S addr+W, cmd, Sr addr+R, data, PEC */
esp_err_t pmbus_read_byte_raw(uint8_t addr7, uint8_t cmd, uint8_t *val);

/* Read Word：S addr+W, cmd, Sr addr+R, dataL, dataH, PEC */
esp_err_t pmbus_read_word(uint8_t addr7, uint8_t cmd, uint16_t *val);

/* Block Read：第一个返回字节是 byte count（不含 PEC）。
 * buf 至少 cap 字节；*len 返回实际数据字节数（不含 count 与 PEC） */
esp_err_t pmbus_read_block(uint8_t addr7, uint8_t cmd, uint8_t *buf, size_t cap, size_t *len);

/* 直接收发（调试用）：先写 wbuf 再读 rbuf，两个方向都带 PEC。
 * rbuf == NULL 时只写。 */
esp_err_t pmbus_xfer(uint8_t addr7, const uint8_t *wbuf, size_t wlen,
                     uint8_t *rbuf, size_t rlen);

/* 计算 PEC（调用者不需关心，暴露出来供单元测试） */
uint8_t pmbus_pec(const uint8_t *data, size_t len);

void pmbus_get_stats(pmbus_stats_t *out);
void pmbus_reset_stats(void);

/* 速率 <-> 文本辅助（页面/日志显示） */
const char *pmbus_speed_name(uint32_t hz);

#ifdef __cplusplus
}
#endif
