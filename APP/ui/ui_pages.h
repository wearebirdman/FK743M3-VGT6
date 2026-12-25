#ifndef __UI_PAGES_H
#define __UI_PAGES_H

#include "lvgl.h"

/* 页面 */
typedef enum {
    UI_PAGE_MENU = 0,   /* 主菜单：选择应用 */
    UI_PAGE_CAMERA,     /* 摄像头应用：进入才上电启动，退出即断电 */
    UI_PAGE_INFO,       /* 系统信息 */
    UI_PAGE_ABOUT,      /* 关于 */
    UI_PAGE_FLASH,      /* 资源烧录：UDP 接收数据写入外拓 Flash */
    UI_PAGE_COUNT,
} UiPage_t;

/* 函数接口 */
void UI_PagesInit(lv_display_t *disp, lv_indev_t *indev, lv_group_t *group);  /* 建好全部页面并进入主菜单 */
void UI_PagesProcess(void);   /* 每个 UI 周期调用一次：摄像头页状态机 + 系统信息刷新 */

#endif /* __UI_PAGES_H */
