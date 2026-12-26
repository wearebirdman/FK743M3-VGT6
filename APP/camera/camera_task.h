#ifndef __CAMERA_TASK_H
#define __CAMERA_TASK_H

#include "main.h"

/* 摄像头工作状态：UI 页面按状态决定显示内容（启动中 / 采集中 / 失败） */
typedef enum {
    CAM_STATE_IDLE = 0,     /* 未上电，传感器掉电，不占用显示 */
    CAM_STATE_STARTING,     /* 正在上电、初始化、下载 AF 固件 */
    CAM_STATE_RUNNING,      /* 采集中，整帧直推 LCD（持有显示所有权） */
    CAM_STATE_ERROR,        /* 启动失败，详见 Camera_GetError() */
} CamState_t;

/* 启动失败原因 */
typedef enum {
    CAM_FAIL_NONE = 0,
    CAM_FAIL_SENSOR,        /* 传感器探测或初始化失败 */
    CAM_FAIL_DISPLAY,       /* 显示所有权被占用（UI 尚未释放） */
    CAM_FAIL_CAPTURE,       /* DCMI 采集启动失败 */
    CAM_FAIL_TIMEOUT,       /* 启动超时：由 UI 侧计时判定，摄像头任务不会上报此值 */
} CamFail_t;

/* 函数接口 */
void       Camera_Init(void);            /* 创建采集任务（需在 osKernelStart 之前调用） */
void       Camera_Proc(void *argument);  /* 采集任务主体 */

void       Camera_Start(void);           /* 请求启动（异步，结果经 Camera_GetState 查询） */
void       Camera_Stop(void);            /* 请求停止（异步，传感器掉电并释放显示） */
CamState_t Camera_GetState(void);
CamFail_t  Camera_GetError(void);        /* 最近一次启动失败原因 */

#endif /* __CAMERA_TASK_H */
