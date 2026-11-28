#pragma once

/*
 * cli.h —— 串口命令行（UART0 / COM8，115200）
 *
 * 用途：不用网页也能完整验证 PMBus。所有命令都走和 UI 相同的业务层（psu.c），
 * 所以在这儿测通了，屏幕上的功能必然可用。
 *
 * 命令清单见 `help`。输入单行 + 回车即可。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 启动 CLI 任务（独立 task，优先级低于主循环） */
void cli_init(void);

#ifdef __cplusplus
}
#endif
