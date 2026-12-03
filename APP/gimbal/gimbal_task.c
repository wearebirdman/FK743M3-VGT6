#include "gimbal_task.h"

#include "cmsis_os2.h"
#include "FreeRTOS.h"
#include "task.h"

#include "pid.h"
#include "servo.h"
#include "usart.h"

/* ========== 任务参数 ========== */
#define GIMBAL_TASK_STACK       (256U * 4U)     /* 1 KB，任务只做限幅换算与 PWM 写入 */

static osThreadId_t s_GimbalTaskHandle;         /* 任务句柄（视觉任务通知目标） */
static PidInc_t s_PanPid;                       /* 水平轴增量式 PID */
static PidInc_t s_TiltPid;                      /* 俯仰轴增量式 PID */
static float s_PanAngle = 0.0f;                 /* 水平轴当前角度（度） */
static float s_TiltAngle = 0.0f;                /* 俯仰轴当前角度（度） */
static uint32_t s_LostFrames = 0U;              /* 连续丢帧计数 */
static volatile bool s_TargetValid = false;     /* 最近一帧是否有目标 */
static volatile int16_t s_TargetDx = 0;         /* 水平像素偏差（右为正） */
static volatile int16_t s_TargetDy = 0;         /* 垂直像素偏差（下为正） */

/* ========== 角度输出 ========== */

/* 目标角度先按机械行程限幅，再叠加装配补偿后交给舵机驱动 */
void Gimbal_MoveTo(float pan_deg, float tilt_deg)
{
    if (pan_deg < -GIMBAL_PAN_LIMIT_DEG)
        pan_deg = -GIMBAL_PAN_LIMIT_DEG;
    else if (pan_deg > GIMBAL_PAN_LIMIT_DEG)
        pan_deg = GIMBAL_PAN_LIMIT_DEG;

    if (tilt_deg < -GIMBAL_TILT_LIMIT_DEG)
        tilt_deg = -GIMBAL_TILT_LIMIT_DEG;
    else if (tilt_deg > GIMBAL_TILT_LIMIT_DEG)
        tilt_deg = GIMBAL_TILT_LIMIT_DEG;

    s_PanAngle = pan_deg;
    s_TiltAngle = tilt_deg;

    Servo_SetAngle(SERVO_ID_PAN, pan_deg + GIMBAL_PAN_TRIM_DEG);
    Servo_SetAngle(SERVO_ID_TILT, tilt_deg + GIMBAL_TILT_TRIM_DEG);
}

/* ========== 帧接入 ========== */

/* 视觉任务每帧调用：缓存偏差并唤醒云台任务（高优先级写、低优先级读，读侧用临界区取快照） */
void Gimbal_PushTarget(bool valid, int16_t dx_px, int16_t dy_px)
{
    if (s_GimbalTaskHandle == NULL)
        return;

    s_TargetValid = valid;
    s_TargetDx = dx_px;
    s_TargetDy = dy_px;

    (void)xTaskNotifyGive((TaskHandle_t)s_GimbalTaskHandle);
}

/* ========== 单帧追踪 ========== */

/* 偏差经增量式 PID 得到角度增量；死区内只更新历史不输出，连续丢帧则复位控制器并保持姿态 */
static void Gimbal_TrackStep(void)
{
    bool valid;
    int16_t dx;
    int16_t dy;
    float pan_delta;
    float tilt_delta;

    taskENTER_CRITICAL();
    valid = s_TargetValid;
    dx = s_TargetDx;
    dy = s_TargetDy;
    taskEXIT_CRITICAL();

    if (!valid)
    {
        if (s_LostFrames < GIMBAL_LOST_FRAMES_MAX)
        {
            s_LostFrames++;
            if (s_LostFrames == GIMBAL_LOST_FRAMES_MAX)
            {
                PidInc_Reset(&s_PanPid);
                PidInc_Reset(&s_TiltPid);
            }
        }
        return;
    }

    s_LostFrames = 0U;

    /* 两轴都参与计算以保持误差历史连续，死区内的增量只丢弃不输出 */
    pan_delta = PidInc_Calc(&s_PanPid, (float)dx * (float)GIMBAL_PAN_DIR);
    tilt_delta = PidInc_Calc(&s_TiltPid, (float)dy * (float)GIMBAL_TILT_DIR);

    if ((dx > GIMBAL_DEADZONE_PX) || (dx < -GIMBAL_DEADZONE_PX))
        s_PanAngle += pan_delta;

    if ((dy > GIMBAL_DEADZONE_PX) || (dy < -GIMBAL_DEADZONE_PX))
        s_TiltAngle += tilt_delta;

    Gimbal_MoveTo(s_PanAngle, s_TiltAngle);
}

/* ========== 任务创建 ========== */

/* 创建云台任务，需在 osKernelStart 之前调用（main.c USER CODE 2） */
void Gimbal_Init(void)
{
    const osThreadAttr_t attr = {
        .name       = "Gimbal_Proc",
        .stack_size = GIMBAL_TASK_STACK,
        .priority   = osPriorityNormal,
    };

    PidInc_Init(&s_PanPid, GIMBAL_KP, GIMBAL_KI, GIMBAL_KD, GIMBAL_STEP_LIMIT_DEG);
    PidInc_Init(&s_TiltPid, GIMBAL_KP, GIMBAL_KI, GIMBAL_KD, GIMBAL_STEP_LIMIT_DEG);

    s_GimbalTaskHandle = osThreadNew(Gimbal_Proc, NULL, &attr);
}

/* ========== 任务主体 ========== */

void Gimbal_Proc(void *argument)
{
    (void)argument;

    /* ---- 启动 PWM 并回中位 ---- */
    Servo_Init();
    Gimbal_MoveTo(0.0f, 0.0f);
    Uart_Printf("[Gimbal] servo ready, pan/tilt centered\r\n");

    /* ---- 追踪循环：每个视觉帧跑一次，周期等于实际帧间隔 ---- */
    for (;;)
    {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        Gimbal_TrackStep();
    }
}
