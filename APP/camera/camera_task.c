#include "camera_task.h"

#include "cmsis_os2.h"
#include "FreeRTOS.h"
#include "task.h"

#include "cam_dcmi.h"
#include "lcd_st7789.h"
#include "net_task.h"
#include "ov5640.h"
#include "usart.h"
#include "vision_task.h"

/* ========== 任务参数 ========== */
#define CAMERA_TASK_STACK       (512U * 4U)     /* 2 KB：vsnprintf + 8x8 旋转分块 + 采集调度/推屏 */
#define CAMERA_RETRY_MAX        3U              /* 探测芯片重试次数 */
#define CAMERA_PRINT_PERIOD     90U             /* 每 90 帧打印一次统计（30fps 下约 3s） */

/* 显示抽帧系数：1=每帧都显示（30fps 采集 → 30fps 显示），2=每两帧显示（30fps 采集 → 15fps 显示） */
#define CAMERA_DISPLAY_DIV      1U

static osThreadId_t s_CameraTaskHandle;         /* 任务句柄（ISR 通知目标） */

/* ========== 运行状态（UI 任务读、采集任务写） ========== */
static volatile CamState_t s_State     = CAM_STATE_IDLE;
static volatile CamFail_t  s_Error     = CAM_FAIL_NONE;
static volatile uint8_t    s_ReqStart  = 0U;    /* 启动请求 */
static volatile uint8_t    s_ReqStop   = 0U;    /* 停止请求 */

/* ========== 帧中断回调 ========== */

/* DCMI 帧完成中断里调用：仅唤醒采集任务，不做任何数据处理 */
static void Cam_FrameNotify(void)
{
    BaseType_t woken = pdFALSE;

    if (s_CameraTaskHandle != NULL)
    {
        vTaskNotifyGiveFromISR((TaskHandle_t)s_CameraTaskHandle, &woken);
        portYIELD_FROM_ISR(woken);
    }
}

/* ========== 任务创建 ========== */

/* 创建采集任务，需在 osKernelStart 之前调用（main.c USER CODE 2） */
void Camera_Init(void)
{
    const osThreadAttr_t attr = {
        .name       = "Camera_Proc",
        .stack_size = CAMERA_TASK_STACK,
        .priority   = osPriorityNormal,
    };

    s_CameraTaskHandle = osThreadNew(Camera_Proc, NULL, &attr);
}

/* ========== 启停请求（UI 任务调用） ========== */

static void Cam_WakeTask(void)
{
    if (s_CameraTaskHandle != NULL)
    {
        (void)xTaskNotifyGive((TaskHandle_t)s_CameraTaskHandle);
    }
}

void Camera_Start(void)
{
    taskENTER_CRITICAL();
    s_ReqStart = 1U;
    s_ReqStop  = 0U;
    taskEXIT_CRITICAL();

    Cam_WakeTask();
}

void Camera_Stop(void)
{
    taskENTER_CRITICAL();
    s_ReqStop  = 1U;
    s_ReqStart = 0U;
    taskEXIT_CRITICAL();

    Cam_WakeTask();
}

CamState_t Camera_GetState(void)
{
    return s_State;
}

CamFail_t Camera_GetError(void)
{
    return s_Error;
}

/* ========== 启动 / 停止 / 单帧处理 ========== */

/* 启动失败：掉电、释放显示、记录原因（不阻塞任务，交给 UI 显示） */
static void Cam_Fail(CamFail_t reason)
{
    LCD_Release(LCD_OWNER_CAMERA);
    OV5640_HwPowerDown();

    s_Error = reason;
    s_State = CAM_STATE_ERROR;
    Uart_Printf("[Cam] start fail (reason=%d)\r\n", (int)reason);
}

