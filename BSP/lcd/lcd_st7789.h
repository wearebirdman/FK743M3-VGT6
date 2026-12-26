#ifndef __LCD_ST7789_H
#define __LCD_ST7789_H

#include "main.h"

#include <stdbool.h>

/* ========== 硬件引脚（与 CubeMX 配置保持一致） ========== */
#define LCD_CS_PORT     GPIOE
#define LCD_CS_PIN      GPIO_PIN_11     /* 片选，低有效，软件控制（NSS Soft） */
#define LCD_DC_PORT     GPIOE
#define LCD_DC_PIN      GPIO_PIN_15     /* 数据/命令选择：低=命令，高=数据 */
#define LCD_BL_PORT     GPIOD
#define LCD_BL_PIN      GPIO_PIN_15     /* 背光：高电平点亮 */

/* ========== 面板物理结构（决定扫描方向，软件改不了） ==========
 * 1.69 寸 240x280，ST7789 控制器，GRAM 240x320（可视窗落在第 20..299 行）。
 *   源极线（source）= 物理列，240 条，源极驱动一次并行输出整行；
 *   栅极线（gate）  = 物理行，280 条，栅极驱动是移位寄存器，一次只开一条、逐条推进。
 * 「刷新」就是这个移位寄存器的推进过程，**永远沿 280 那个轴**，只能正着走或倒着走，
 * 无法转置 90°（转置需要另一种玻璃走线与驱动通道分配，寄存器层面不存在该开关）。
 * 本板原理图未引出 TE 脚，无帧同步源。 */
#define LCD_PANEL_WIDTH     240U     /* 源极线数 = 物理列 */
#define LCD_PANEL_HEIGHT    280U     /* 栅极线数 = 物理行 */

/* ========== 原生坐标（缓冲与 DMA 恒按此坐标系） ==========
 * 显示缓冲 s_ShowBuf 恒按原生 240x280 行主序存放，DMA 恒按原生窗口线性发送，
 * 因此 **SPI DMA 的写入推进方向永远沿物理 Y，与面板扫描同轴**，撕裂边界只会是一条水平带。
 * 绝对不要用 MV=1：MV 只改 MCU 地址空间到 GRAM 的映射，不改面板扫描方向，
 * 会让 DMA 外层推进方向变成物理 X，与扫描垂直相交 → 对角斜纹。 */
#define LCD_NATIVE_WIDTH    240U
#define LCD_NATIVE_HEIGHT   280U
#define LCD_NATIVE_PIXELS   (LCD_NATIVE_WIDTH * LCD_NATIVE_HEIGHT)      /* 67200 */
#define LCD_NATIVE_Y_OFFSET 20U     /* 240x280 面板在 240x320 GRAM 中的行偏移 */

/* ========== 逻辑坐标（两种缓冲区写入布局） ========== */
#define LCD_LANDSCAPE_WIDTH     280U
#define LCD_LANDSCAPE_HEIGHT    240U
#define LCD_PORTRAIT_WIDTH      LCD_NATIVE_WIDTH     /* 240 */
#define LCD_PORTRAIT_HEIGHT     LCD_NATIVE_HEIGHT    /* 280 */

/* 横屏布局下的逻辑宽高别名：摄像头 320x240 居中裁切、视觉叠加坐标均按横屏定义 */
#define LCD_SHOW_WIDTH      LCD_LANDSCAPE_WIDTH
#define LCD_SHOW_HEIGHT     LCD_LANDSCAPE_HEIGHT
#define LCD_CROP_OFFSET     20U     /* 摄像头源宽 320 → 横屏 280 的居中裁切左偏移 */

/* ========== 显示缓冲 ==========
 * 整块缓冲 67200 像素：前半区 33600 给 LVGL 作 PARTIAL 绘制缓冲，
 * 后半区 33600 作「按当前布局映射后」的 DMA 发送缓冲，零额外 RAM。 */
#define LCD_SHOW_PIXELS     LCD_NATIVE_PIXELS                       /* 67200 */
#define LCD_SHOW_BYTES      (LCD_SHOW_PIXELS * 2U)                  /* 134400 */
#define LCD_UI_BUF_PIXELS   (LCD_SHOW_PIXELS / 2U)                  /* 33600，且 < NDTR 上限 65535 */
#define LCD_UI_BUF_BYTES    (LCD_UI_BUF_PIXELS * 2U)                /* 67200 */

