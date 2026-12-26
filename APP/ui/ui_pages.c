#include "ui_pages.h"
#include "ui_task.h"
#include "ui_font.h"

#include "cmsis_os2.h"

#include "camera_task.h"
#include "flash_res.h"
#include "res_font.h"
#include "lcd_st7789.h"
#include "lvgl.h"
#include "usart.h"

/* 系统信息页动态行刷新周期 [ms] */
#define UI_INFO_PERIOD_MS    500U
/* 资源烧录页状态刷新周期 [ms] */
#define UI_FLASH_PERIOD_MS   200U
/* 摄像头启动超时 [ms]：Cam_DoStart 里有 I2C 重试、初始化表、AF 固件下载，
 * 正常几百 ms 内完成；超时说明卡在里面，UI 必须能自己脱身 */
#define UI_CAM_START_TIMEOUT_MS  3000U
/* 主菜单项数 */
#define UI_MENU_ITEMS        4U

/* 摄像头页状态：显示所有权在 UI 与摄像头任务之间交接 */
typedef enum {
    CAMUI_STARTING = 0,   /* 已请求启动，等待摄像头任务接管显示 */
    CAMUI_RUNNING,        /* 摄像头整帧直推，LVGL 停止刷新 */
    CAMUI_STOPPING,       /* 已请求停止，等待摄像头任务释放显示 */
    CAMUI_ABORT,          /* 启动超时：已请求停止，等摄像头任务真正退出后再收回显示 */
    CAMUI_ERROR,          /* 启动失败，UI 收回显示并显示原因 */
} CamUiState_t;

static lv_display_t *s_Disp;
static lv_indev_t   *s_Indev;
static lv_group_t   *s_Group;

static lv_obj_t *s_Scr[UI_PAGE_COUNT];       /* 各页面屏幕 */
static lv_obj_t *s_MenuBtn[UI_MENU_ITEMS];   /* 主菜单按钮 */
static lv_obj_t *s_BackBtn[UI_PAGE_COUNT];   /* 子页面“返回”按钮（主菜单 / 摄像头页为 NULL） */
static lv_obj_t *s_CamSpinner;               /* 摄像头页：启动转圈 */
static lv_obj_t *s_CamLabel;                 /* 摄像头页：状态 / 失败原因 */
static lv_obj_t *s_InfoDyn;                  /* 系统信息页：动态行 */
static lv_obj_t *s_FlashLabel;               /* 资源烧录页：进度 / 结果 */

static UiPage_t     s_Page;                  /* 当前页面 */
static CamUiState_t s_CamState;              /* 摄像头页状态 */
static uint32_t     s_CamTick;               /* 请求启动摄像头的时间戳（启动超时判定） */
static uint32_t     s_InfoTick;              /* 上次刷新系统信息的时间戳 */
static uint32_t     s_FlashTick;             /* 上次刷新烧录状态的时间戳 */
static uint8_t      s_FlashActive;           /* 烧录页已 Start 标志 */
static FrUiState_t  s_FlashLast = FR_UI_IDLE; /* 上次烧录状态（变化才重绘） */

/* 主菜单文字：下标 + UI_PAGE_CAMERA 即目标页面 */
static const char *const s_MenuText[UI_MENU_ITEMS] = { "摄像头", "系统信息", "关于", "资源烧录" };

static void UI_ShowPage(UiPage_t page);
static void UI_MenuItemCb(lv_event_t *e);
static void UI_BackBtnCb(lv_event_t *e);
static void UI_CamEnter(void);
static void UI_InfoRefresh(void);
static void UI_FlashRefresh(void);

/* ========== 页面搭建 ========== */