/* 上电 → 探测 → 初始化 → AF → 接管显示 → 启动 DCMI 双缓冲 */
static void Cam_DoStart(void)
{
    Ov5640Err_t err = OV5640_ERR_I2C;

    s_State = CAM_STATE_STARTING;
    s_Error = CAM_FAIL_NONE;

    /* 上电时序并探测芯片（失败重试） */
    for (uint32_t retry = 0; retry < CAMERA_RETRY_MAX && err != OV5640_OK; retry++)
    {
        OV5640_HwPowerOn();
        OV5640_SoftReset();
        err = OV5640_CheckId();
    }
    if (err != OV5640_OK)
    {
        Cam_Fail(CAM_FAIL_SENSOR);
        return;
    }

    /* 下发初始化表（RGB565）并设置 320x240 输出 */
    err = OV5640_Init(OV5640_PIXFMT_RGB565);
    if (err == OV5640_OK)
    {
        err = OV5640_SetFramesize(CAM_SENSOR_WIDTH, CAM_SENSOR_HEIGHT);
    }
    if (err != OV5640_OK)
    {
        Cam_Fail(CAM_FAIL_SENSOR);
        return;
    }

    /* 下载 AF 固件并启动持续自动对焦（失败不影响出图，仅无法对焦） */
    if (OV5640_AF_DownloadFirmware() == OV5640_OK)
    {
        OV5640_AF_TriggerContinuous();
        Uart_Printf("[Cam] AF ready (continuous)\r\n");
    }
    else
    {
        Uart_Printf("[Cam] AF firmware download fail\r\n");
    }

    /* 接管显示所有权：UI 任务在请求启动前必须已释放，否则这里失败 */
    if (!LCD_Acquire(LCD_OWNER_CAMERA))
    {
        Cam_Fail(CAM_FAIL_DISPLAY);
        return;
    }

    /* 启动 DCMI 双缓冲采集（整幅 320x240，硬件 DBM 交替写两块） */
    if (Cam_CaptureStart(Cam_FrameNotify) != CAM_OK)
    {
        Cam_Fail(CAM_FAIL_CAPTURE);
        return;
    }

    s_State = CAM_STATE_RUNNING;
    Uart_Printf("[Cam] 320x240 RGB565 capture 30fps, display 30fps\r\n");
}

/* 停止：等在途整帧发完 → 停采集 → 传感器掉电 → 释放显示 */
static void Cam_DoStop(void)
{
    LCD_WaitFlushIdle();
    (void)Cam_CaptureStop();
    OV5640_HwPowerDown();
    LCD_Release(LCD_OWNER_CAMERA);

    s_State = CAM_STATE_IDLE;
    Uart_Printf("[Cam] capture stopped\r\n");
}

/* 单帧处理：视觉 → 网络 → 裁切叠加推屏（30fps，与采集同帧率） */
static void Cam_ProcessFrame(void)
{
    const uint8_t *frame;
    uint32_t       frame_no;

    /* 成对取帧与帧号（临界区内读取，见 cam_dcmi.h） */
    Cam_GetFrameEx(&frame, &frame_no);

    /* 每帧都做视觉：先固化本帧快照并唤醒识别任务（其优先级更高，会立刻抢占算完本帧） */
    Vision_PushFrame((const uint16_t *)frame);

    /* 以太网发送：只记录最新帧指针，分片发送由 Net_Tx 任务完成 */
    Net_PushFrame(frame, frame_no);

    /* 按抽帧系数决定本帧是否推屏；上一帧还没发完就直接丢弃，不阻塞采集。
     * 裁切按当前写入布局进行：320x240 源帧在横屏布局（280x240）下居中裁切可用，
     * 竖屏布局（240x280）高度不足，LCD_CropToBuffer 返回 false，此处直接跳过推屏。 */
    if (((frame_no % CAMERA_DISPLAY_DIV) == 0U) && (!LCD_IsFlushBusy()))
    {
        if (LCD_CropToBuffer((const uint16_t *)frame, CAM_OUT_WIDTH, CAM_OUT_HEIGHT))
        {
            Vision_DrawOverlay();

            /* 帧缓冲只有 2 块、没有所有权仲裁：裁切/叠加耗时期间若又完成一帧，
             * DCMI 会回写本块，缓冲里就是半新半旧的内容。推屏前复核帧号，
             * 不一致就整帧丢弃——否则会把半旧帧推上屏，表现为花屏，
             * 且与 LCD 自身的水平撕裂混在一起难以分辨。 */
            if (Cam_GetFrameCount() == frame_no)
            {
                (void)LCD_FlushBuffer(LCD_OWNER_CAMERA);
            }
        }
    }

    if ((frame_no % CAMERA_PRINT_PERIOD) == 0U)
    {
        Uart_Printf("[Cam] frame=%u err=%d\r\n", frame_no, (int)Cam_GetLastError());
    }
}

/* ========== 任务主体 ========== */

void Camera_Proc(void *argument)
{
    (void)argument;

    for (;;)
    {
        /* 帧中断与启停请求都走任务通知：计数型，帧事件不丢，启停请求靠标志位 */
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        uint8_t start;
        uint8_t stop;

        taskENTER_CRITICAL();
        start = s_ReqStart;
        stop  = s_ReqStop;
        s_ReqStart = 0U;
        s_ReqStop  = 0U;
        taskEXIT_CRITICAL();

        if (start != 0U)
        {
            if ((s_State != CAM_STATE_RUNNING) && (s_State != CAM_STATE_STARTING))
            {
                Cam_DoStart();
            }
            continue;   /* 启动过程耗时较长，本次唤醒不再处理帧 */
        }

        if (stop != 0U)
        {
            if (s_State != CAM_STATE_IDLE)
            {
                Cam_DoStop();
            }
            continue;
        }

        if (s_State == CAM_STATE_RUNNING)
        {
            Cam_ProcessFrame();
        }
    }
}
