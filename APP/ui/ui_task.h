#ifndef __UI_TASK_H
#define __UI_TASK_H

#include "main.h"

#include <stdbool.h>

/* 函数接口 */
void UI_Init(void);                          /* 创建 UI 任务（需在 osKernelStart 之前调用） */
void UI_Proc(void *argument);                /* UI 任务主体：LVGL 初始化 + 周期跑 lv_timer_handler */

void UI_PostKey(uint32_t key);               /* 投递一个 LVGL 键值（串口任务调用，缓冲满丢弃新键） */
bool UI_PopKey(uint32_t *key);               /* 取出一个键值（UI 任务调用：LVGL 输入设备与摄像头页状态机共用） */
void UI_FlushKeys(void);                     /* 清空键值缓冲与"补松开"状态（页面切换时调用，防残留键误触发新页面） */

#endif /* __UI_TASK_H */
