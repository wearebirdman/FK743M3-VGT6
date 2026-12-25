#include "ui_task.h"
#include "ui_pages.h"
#include "ui_font.h"

#include "cmsis_os2.h"
#include "FreeRTOS.h"
#include "task.h"

#include "lcd_st7789.h"
#include "lvgl.h"
#include "res_font.h"
#include "usart.h"

/* ========== 任务参数 ========== */
#define UI_TASK_STACK        (256U * 24U)   /* 6 KB：LVGL 整帧软件渲染 + 推屏等待 */
#define UI_TASK_PERIOD_MS    10U            /* 界面轮询周期 */

/* 键值环形缓冲：串口任务写、UI 任务读 */
#define UI_KEY_BUF_SIZE      8U

static lv_display_t *s_Disp;                /* LVGL 显示对象 */
static lv_indev_t   *s_Indev;               /* 串口按键输入设备 */
static lv_group_t   *s_Group;               /* 按键焦点组 */

static uint32_t        s_KeyBuf[UI_KEY_BUF_SIZE];
static volatile uint8_t s_KeyHead;          /* 写索引（串口任务） */
static volatile uint8_t s_KeyTail;          /* 读索引（UI 任务） */

/* ========== LVGL 时基与推屏 ========== */

/* LVGL 时基：FreeRTOS 节拍 1 kHz，1 tick = 1 ms */
static uint32_t UI_TickGet(void)
{
    return osKernelGetTickCount();
}

/* 整帧 DMA 发送完成（SPI DMA 中断上下文）：解除 LVGL 的 flush 等待 */
static void UI_FlushDone(void)
{
    lv_display_flush_ready(s_Disp);
}

/* LVGL 整帧推屏：绘制缓冲就是 LCD 驱动的 280x240 整帧缓冲，直接走 SPI4 DMA
 * 单缓冲下必须等 DMA 发完再返回，否则 LVGL 会覆盖正在发送的数据 */
static void UI_FlushCb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    (void)area;
    (void)px_map;   /* FULL 模式：整帧缓冲即显示内容，忽略脏区 */

    LCD_WaitFlushIdle();

    if (!LCD_FlushBuffer(LCD_OWNER_UI))
    {
        lv_display_flush_ready(disp);   /* 显示被摄像头占用或总线忙：本帧丢弃，立刻放行 */
        return;
    }

    LCD_WaitFlushIdle();   /* 完成回调（中断）里会调用 lv_display_flush_ready */
}

/* ========== 按键缓冲 ========== */

/* 投递键值：缓冲满时丢弃新键 */
void UI_PostKey(uint32_t key)
{
    uint8_t next;

    taskENTER_CRITICAL();
    next = (uint8_t)((s_KeyHead + 1U) % UI_KEY_BUF_SIZE);
    if (next != s_KeyTail)
    {
        s_KeyBuf[s_KeyHead] = key;
        s_KeyHead = next;
    }
    taskEXIT_CRITICAL();
}

/* 取出键值：空则返回 false */
bool UI_PopKey(uint32_t *key)
{
    bool has = false;

    taskENTER_CRITICAL();
    if (s_KeyTail != s_KeyHead)
    {
        *key = s_KeyBuf[s_KeyTail];
        s_KeyTail = (uint8_t)((s_KeyTail + 1U) % UI_KEY_BUF_SIZE);
        has = true;
    }
    taskEXIT_CRITICAL();

    return has;
}

/* LVGL 键盘输入设备读回调：LVGL 只在“松开→按下”跳变时派发按键，
 * 所以每次按下后必须补一次松开态；continue_reading 让两次读在同一周期内完成 */
static void UI_KeyReadCb(lv_indev_t *indev, lv_indev_data_t *data)
{
    static bool     s_ReleasePending;
    static uint32_t s_LastKey;
    uint32_t key;

    (void)indev;
    data->state = LV_INDEV_STATE_RELEASED;

    if (s_ReleasePending)
    {
        s_ReleasePending = false;
        data->key = s_LastKey;
        return;
    }

    if (!UI_PopKey(&key))
    {
        return;
    }

    s_LastKey = key;
    s_ReleasePending = true;
    data->key = key;
    data->state = LV_INDEV_STATE_PRESSED;
    data->continue_reading = true;
}

/* ========== 初始化 ========== */

/* LCD 上电 → LVGL 初始化 → 注册显示 / 输入设备 / 主题 */
static void UI_LvglInit(void)
{
    LCD_Init();                              /* 面板初始化：横屏 280x240、清屏、开背光 */
    (void)LCD_Acquire(LCD_OWNER_UI);         /* UI 先持有显示所有权，进入摄像头应用时再交接 */

    lv_init();
    lv_tick_set_cb(UI_TickGet);

    /* 绘制缓冲直接复用 LCD 整帧缓冲（零新增 RAM），FULL 模式每次整帧重绘 */
    s_Disp = lv_display_create(LCD_SHOW_WIDTH, LCD_SHOW_HEIGHT);
    lv_display_set_color_format(s_Disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(s_Disp, LCD_GetShowBuffer(), NULL, LCD_SHOW_BYTES, LV_DISPLAY_RENDER_MODE_FULL);
    lv_display_set_flush_cb(s_Disp, UI_FlushCb);
    LCD_SetFlushDoneCallback(UI_FlushDone);

    /* 外拓全量字库：成功则主题用外拓 16px（内部库作 fallback），失败/未烧录用内部保底库 */
    ResFont_Load();
    const lv_font_t *body = ResFont_Get(RF_16);
    if (body == NULL)
    {
        body = &ui_font_cn_16;
    }

    /* 深色主题 + 中文字库（主题把字库设在屏幕上，子控件继承） */
    lv_display_set_theme(s_Disp, lv_theme_default_init(s_Disp, lv_color_hex(0x4C8DFF), lv_color_hex(0x1FC8A9),
                                                      true, body));

    /* 串口按键 → KEYPAD 输入设备 + 焦点组 */
    s_Indev = lv_indev_create();
    lv_indev_set_type(s_Indev, LV_INDEV_TYPE_KEYPAD);
    lv_indev_set_read_cb(s_Indev, UI_KeyReadCb);

    s_Group = lv_group_create();
    lv_group_set_wrap(s_Group, true);
    lv_indev_set_group(s_Indev, s_Group);
}

/* ========== 任务主体 ========== */

/* 创建 UI 任务，需在 osKernelStart 之前调用（main.c USER CODE 2） */
void UI_Init(void)
{
    const osThreadAttr_t attr = {
        .name       = "UI",
        .stack_size = UI_TASK_STACK,
        .priority   = osPriorityNormal,
    };

    (void)osThreadNew(UI_Proc, NULL, &attr);
}

void UI_Proc(void *argument)
{
    (void)argument;

    UI_LvglInit();
    UI_PagesInit(s_Disp, s_Indev, s_Group);
    Uart_Printf("[UI] ready (LVGL v%d.%d.%d)\r\n", LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR, LVGL_VERSION_PATCH);

    for (;;)
    {
        UI_PagesProcess();      /* 页面状态机：摄像头启停交接、动态信息刷新 */

        /* 显示不在 UI 手里（摄像头整帧直推）时完全不跑 LVGL：
         * 绘制缓冲与摄像头共用，LVGL 一旦重绘就会把在途的摄像头帧写花 */
        if (LCD_GetOwner() == LCD_OWNER_UI)
        {
            (void)lv_timer_handler();
        }

        osDelay(UI_TASK_PERIOD_MS);
    }
}
