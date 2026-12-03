#include "servo.h"

#include "tim.h"

/* ========== 内部实现 ========== */

/* 按编号取对应比较通道 */
static uint32_t Servo_GetChannel(ServoId_t id)
{
    return (id == SERVO_ID_PAN) ? SERVO_PAN_CHANNEL : SERVO_TILT_CHANNEL;
}

/* 写入比较寄存器：CCR 单位即 us，预装载在下个更新事件生效 */
static void Servo_WritePulse(ServoId_t id, uint16_t pulse_us)
{
    __HAL_TIM_SET_COMPARE(&htim12, Servo_GetChannel(id), (uint32_t)pulse_us);
}

/* ========== 对外接口 ========== */

/* 上电初始化：启动两路 PWM 并回中位，避免舵机停在未知位置 */
void Servo_Init(void)
{
    (void)HAL_TIM_PWM_Start(&htim12, SERVO_PAN_CHANNEL);
    (void)HAL_TIM_PWM_Start(&htim12, SERVO_TILT_CHANNEL);

    Servo_WritePulse(SERVO_ID_PAN, SERVO_PULSE_MID);
    Servo_WritePulse(SERVO_ID_TILT, SERVO_PULSE_MID);
}

/* 设置脉宽（us），用于直接定位或装配微调 */
void Servo_SetPulse(ServoId_t id, uint16_t pulse_us)
{
    if (pulse_us < SERVO_PULSE_MIN)
        pulse_us = SERVO_PULSE_MIN;
    else if (pulse_us > SERVO_PULSE_MAX)
        pulse_us = SERVO_PULSE_MAX;

    Servo_WritePulse(id, pulse_us);
}

/* 设置角度（度，支持小数），0 度为中位，换算后四舍五入到整数微秒 */
void Servo_SetAngle(ServoId_t id, float angle_deg)
{
    if (angle_deg < -(float)SERVO_ANGLE_LIMIT)
        angle_deg = -(float)SERVO_ANGLE_LIMIT;
    else if (angle_deg > (float)SERVO_ANGLE_LIMIT)
        angle_deg = (float)SERVO_ANGLE_LIMIT;

    float pulse = (float)SERVO_PULSE_MID
                  + angle_deg * ((float)(SERVO_PULSE_MAX - SERVO_PULSE_MID) / (float)SERVO_ANGLE_LIMIT);

    Servo_SetPulse(id, (uint16_t)(pulse + 0.5f));
}