/* RGB565 常用颜色 */
#define LCD_COLOR_BLACK     0x0000U
#define LCD_COLOR_WHITE     0xFFFFU
#define LCD_COLOR_GREEN     0x07E0U

/* ========== 概念一：驱动芯片方向（MADCTL 的 MY/MX） ==========
 * ST7789 能配的图像方向**只有这 4 种**，没有 90°/270°：
 *   MY(bit7) 行地址序、MX(bit6) 列地址序 —— 翻转 GRAM 写入地址计数器方向 → 图像镜像/180°；
 *   MV(bit5) 行列交换 —— 只改 MCU 地址空间映射，会造成对角斜纹，本驱动**恒为 0**；
 *   ML(bit4) 垂直刷新序、MH(bit2) 水平刷新序 —— 只反转扫描的**时序**方向，不改图像朝向，
 *           且会让写入与扫描反向、一帧内两指针必然交叉，本驱动**恒为 0**；
 *   RGB(bit3) 色彩序 —— 恒为 0，与原固件 0x70/0x00 保持一致。
 *
 * ⚠ 代价：除 LCD_SCAN_NORMAL 外，写入方向与面板扫描方向**反向**，一帧内两个指针必然
 *   交叉一次 → 必定出现一条水平缝。因此默认只用 LCD_SCAN_NORMAL；
 *   这 4 个方向是纯硬件行为，不需要缓冲区配合（缓冲内容不变，芯片自己把地址翻过来）。
 *   面板反贴等软件无法补偿的装配才需要动它。 */
typedef enum {
    LCD_SCAN_NORMAL = 0,   /* 正          ：MY=0 MX=0 → MADCTL=0x00 */
    LCD_SCAN_ROTATE_180,   /* 180°        ：MY=1 MX=1 → MADCTL=0xC0 */
    LCD_SCAN_MIRROR_X,     /* 左右镜像    ：MX=1      → MADCTL=0x40 */
    LCD_SCAN_MIRROR_Y,     /* 上下镜像    ：MY=1      → MADCTL=0x80 */
} LcdScan_t;

/* ========== 概念二：缓冲区写入布局（决定横屏 / 竖屏） ==========
 * 与概念一**正交**：硬件只给 4 个方向，缺的「转置」由缓冲区写入算法补上。
 * 2 种布局 × 4 种芯片方向 = 8 种观感，正好覆盖 240x280 图像的全部 8 个朝向
 * （旋转 0/90/180/270 × 镜像 2 态，即二面体群 D4）。
 *
 *   横屏 LANDSCAPE：逻辑 (x,y) → 原生 (nx=y, ny=279-x)，真 90° 旋转。
 *       注意纯转置 (nx=y, ny=x) 数学上是**镜像**（行列式 -1）不是旋转，
 *       必须再翻转一个轴才能与原固件 MADCTL=0x70(MV=1,MX=1,MY=0) 逐点等价。
 *   竖屏 PORTRAIT ：逻辑 (x,y) → 原生 (nx=x, ny=y)，直写，无转置开销。
 *
 * 布局切换只影响「逻辑坐标 → 原生缓冲索引」的软件映射，不碰任何硬件寄存器，
 * 因此切换横竖屏**不会**改变写入与扫描的同轴关系，不会引入斜纹。
 * 切换后上层须同步逻辑分辨率（LVGL 用 lv_display_set_resolution()）。 */
typedef enum {
    LCD_LAYOUT_LANDSCAPE = 0,  /* 横屏 280x240（默认，摄像头 320x240 居中裁切适配） */
    LCD_LAYOUT_PORTRAIT,       /* 竖屏 240x280 */
} LcdLayout_t;

/* ========== 显示所有权 ==========
 * SPI4 + DMA1_Stream1 + 显示缓冲同一时刻只能有一个使用者：
 * UI（LVGL 局部渲染）与摄像头（整帧直推）互斥，切换前必须先等 DMA 空闲 */
typedef enum {
    LCD_OWNER_NONE = 0,
    LCD_OWNER_UI,       /* LVGL 界面渲染 */
    LCD_OWNER_CAMERA,   /* 摄像头整帧直推 */
} LcdOwner_t;

/* 整帧发送完成回调（在 SPI DMA 完成中断里调用） */
typedef void (*LcdFlushDoneFn)(void);

/* ========== 初始化与硬件方向 ========== */
void LCD_Init(void);                     /* 上电初始化：出休眠、开显示、清屏、开背光 */
void LCD_BacklightOn(void);
void LCD_BacklightOff(void);

