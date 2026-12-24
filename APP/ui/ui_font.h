#ifndef __UI_FONT_H
#define __UI_FONT_H

#include "lvgl.h"

/* 中文字库：由 tools/gen_font.ps1 用 lv_font_conv 从 simhei.ttf 生成，只含界面用到的字符
 * 界面文字改动后需重新运行脚本，否则缺字会显示成方块 */
extern const lv_font_t ui_font_cn_16;   /* 正文 */
extern const lv_font_t ui_font_cn_24;   /* 标题 */

#endif /* __UI_FONT_H */
