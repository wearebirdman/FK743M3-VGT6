/**
 * @file    lv_conf.h
 * @brief   LVGL v9.2 配置（仅覆盖与本工程相关的项，其余走 lv_conf_internal.h 默认值）
 *
 * 内存策略：
 *   - LVGL 自带 TLSF 堆固定放在 D2 SRAM（0x30010000 起 64 KB），由链接脚本 .lvgl_heap 段预留；
 *     DTCMRAM 只剩约 22 KB、AXI SRAM 只剩约 80 KB，都放不下。
 *   - 绘制缓冲直接复用 LCD 驱动里的整帧缓冲 s_ShowBuf（AXI SRAM，134400 B），
 *     采用 LV_DISPLAY_RENDER_MODE_FULL，与摄像头整帧推屏共用同一条 SPI4 DMA 路径。
 */

#ifndef LV_CONF_H
#define LV_CONF_H

#include <stdint.h>

/*====================
   内存
 *====================*/
#define LV_USE_STDLIB_MALLOC    LV_STDLIB_BUILTIN
#define LV_MEM_SIZE             (64U * 1024U)     /* 与链接脚本 .lvgl_heap 段大小一致 */
#define LV_MEM_ADR              0x30010000UL      /* D2 SRAM，避开 ETH 描述符/Rx Pool 与 LwIP 堆 */

/*====================
   系统
 *====================*/
#define LV_USE_OS               LV_OS_NONE        /* LVGL 只在 UI 任务里调用，不用它的 OS 抽象 */
#define LV_DEF_REFR_PERIOD      20                /* [ms] 串口按键导航需要跟手 */
#define LV_DPI_DEF              130

/*====================
   颜色
 *====================*/
#define LV_COLOR_DEPTH          16                /* RGB565，与 ST7789 接口像素格式一致 */

/*====================
   调试
 *====================*/
#define LV_USE_LOG              0
#define LV_USE_ASSERT_NULL      1
#define LV_USE_ASSERT_MALLOC    1

/*====================
   字体
 *====================*/
/* 内置只保留 Montserrat 14；中文用 tools/gen_font.ps1 生成的字库（运行时通过主题指定） */
#define LV_FONT_MONTSERRAT_14   1
#define LV_FONT_DEFAULT         &lv_font_montserrat_14

/*====================
   字体压缩
 *====================*/
#define LV_USE_FONT_COMPRESSED 1                 /* lv_font_conv 生成的字库是 RLE 压缩格式，必须打开 */

/*====================
   关闭用不到的功能（省 Flash）
 *====================*/
#define LV_USE_THEME_SIMPLE     0
#define LV_USE_THEME_MONO       0
#define LV_USE_ANIMIMG          0

/* 主题样式过渡时长归零：按压/焦点变化即时生效，避免过渡期间连续整帧推屏撕出斜纹
 * （注意不能用 lv_obj_set_style_transition(obj, NULL, 0) 关过渡，LVGL 解引用会硬故障） */
#define LV_THEME_DEFAULT_TRANSITION_TIME  0

#endif /* LV_CONF_H */