/* 新建屏幕并套用竖向弹性布局：主轴自上而下，交叉轴居中 */
static lv_obj_t *UI_NewScreen(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);

    lv_obj_set_flex_flow(scr, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(scr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(scr, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_row(scr, 8, LV_PART_MAIN);

    return scr;
}

/* 页面标题 */
static lv_obj_t *UI_AddTitle(lv_obj_t *scr, const char *text)
{
    lv_obj_t *label = lv_label_create(scr);

    const lv_font_t *title = ResFont_Get(RF_24);   /* 外拓全量标题字库，未加载则用内部保底库 */

    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, (title != NULL) ? title : &ui_font_cn_24, LV_PART_MAIN);
    lv_obj_set_style_text_color(label, lv_color_hex(0x7FB4FF), LV_PART_MAIN);

    return label;
}

/* 页面底部操作提示 */
static lv_obj_t *UI_AddHint(lv_obj_t *scr, const char *text)
{
    lv_obj_t *label = lv_label_create(scr);

    lv_label_set_text(label, text);
    lv_obj_set_style_text_color(label, lv_palette_main(LV_PALETTE_GREY), LV_PART_MAIN);

    return label;
}

/* 居中多行文本 */
static lv_obj_t *UI_AddText(lv_obj_t *scr, const char *text)
{
    lv_obj_t *label = lv_label_create(scr);

    lv_label_set_text(label, text);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);

    return label;
}