/* 驱动芯片方向：只有正 / 180° / 左右镜像 / 上下镜像 4 种（见 LcdScan_t）。
 * 内部先等在途 DMA 结束再写 MADCTL；非 NORMAL 会让写入与扫描反向 → 必然一条水平缝。 */
void      LCD_SetScan(LcdScan_t scan);
LcdScan_t LCD_GetScan(void);

/* 缓冲区写入布局：横屏 280x240 / 竖屏 240x280（见 LcdLayout_t）。
 * 纯软件映射，不写硬件寄存器；内部先等在途 DMA 结束。 */
void        LCD_SetLayout(LcdLayout_t layout);
LcdLayout_t LCD_GetLayout(void);
uint16_t    LCD_GetLogicalWidth(void);    /* 当前布局的逻辑宽（横屏 280 / 竖屏 240） */
uint16_t    LCD_GetLogicalHeight(void);   /* 当前布局的逻辑高（横屏 240 / 竖屏 280） */

void LCD_Clear(uint16_t color);           /* 按原生全窗口整屏填充单色，与布局/方向无关 */

/* ========== 显示所有权与缓冲 ========== */
bool        LCD_Acquire(LcdOwner_t owner);   /* 申请所有权：已被他人占用返回 false（会先等 DMA 空闲） */
void        LCD_Release(LcdOwner_t owner);   /* 释放所有权（非持有者调用无效，会先等 DMA 空闲） */
LcdOwner_t  LCD_GetOwner(void);
uint16_t *  LCD_GetShowBuffer(void);         /* 缓冲首地址，LVGL 作绘制缓冲用（前 LCD_UI_BUF_PIXELS 像素） */
void        LCD_SetFlushDoneCallback(LcdFlushDoneFn cb);

/* ========== 缓冲区写入（逻辑坐标 → 原生缓冲，按当前布局映射） ========== */
bool LCD_CropToBuffer(const uint16_t *src, uint16_t src_width, uint16_t src_height);
/* 摄像头专用：把源帧居中裁切到当前布局的逻辑尺寸并写入原生缓冲（8x8 分块）。
 * 源帧任一轴小于逻辑尺寸时返回 false（320x240 源在竖屏布局下高度不足，无法填满）。
 * 返回 true 只表示已写入缓冲，尚未推屏，需再调 LCD_FlushBuffer()。 */

void LCD_FillRectBuffer(uint16_t x, uint16_t y, uint16_t width, uint16_t height, uint16_t color);
/* 按逻辑坐标在原生缓冲内填充矩形（纯内存，不碰 SPI），越界自动裁剪 */

/* ========== 推屏（原生窗口 + SPI DMA，非阻塞） ========== */
bool LCD_FlushBuffer(LcdOwner_t owner);
/* 整帧发送：窗口恒为原生全窗口 240x280，与布局/方向无关。
 * 非持有者或上一帧未发完返回 false（调用方丢帧）。 */

bool LCD_FlushRect(LcdOwner_t owner, uint16_t x1, uint16_t y1, uint16_t x2, uint16_t y2,
                   const uint16_t *src);
/* UI 局部刷新：把逻辑矩形按当前布局映射拷入缓冲后半区，再按对应原生窗口 DMA 发送。
 * src 为 LVGL 绘制缓冲（逻辑行主序，行宽 = x2-x1+1），像素数必须 ≤ LCD_UI_BUF_PIXELS。
 * 拷贝完成即返回，DMA 后台发送；下一次进入时调用方应先 LCD_WaitFlushIdle()。 */

bool LCD_IsFlushBusy(void);      /* 上一帧是否仍在发送 */
void LCD_WaitFlushIdle(void);    /* 阻塞等待在途整帧 DMA 发送完成 */

uint32_t LCD_GetFlushFailCount(void);
/* 推屏失败累计次数（只增不减，供上层定期打印诊断）。统计口径：
 *   - LCD_FlushRect() 返回 false 的每一次（非持有者 / 空源 / 上一条带未发完 /
 *     脏区超出当前逻辑分辨率 / 超出后半区容量 / DMA 启动失败）——即"静默丢块"；
 *   - 分段续发失败、LCD_WaitFlushIdle() 等完成超时而中止（发送被截断）。
 * 不含 LCD_FlushBuffer() 的返回值：摄像头"上一帧未发完主动丢帧"是设计内行为，
 * 30fps 下会持续累加，计进去只会淹没真正的问题。 */

#endif /* __LCD_ST7789_H */
