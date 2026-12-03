#ifndef __PID_H
#define __PID_H

#include "main.h"

/* 增量式 PID：输出为本次控制量增量，无需独立积分状态，天然免积分饱和 */
typedef struct {
    float kp;           /* 比例系数 */
    float ki;           /* 积分系数（按采样次数累加，不含 dt） */
    float kd;           /* 微分系数 */
    float out_limit;    /* 单次输出增量绝对值上限 */
    float err_prev;     /* 上一次误差 e(k-1) */
    float err_prev2;    /* 上上次误差 e(k-2) */
} PidInc_t;

/* 函数接口 */
void  PidInc_Init(PidInc_t *pid, float kp, float ki, float kd, float out_limit);  /* 初始化参数并清历史 */
void  PidInc_Reset(PidInc_t *pid);                  /* 清空历史误差，丢目标或切换目标时调用 */
float PidInc_Calc(PidInc_t *pid, float err);        /* 输入本次误差，返回限幅后的增量 */

#endif /* __PID_H */