/* 子页面“返回”按钮：ok 键点击或 back 键都回到主菜单 */
static void UI_AddBackButton(lv_obj_t *scr, UiPage_t page)
{
    lv_obj_t *btn = lv_button_create(scr);
    lv_obj_t *label = lv_label_create(btn);

    lv_obj_set_size(btn, 120, 38);
    lv_label_set_text(label, "返回");
    lv_obj_center(label);
    lv_obj_add_event_cb(btn, UI_BackBtnCb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(btn, UI_BackBtnCb, LV_EVENT_KEY, NULL);

    s_BackBtn[page] = btn;
}

/* 主菜单：标题 + 应用列表 + 操作提示 */
static void UI_MenuBuild(void)
{
    lv_obj_t *scr = UI_NewScreen();
    lv_obj_t *list;

    UI_AddTitle(scr, "主菜单");

    list = lv_list_create(scr);
    lv_obj_set_width(list, lv_pct(100));
    lv_obj_set_flex_grow(list, 1);
    /* 焦点切换不做滚动动画：动画期间连续整帧推屏，无 TE 同步会撕出斜纹 */
    lv_obj_set_style_anim_duration(list, 0U, 0);

    for (uint32_t i = 0U; i < UI_MENU_ITEMS; i++)
    {
        lv_obj_t *btn = lv_list_add_button(list, NULL, s_MenuText[i]);

        lv_obj_add_flag(btn, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
        lv_obj_add_event_cb(btn, UI_MenuItemCb, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
        s_MenuBtn[i] = btn;
    }

    UI_AddHint(scr, "up/down 选择  ok 确认");

    s_Scr[UI_PAGE_MENU] = scr;
}

/* 摄像头页：启动提示（进入后才上电启动摄像头） */
static void UI_CamBuild(void)
{
    lv_obj_t *scr = UI_NewScreen();

    lv_obj_set_flex_align(scr, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    UI_AddTitle(scr, "摄像头");

    s_CamSpinner = lv_spinner_create(scr);
    lv_obj_set_size(s_CamSpinner, 56, 56);

    s_CamLabel = UI_AddText(scr, "正在启动摄像头…");

    UI_AddHint(scr, "back 返回");

    s_Scr[UI_PAGE_CAMERA] = scr;
}

/* 系统信息页 */
static void UI_InfoBuild(void)
{
    lv_obj_t *scr = UI_NewScreen();

    UI_AddTitle(scr, "系统信息");

    UI_AddText(scr, "MCU  STM32H743VGT6\n主频  480 MHz\n显示  280x240 RGB565");

    s_InfoDyn = UI_AddText(scr, "");

    UI_AddBackButton(scr, UI_PAGE_INFO);

    s_Scr[UI_PAGE_INFO] = scr;
}

/* 关于页 */
static void UI_AboutBuild(void)
{
    lv_obj_t *scr = UI_NewScreen();

    UI_AddTitle(scr, "关于");

    UI_AddText(scr, "FK743M3-VGT6 开发板\n串口命令\nup / down / ok / back");

    UI_AddBackButton(scr, UI_PAGE_ABOUT);

    s_Scr[UI_PAGE_ABOUT] = scr;
}

/* 资源烧录页：UDP 接收数据写入外拓 Flash */
static void UI_FlashBuild(void)
{
    lv_obj_t *scr = UI_NewScreen();

    UI_AddTitle(scr, "资源烧录");

    s_FlashLabel = UI_AddText(scr, "等待 PC 连接…");

    UI_AddHint(scr, "PC 运行 flash_send.py\n目标 192.168.1.100:5001\nback 返回");

    UI_AddBackButton(scr, UI_PAGE_FLASH);

    s_Scr[UI_PAGE_FLASH] = scr;
}

/* ========== 事件回调 ========== */

/* 主菜单项被确认：进入对应应用页面 */
static void UI_MenuItemCb(lv_event_t *e)
{
    uint32_t index = (uint32_t)(uintptr_t)lv_event_get_user_data(e);

    UI_ShowPage((UiPage_t)(UI_PAGE_CAMERA + index));
}

/* 子页面返回：点击“返回”按钮，或焦点在按钮上时按 back 键 */
static void UI_BackBtnCb(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_CLICKED)
    {
        UI_ShowPage(UI_PAGE_MENU);
    }
    else if ((lv_event_get_code(e) == LV_EVENT_KEY) && (lv_event_get_key(e) == LV_KEY_ESC))
    {
        UI_ShowPage(UI_PAGE_MENU);
    }
}

/* ========== 页面切换 ========== */

/* 切换页面：重置焦点组、恢复 LVGL 刷新与输入；摄像头页走显示所有权交接 */
static void UI_ShowPage(UiPage_t page)
{
    /* 丢弃上一个页面残留的按键：摄像头页 STARTING/STOPPING 期间不消费按键，
     * 不清空的话这些键会在新页面被 LVGL 逐个读出，导致焦点乱跳或误进页面 */
    UI_FlushKeys();

    /* 焦点组只保留新页面的控件，避免按键落到隐藏页面上 */
    lv_group_remove_all_objs(s_Group);
    if (page == UI_PAGE_MENU)
    {
        for (uint32_t i = 0U; i < UI_MENU_ITEMS; i++)
        {
            lv_group_add_obj(s_Group, s_MenuBtn[i]);
        }
        lv_group_focus_obj(s_MenuBtn[0]);
    }
    else if (s_BackBtn[page] != NULL)
    {
        lv_group_add_obj(s_Group, s_BackBtn[page]);
        lv_group_focus_obj(s_BackBtn[page]);
    }

    /* 离开烧录页时解绑 UDP（进入时在下方处理） */
    if ((s_FlashActive != 0U) && (page != UI_PAGE_FLASH))
    {
        s_FlashActive = 0U;
        FlashRes_Stop();
    }

    s_Page = page;

    if (page == UI_PAGE_CAMERA)
    {
        /* 摄像头页紧接着要整帧推屏并把显示交给摄像头 */
        lv_screen_load(s_Scr[page]);
        UI_CamEnter();
        return;
    }

    lv_indev_enable(s_Indev, true);
    lv_timer_resume(lv_display_get_refr_timer(s_Disp));

    /* 页面直接切换、不做滑动动画：动画期间连续整帧推屏会撕出斜纹 */
    lv_screen_load(s_Scr[page]);

    lv_obj_invalidate(s_Scr[page]);   /* 缓冲里可能残留摄像头画面，强制整帧重绘 */

    if (page == UI_PAGE_INFO)
    {
        s_InfoTick = lv_tick_get();
        UI_InfoRefresh();
    }
    else if (page == UI_PAGE_FLASH)
    {
        lv_label_set_text(s_FlashLabel, "等待 PC 连接…");
        s_FlashLast   = FR_UI_IDLE;
        s_FlashTick   = lv_tick_get();
        s_FlashActive = (FlashRes_Start() == 0) ? 1U : 0U;
        UI_FlashRefresh();   /* Start 失败时立刻显示原因 */
    }
}

/* ========== 摄像头页 ========== */

/* 进入摄像头页：先把“正在启动”整帧推上屏，再把显示交给摄像头任务 */
static void UI_CamEnter(void)
{
    lv_label_set_text(s_CamLabel, "正在启动摄像头…");
    lv_obj_remove_flag(s_CamSpinner, LV_OBJ_FLAG_HIDDEN);
    lv_refr_now(s_Disp);                                  /* 阻塞式整帧推屏，保证提示已上屏 */

    lv_timer_pause(lv_display_get_refr_timer(s_Disp));    /* 之后 LVGL 不再推屏，避免和摄像头抢总线 */
    lv_indev_enable(s_Indev, false);                      /* 摄像头页按键由页面状态机自己处理 */

    LCD_Release(LCD_OWNER_UI);                            /* 内部会等在途整帧 DMA 发完 */
    Camera_Start();

    s_CamState = CAMUI_STARTING;
    s_CamTick  = lv_tick_get();
    Uart_Printf("[UI] camera starting\r\n");
}

/* 摄像头启动失败：收起转圈，显示原因 */
static void UI_CamShowError(CamFail_t reason)
{
    const char *text;

    switch (reason)
    {
    case CAM_FAIL_SENSOR:  text = "摄像头启动失败\n传感器无响应"; break;
    case CAM_FAIL_DISPLAY: text = "摄像头启动失败\n显示被占用";   break;
    case CAM_FAIL_CAPTURE: text = "摄像头启动失败\n采集启动失败"; break;
    case CAM_FAIL_TIMEOUT: text = "摄像头启动超时\n已中止";       break;
    default:               text = "摄像头启动失败";             break;
    }

    lv_obj_add_flag(s_CamSpinner, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(s_CamLabel, text);
    lv_obj_invalidate(s_Scr[UI_PAGE_CAMERA]);

    Uart_Printf("[UI] camera start fail (reason=%d)\r\n", (int)reason);
}

/* 摄像头页状态机：等待显示交接 / 失败回退 / 只认 back 键退出 */
static void UI_CamProcess(void)
{
    uint32_t key;
    CamState_t state = Camera_GetState();

    switch (s_CamState)
    {
    case CAMUI_STARTING:
        if (state == CAM_STATE_RUNNING)
        {
            s_CamState = CAMUI_RUNNING;
            Uart_Printf("[UI] camera running, send 'back' to exit\r\n");
        }
        else if (state == CAM_STATE_ERROR)
        {
            /* 摄像头任务已掉电并释放显示：UI 收回所有权，显示失败原因 */
            (void)LCD_Acquire(LCD_OWNER_UI);
            UI_CamShowError(Camera_GetError());
            lv_timer_resume(lv_display_get_refr_timer(s_Disp));
            s_CamState = CAMUI_ERROR;
        }
        else if (lv_tick_elaps(s_CamTick) >= UI_CAM_START_TIMEOUT_MS)
        {
            /* 启动超时：采集任务卡在 Cam_DoStart() 内部（I2C 无响应 / AF 固件下载卡住），
             * 阻塞期间看不到停止请求，串口 back 也救不了。这里主动发停止请求，
             * 但不能立刻收回显示——摄像头任务可能刚好在这时接管了所有权，
             * 必须等它真正退出后再 Acquire，否则 UI 会一直推不上屏。 */
            Uart_Printf("[UI] camera start timeout, aborting\r\n");
            Camera_Stop();
            s_CamState = CAMUI_ABORT;
        }
        break;

    case CAMUI_ABORT:
        /* 等摄像头任务退出（IDLE=正常停止，ERROR=启动失败已自行释放），再收回显示并报错 */
        if ((state == CAM_STATE_IDLE) || (state == CAM_STATE_ERROR))
        {
            (void)LCD_Acquire(LCD_OWNER_UI);
            UI_CamShowError(CAM_FAIL_TIMEOUT);
            lv_timer_resume(lv_display_get_refr_timer(s_Disp));
            s_CamState = CAMUI_ERROR;
        }
        break;

    case CAMUI_RUNNING:
        if (state != CAM_STATE_RUNNING)
        {
            /* 摄像头已被外部停止（例如串口直接请求）：等它释放显示后回主菜单 */
            s_CamState = CAMUI_STOPPING;
        }
        else if (UI_PopKey(&key) && (key == LV_KEY_ESC))
        {
            Camera_Stop();
            s_CamState = CAMUI_STOPPING;
        }
        break;

    case CAMUI_STOPPING:
        if (state == CAM_STATE_IDLE)
        {
            (void)LCD_Acquire(LCD_OWNER_UI);
            UI_ShowPage(UI_PAGE_MENU);   /* 内部恢复刷新与输入设备 */
        }
        break;

    case CAMUI_ERROR:
        if (UI_PopKey(&key) && (key == LV_KEY_ESC))
        {
            UI_ShowPage(UI_PAGE_MENU);
        }
        break;

    default:
        break;
    }
}

/* ========== 系统信息页 ========== */

/* 动态行：运行时间 + LVGL 堆占用 */
static void UI_InfoRefresh(void)
{
    lv_mem_monitor_t mon;
    uint32_t sec = osKernelGetTickCount() / 1000U;

    lv_mem_monitor(&mon);
    lv_label_set_text_fmt(s_InfoDyn, "运行  %02u:%02u:%02u\nLVGL 堆  %u/%u KB",
                          (unsigned)(sec / 3600U), (unsigned)((sec / 60U) % 60U), (unsigned)(sec % 60U),
                          (unsigned)((mon.total_size - mon.free_size) / 1024U),
                          (unsigned)(mon.total_size / 1024U));
}

/* ========== 资源烧录页 ========== */

/* 轮询烧录任务状态并刷新文本（进度每 200 ms 刷新，其余状态变化即刷） */
static void UI_FlashRefresh(void)
{
    FrStatus_t st;

    FlashRes_GetStatus(&st);

    /* FlashRes_Start 失败时状态直接是 FAIL，但会话未开启 */
    if (st.state == FR_UI_FAIL)
    {
        const char *why;

        switch (st.err)
        {
        case FR_ERR_FLASH: why = "外拓Flash异常";   break;
        case FR_ERR_NET:   why = "网络未就绪";      break;
        case FR_ERR_PARAM: why = "参数错误";        break;
        case FR_ERR_CRC:   why = "校验失败";        break;
        default:           why = "未知错误";        break;
        }
        lv_label_set_text_fmt(s_FlashLabel, "烧录失败\n%s", why);
        s_FlashLast = st.state;
        return;
    }

    if (st.state == FR_UI_RECV)
    {
        lv_label_set_text_fmt(s_FlashLabel, "接收中\n%u / %u KB",
                              (unsigned)(st.recv / 1024U), (unsigned)(st.total / 1024U));
        s_FlashLast = st.state;
        return;
    }

    if (st.state == s_FlashLast)
    {
        return;   /* 静态状态不重绘 */
    }

    switch (st.state)
    {
    case FR_UI_IDLE:   lv_label_set_text(s_FlashLabel, "等待 PC 连接…"); break;
    case FR_UI_ERASE:  lv_label_set_text(s_FlashLabel, "擦除外拓 Flash…"); break;
    case FR_UI_VERIFY: lv_label_set_text(s_FlashLabel, "回读校验中…"); break;
    case FR_UI_DONE:   lv_label_set_text(s_FlashLabel, "烧录完成\nback 返回"); break;
    default: break;
    }
    s_FlashLast = st.state;
}

/* ========== 对外接口 ========== */

void UI_PagesInit(lv_display_t *disp, lv_indev_t *indev, lv_group_t *group)
{
    s_Disp  = disp;
    s_Indev = indev;
    s_Group = group;

    UI_MenuBuild();
    UI_CamBuild();
    UI_InfoBuild();
    UI_AboutBuild();
    UI_FlashBuild();

    UI_ShowPage(UI_PAGE_MENU);
}

void UI_PagesProcess(void)
{
    if (s_Page == UI_PAGE_CAMERA)
    {
        UI_CamProcess();
    }
    else if (s_Page == UI_PAGE_INFO)
    {
        if (lv_tick_elaps(s_InfoTick) >= UI_INFO_PERIOD_MS)
        {
            s_InfoTick = lv_tick_get();
            UI_InfoRefresh();
        }
    }
    else if (s_Page == UI_PAGE_FLASH)
    {
        if (lv_tick_elaps(s_FlashTick) >= UI_FLASH_PERIOD_MS)
        {
            s_FlashTick = lv_tick_get();
            UI_FlashRefresh();
        }
    }
}
