#include "pid.h"

/* ========== 对外接口 ========== */

/* 写入增益与增量上限，同时复位历史误差 */
void PidInc_Init(PidInc_t *pid, float kp, float ki, float kd, float out_limit)
{
    pid->kp = kp;
    pid->ki = ki;
    pid->kd = kd;
    pid->out_limit = out_limit;

    PidInc_Reset(pid);
}

/* 清空历史误差：目标丢失或控制中断后重新开始时调用，避免微分项产生跳变 */
void PidInc_Reset(PidInc_t *pid)
{
    pid->err_prev = 0.0f;
    pid->err_prev2 = 0.0f;
}

/* 增量式计算：dU = Kp*(e-e1) + Ki*e + Kd*(e-2*e1+e2)，输出按上限限幅 */
float PidInc_Calc(PidInc_t *pid, float err)
{
    float delta = pid->kp * (err - pid->err_prev)
                  + pid->ki * err
                  + pid->kd * (err - 2.0f * pid->err_prev + pid->err_prev2);

    /* 历史保存原始误差，限幅只作用于输出，避免削顶后下一次微分失真 */
    pid->err_prev2 = pid->err_prev;
    pid->err_prev = err;

    if (delta > pid->out_limit)
        delta = pid->out_limit;
    else if (delta < -pid->out_limit)
        delta = -pid->out_limit;

    return delta;
}
