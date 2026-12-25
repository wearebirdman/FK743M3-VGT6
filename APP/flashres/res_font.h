#ifndef __RES_FONT_H
#define __RES_FONT_H

#include "main.h"
#include "lvgl.h"

/* ========== 外拓全量中文字库读取端（QSPI Flash → LVGL 字体） ==========
 * 读取外拓 Flash 分区里 lv_font_conv 生成的 bin 字库（--format bin --no-compress）：
 *   - 启动时解析 head/cmap/loca，字形描述与 cmap 列表拷入 D2 RAM；
 *   - 位图数据不搬运，保持在 QSPI 内存映射模式下按位直接抽取（4bpp → A8）；
 *   - 缺字 / 烧录期间自动 fallback 到内部 ui_font_cn_16 / ui_font_cn_24 保底字库。
 * 与 flash_res 的协调：进烧录页前 Release（禁用+退出映射），退出后 Acquire（重解析+恢复）。 */

typedef enum {
    RF_16 = 0,      /* 正文，对应分区 FR_RES_FONT_16 */
    RF_24,          /* 标题，对应分区 FR_RES_FONT_24 */
    RF_COUNT
} ResFontId_t;

/* 函数接口（除 MarkDirty 外均在 UI 任务上下文调用） */
void ResFont_Load(void);                          /* 启动时加载一次（UI_LvglInit 内） */
const lv_font_t * ResFont_Get(ResFontId_t id);    /* 取字体对象，NULL = 未加载成功 */
void ResFont_Release(void);                       /* 烧录前：禁用外拓字体并退出内存映射 */
void ResFont_Acquire(void);                       /* 烧录后：必要时重解析并恢复内存映射 */
void ResFont_MarkDirty(ResFontId_t id);           /* 字体分区被重写，Acquire 时需重解析 */

#endif /* __RES_FONT_H */
