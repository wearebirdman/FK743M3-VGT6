#ifndef __GIMBAL_TASK_H
#define __GIMBAL_TASK_H

#include "main.h"

#include <stdbool.h>

/* ========== 机械行程与装配补偿 ========== */
#define GIMBAL_PAN_LIMIT_DEG        60.0f   /* 水平轴允许行程 ±60 度 */
#define GIMBAL_TILT_LIMIT_DEG       30.0f   /* 俯仰轴允许行程 ±30 度 */
#define GIMBAL_PAN_TRIM_DEG         0.0f    /* 水平轴装配中位补偿，画面整体偏斜时微调 */
#define GIMBAL_TILT_TRIM_DEG        0.0f    /* 俯仰轴装配中位补偿，画面整体偏斜时微调 */

/* ========== 追踪控制参数 ==========
 * 增量式 PID：Δθ = Kp·Δe + Ki·e + Kd·(e−2e₁+e₂)
 * 注意三者的作用对象不同：Ki 作用于误差本身（主响应），Kp 只对误差变化量响应（超前/阻尼），
 * Kd 对误差二阶差分响应，质心抖动时噪声会被放大，非必要不开 */
#define GIMBAL_PAN_DIR              (-1)    /* 水平轴方向符号：目标在画面右侧时的转向，反装改 1 */
#define GIMBAL_TILT_DIR             1       /* 俯仰轴方向符号：目标在画面下方时的转向，装反改 -1 */
#define GIMBAL_DEADZONE_PX          6       /* 偏差死区，±6 像素内不动作，避免中心来回抖 */
#define GIMBAL_STEP_LIMIT_DEG       3.0f    /* 单帧最大角度增量，抑制大误差时的超调 */
#define GIMBAL_KP                   0.0f    /* 误差变化量增益，暂不参与 */
#define GIMBAL_KI                   0.04f   /* 主响应增益（度/像素）：约每帧走完 1/5 误差 */
#define GIMBAL_KD                   0.0f    /* 误差二阶差分增益，暂不参与 */
#define GIMBAL_LOST_FRAMES_MAX      3U      /* 连续丢帧达到该值后复位控制器并保持姿态 */

/* 函数接口 */
void Gimbal_Init(void);                                          /* 创建云台任务（需在 osKernelStart 之前调用） */
void Gimbal_Proc(void *argument);                                /* 云台任务主体 */
void Gimbal_MoveTo(float pan_deg, float tilt_deg);               /* 设置两轴目标角度，超出行程自动限幅 */
void Gimbal_PushTarget(bool valid, int16_t dx_px, int16_t dy_px);/* 视觉任务每帧调用：更新偏差并唤醒云台任务 */

#endif /* __GIMBAL_TASK_H */
