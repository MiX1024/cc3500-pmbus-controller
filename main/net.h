#pragma once

/*
 * net.h —— 网络层占位（第一阶段不做 WiFi）
 *
 * 用户选择「先做本地，net.c 留接口以后再加」，所以这里只保留最小骨架：
 * 所有对外符号都是空实现，main.c 可以照常调用；等以后接 WiFi + 网页时，
 * 把 net.c 的实现补上即可，main.c 与 ui.c 都不用改。
 */

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 启动网络（当前为空实现，只打一条日志） */
void net_init(void);

/* 主循环里周期调用（当前为空实现） */
void net_tick(void);

/* 网络是否就绪（当前恒 false，UI 用它决定是否显示 WiFi 图标） */
bool net_ready(void);

#ifdef __cplusplus
}
#endif
