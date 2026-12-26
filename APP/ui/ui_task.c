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
#define UI_FLUSH_STAT_MS     5000U          /* 推屏失败计数上报周期 */

/* 键值环形缓冲：串口任务写、UI 任务读 */
#define UI_KEY_BUF_SIZE      8U

static lv_display_t *s_Disp;                /* LVGL 显示对象 */
static lv_indev_t   *s_Indev;               /* 串口按键输入设备 */
static lv_group_t   *s_Group;               /* 按键焦点组 */

static uint32_t        s_KeyBuf[UI_KEY_BUF_SIZE];
static volatile uint8_t s_KeyHead;          /* 写索引（串口任务） */
static volatile uint8_t s_KeyTail;          /* 读索引（UI 任务） */

/* LVGL 输入设备的"补松开"状态：LVGL 只在松开→按下跳变时派发按键，
 * 所以每次按下后必须补一次松开态；跨页面残留会让新页面收到一个无对应按下的松开事件 */
static bool     s_ReleasePending;
static uint32_t s_LastKey;

/* 推屏失败计数上报：只在计数变化时打印，避免空闲时刷屏 */
static uint32_t s_FlushStatTick;
static uint32_t s_FlushFailSeen;

/* ========== LVGL 时基与推屏 ========== */

/* LVGL 时基：FreeRTOS 节拍 1 kHz，1 tick = 1 ms */
static uint32_t UI_TickGet(void)
{
    return osKernelGetTickCount();
}

/* LVGL 局部推屏：前半区 s_ShowBuf 作为绘制缓冲，后半区作为「按当前写入布局映射后」的
 * DMA 发送缓冲（零新增 RAM）。映射只做横竖转置，镜像/180° 由硬件 MADCTL 负责。
 * 拷贝完成后立即放行 flush_ready，允许 LVGL 并行渲染下一条带；
 * 下一次进入本回调时先等上一次 DMA 发完，避免覆盖正在发送的后半区。
 * 推屏失败（非持有者/容量超限）也要放行，否则 LVGL 会永久卡在等待 flush_ready。 */
static void UI_FlushCb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    LCD_WaitFlushIdle();

    (void)LCD_FlushRect(LCD_OWNER_UI,
                        (uint16_t)area->x1, (uint16_t)area->y1,
                        (uint16_t)area->x2, (uint16_t)area->y2,
                        (const uint16_t *)px_map);

    /* px_map 数据已拷入缓冲后半区，可立即解除等待；切换所有权时 LCD_Release 会等待在途 DMA 结束 */
    lv_display_flush_ready(disp);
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

/* 清空键值缓冲与"补松开"状态。页面切换时必须调用：
 * 摄像头页的 STARTING / STOPPING 状态不消费按键（只认 back），期间串口投递的
 * up/down/ok 会一直留在队列里，回到主菜单后被 LVGL 逐个读出 → 焦点乱跳甚至误进页面。 */
void UI_FlushKeys(void)
{
    taskENTER_CRITICAL();
    s_KeyHead = 0U;
    s_KeyTail = 0U;
    taskEXIT_CRITICAL();

    s_ReleasePending = false;
    s_LastKey        = 0U;
}

/* LVGL 键盘输入设备读回调：LVGL 只在“松开→按下”跳变时派发按键，
 * 所以每次按下后必须补一次松开态；continue_reading 让两次读在同一周期内完成 */
static void UI_KeyReadCb(lv_indev_t *indev, lv_indev_data_t *data)
{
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
    LCD_Init();                              /* 面板初始化：硬件方向=正、写入布局=横屏、清屏、开背光 */
    (void)LCD_Acquire(LCD_OWNER_UI);         /* UI 先持有显示所有权，进入摄像头应用时再交接 */

    lv_init();
    lv_tick_set_cb(UI_TickGet);

    /* 绘制缓冲复用 LCD 显示缓冲前半区（67200 B），PARTIAL 模式只重绘并推送脏区，
     * 后半区在驱动内作「按写入布局映射后」的 DMA 发送缓冲（零新增 RAM，显著缩短菜单切换时的推屏耗时）。
     * 显示分辨率取当前写入布局的逻辑宽高；运行期若切换横竖屏，须同步调 lv_display_set_resolution()。 */
    s_Disp = lv_display_create(LCD_GetLogicalWidth(), LCD_GetLogicalHeight());
    lv_display_set_color_format(s_Disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(s_Disp, LCD_GetShowBuffer(), NULL, LCD_UI_BUF_BYTES, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(s_Disp, UI_FlushCb);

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

    s_FlushStatTick = lv_tick_get();

    for (;;)
    {
        UI_PagesProcess();      /* 页面状态机：摄像头启停交接、动态信息刷新 */

        /* 显示不在 UI 手里（摄像头整帧直推）时完全不跑 LVGL：
         * 绘制缓冲与摄像头共用，LVGL 一旦重绘就会把在途的摄像头帧写花 */
        if (LCD_GetOwner() == LCD_OWNER_UI)
        {
            (void)lv_timer_handler();
        }

        /* 定期上报推屏失败计数：UI_FlushCb 无论成败都放行 flush_ready（宁可丢块也不卡死 LVGL），
         * 失败原本是完全静默的。计数非 0 说明有脏区没上屏，典型原因是运行期切了 LCD_SetLayout()
         * 却没同步 lv_display_set_resolution()，LVGL 仍按旧分辨率给矩形。 */
        if (lv_tick_elaps(s_FlushStatTick) >= UI_FLUSH_STAT_MS)
        {
            uint32_t fail = LCD_GetFlushFailCount();

            s_FlushStatTick = lv_tick_get();
            if (fail != s_FlushFailSeen)
            {
                s_FlushFailSeen = fail;
                Uart_Printf("[UI] lcd flush fail count=%u\r\n", (unsigned)fail);
            }
        }

        osDelay(UI_TASK_PERIOD_MS);
    }
}
