#include "net.h"

#include "esp_log.h"

static const char *TAG = "net";

/*
 * 第一阶段：不做 WiFi。
 *
 * 这个文件是**占位实现**，保证 main.c 的调用点现在就位。
 * 以后接网页控制台时，在这里补上：
 *   - nvs 读 WiFi 配置 + AP/STA 启动
 *   - httpd 服务 + WebSocket 状态推送
 *   - /api/vout、/api/out、/api/status 等接口（直接调 psu.c 的业务函数）
 *   - OTA
 * 业务层（psu.c/pmbus.c）不用改，UI 也不用改。
 */

void net_init(void)
{
    ESP_LOGI(TAG, "网络层未启用（第一阶段只做本地控制）。"
                  "预留接口：net_init/net_tick/net_ready");
}

void net_tick(void)
{
    /* 空实现 */
}

bool net_ready(void)
{
    return false;
}
