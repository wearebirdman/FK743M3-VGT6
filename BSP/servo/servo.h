#ifndef __SERVO_H
#define __SERVO_H

#include "main.h"

#include "tim.h"

/* ========== 通道映射（TIM12 双通道 50Hz，1 tick = 1us） ========== */
#define SERVO_PAN_CHANNEL       TIM_CHANNEL_1       /* 水平舵机，PB14 */
#define SERVO_TILT_CHANNEL      TIM_CHANNEL_2       /* 俯仰舵机，PB15 */

/* ========== 行程参数（180 度舵机：0.5ms~2.5ms 对应 -90~+90 度） ========== */
#define SERVO_PULSE_MIN         500U                /* 最小脉宽，-90 度 */
#define SERVO_PULSE_MID         1500U               /* 中位脉宽，0 度 */
#define SERVO_PULSE_MAX         2500U               /* 最大脉宽，+90 度 */
#define SERVO_ANGLE_LIMIT       90                  /* 角度绝对值上限 */

/* 舵机编号 */
typedef enum {
    SERVO_ID_PAN = 0,       /* 水平轴 */
    SERVO_ID_TILT,          /* 俯仰轴 */
    SERVO_ID_COUNT,         /* 数量 */
} ServoId_t;

/* 函数接口 */
void Servo_Init(void);                                  /* 启动双通道 PWM，两轴停在中位 */
void Servo_SetPulse(ServoId_t id, uint16_t pulse_us);   /* 按脉宽设置，超出 0.5~2.5ms 自动限幅 */
void Servo_SetAngle(ServoId_t id, float angle_deg);     /* 按角度设置，超出 ±90 度自动限幅，0 度为中位 */

#endif /* __SERVO_H */
