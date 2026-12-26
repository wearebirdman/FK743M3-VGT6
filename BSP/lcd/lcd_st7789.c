#include "lcd_st7789.h"
#include "spi.h"

/* 单段像素数：67200 分两段，且小于 HAL_SPI_Transmit_DMA 的 uint16_t 上限 */
#define LCD_SEND_CHUNK      33600U

/* 旋转分块边长：8 像素 = 16 字节，源/目标各攒 8 行，cache line 整行命中 */
#define LCD_ROT_BLOCK       8U

/* 等待整帧 DMA 完成的超时 [ms]：60Mbit/s 下正常一帧约 17.9 ms，超时说明丢了完成中断 */
#define LCD_FLUSH_TIMEOUT_MS 60U

/* ========== 面板刷新率（FRCTRL2 / 0xC6 的 RTNA[4:0]） ==========
 * 手册公式：Frame rate = 10MHz / ((320 + FPA + BPA) × (250 + RTNA × 16))
 * 本工程 PORCTRL(0xB2) 的 FPA = BPA = 0x0C，故分母首项恒为 344。
 *
 *   RTNA   0x0C   0x0D   0x0E   0x0F   0x10   0x11   0x12   0x13   0x14   0x15   0x16   0x18   0x1A   0x1E
 *   Hz     65.8   63.5   61.3   59.3   57.5   55.7   54.0   52.5   51.0   49.6   48.3   45.9   43.7   39.8
 *   Tp ms  15.20  15.76  16.31  16.86  17.41  17.96  18.51  19.06  19.61  20.16  20.71  21.81  22.91  25.11
 *
 * 取值依据：整帧 SPI DMA 耗时 Tw 固定 17.92 ms（67200 px × 16 bit ÷ 60 Mbit/s，
 * SCK = D2PCLK1 120 MHz ÷ 2），摄像头 30 fps 推屏间隔 33.3 ms，与面板相位持续漂移。
 * 无 TE 脚时，一条水平缝出现的概率只取决于 |Tw − Tp|：
 *   Tw < Tp（写快）：缝在「写入起点所在帧」，占比 (Tp − Tw) / Tp；
 *   Tw > Tp（写慢）：写入所在帧整帧显示旧图（无缝），缝落在下一帧，占比 2(Tw − Tp) / Tp。
 * 两种情况都在 Tw ≈ Tp 时取最小值，所以**最优不是降帧率，而是让面板周期贴近 17.92 ms**。
 *
 * 按 33.3 ms 推屏间隔逐帧仿真的撕裂帧占比：
 *   0x0F 3.2% / 0x10 1.7% / **0x11 0.3%** / 0x12 1.9% / 0x13 2.8% / 0x14 4.7% / 0x15 6.6% / 0x18 11.9%
 * 即 0x15（约 50 Hz）比现状 0x0F（60 Hz）还差一倍，0x11（约 55.7 Hz）才是最优点。
 * 代价：刷新率由 60 Hz 降到 55.7 Hz，肉眼几乎无差别。 */
#define LCD_FRCTRL2_RTNA     0x11U

/* ========== 模块私有状态 ========== */
static uint16_t s_XOffset = 0U;      /* 原生窗口 X 偏移（MV=0 下恒为 0） */
static uint16_t s_YOffset = LCD_NATIVE_Y_OFFSET;  /* 原生窗口 Y 偏移（面板 280 行落在 GRAM 320 行的 20..299） */

/* 两个正交的方向概念（详见 lcd_st7789.h）：
 *   s_Scan   —— 驱动芯片方向，硬件 MADCTL 的 MY/MX，只有 4 种，纯硬件行为；
 *   s_Layout —— 缓冲区写入布局，决定横屏/竖屏，纯软件映射，不碰寄存器。 */
static LcdScan_t   s_Scan   = LCD_SCAN_NORMAL;
static LcdLayout_t s_Layout = LCD_LAYOUT_LANDSCAPE;

/* ========== 显示缓冲与 DMA 发送状态 ========== */
/* 裁切后的 280x240 RGB565，放 .dma_buffer（AXI）且 32 字节对齐，供 SPI DMA 取数 */
__attribute__((section(".dma_buffer"), aligned(32)))
static uint16_t s_ShowBuf[LCD_SHOW_PIXELS];

static volatile bool s_FlushBusy = false;   /* 发送进行中标志 */
static const uint16_t *s_SendBase = NULL;  /* 本次发送缓冲首地址（整帧缓冲，或 UI 后半区） */
static uint32_t s_SendTotal  = 0U;         /* 本次发送总像素数 */
static uint32_t s_SendOffset = 0U;         /* 已发送像素数 */

static volatile LcdOwner_t s_Owner = LCD_OWNER_NONE;   /* 当前显示所有者（UI / 摄像头互斥） */
static LcdFlushDoneFn s_FlushDoneCb = NULL;            /* 整帧发送完成回调（SPI DMA 中断上下文） */

/* 推屏失败计数：局部推屏被拒（脏区超逻辑分辨率/超容量/非持有者）、DMA 启动或续发失败、
 * 等待完成超时中止都会累加。上层原本只能"静默丢块"，靠这个计数才能发现。 */
static volatile uint32_t s_FlushFailCount = 0U;

/* ========== 寄存器级 SPI 填充（移植自反客，仅用于清屏/整块填充） ==========
 * 摄像头整帧走下方 DMA 路径；此处以纯轮询 TXP 写入 TXDR，供 LCD_Clear 使用。
 * 填充前把 DataSize 切到 16BIT（HAL_SPI_Init 重配），发完切回 8BIT，
 * 命令/参数路径仍走 8BIT 的 HAL_SPI_Transmit。 */

/* 关闭传输并清标志（对应 HAL 内部 SPI_CloseTransfer 的发送分支） */
static void Lcd_SpiCloseTransfer(SPI_HandleTypeDef *hspi)
{
    uint32_t itflag = hspi->Instance->SR;

    __HAL_SPI_CLEAR_EOTFLAG(hspi);
    __HAL_SPI_CLEAR_TXTFFLAG(hspi);

    __HAL_SPI_DISABLE(hspi);
    __HAL_SPI_DISABLE_IT(hspi, (SPI_IT_EOT | SPI_IT_TXP | SPI_IT_RXP | SPI_IT_DXP |
                                SPI_IT_UDR | SPI_IT_OVR | SPI_IT_FRE | SPI_IT_MODF));
    CLEAR_BIT(hspi->Instance->CFG1, SPI_CFG1_TXDMAEN | SPI_CFG1_RXDMAEN);

    if (hspi->State != HAL_SPI_STATE_BUSY_RX)
    {
        if ((itflag & SPI_FLAG_UDR) != 0UL)
        {
            SET_BIT(hspi->ErrorCode, HAL_SPI_ERROR_UDR);
            __HAL_SPI_CLEAR_UDRFLAG(hspi);
        }
    }
    if (hspi->State != HAL_SPI_STATE_BUSY_TX)
    {
        if ((itflag & SPI_FLAG_OVR) != 0UL)
        {
            SET_BIT(hspi->ErrorCode, HAL_SPI_ERROR_OVR);
            __HAL_SPI_CLEAR_OVRFLAG(hspi);
        }
    }
    if ((itflag & SPI_FLAG_MODF) != 0UL)
    {
        SET_BIT(hspi->ErrorCode, HAL_SPI_ERROR_MODF);
        __HAL_SPI_CLEAR_MODFFLAG(hspi);
    }
    if ((itflag & SPI_FLAG_FRE) != 0UL)
    {
        SET_BIT(hspi->ErrorCode, HAL_SPI_ERROR_FRE);
        __HAL_SPI_CLEAR_FREFLAG(hspi);
    }

    hspi->TxXferCount = (uint16_t)0UL;
    hspi->RxXferCount = (uint16_t)0UL;
}

/* 等待标志（带超时） */
static HAL_StatusTypeDef Lcd_SpiWaitFlag(SPI_HandleTypeDef *hspi, uint32_t flag,
                                         FlagStatus status, uint32_t tickstart, uint32_t timeout)
{
    while ((__HAL_SPI_GET_FLAG(hspi, flag) ? SET : RESET) == status)
    {
        if (((HAL_GetTick() - tickstart) >= timeout) || (timeout == 0U))
        {
            return HAL_TIMEOUT;
        }
    }
    return HAL_OK;
}

/* 发送收尾：等 TXC → 请求挂起 → 等待挂起完成 → 关闭 → 清挂起标志 */
static void Lcd_SpiFinishTransfer(SPI_HandleTypeDef *hspi, uint32_t tickstart, uint32_t timeout)
{
    Lcd_SpiWaitFlag(hspi, SPI_FLAG_TXC, RESET, tickstart, timeout);

    SET_BIT(hspi->Instance->CR1, SPI_CR1_CSUSP);
    Lcd_SpiWaitFlag(hspi, SPI_FLAG_SUSP, RESET, tickstart, timeout);
    Lcd_SpiCloseTransfer(hspi);
    SET_BIT(hspi->Instance->IFCR, SPI_IFCR_SUSPC);
}

/* 启动发送：TSIZE=0 不限制长度，半双工时方向切发送 */
static void Lcd_SpiStartTransfer(SPI_HandleTypeDef *hspi)
{
    if (hspi->Init.Direction == SPI_DIRECTION_1LINE)
    {
        SPI_1LINE_TX(hspi);
    }
    MODIFY_REG(hspi->Instance->CR2, SPI_CR2_TSIZE, 0);
    __HAL_SPI_ENABLE(hspi);
    if (hspi->Init.Mode == SPI_MODE_MASTER)
    {
        SET_BIT(hspi->Instance->CR1, SPI_CR1_CSTART);
    }
}

/* 单色填充发送：count 个 16 位像素全部为 color（清屏/填充/画点用） */
static HAL_StatusTypeDef Lcd_SpiTransmitFill(SPI_HandleTypeDef *hspi, uint16_t color, uint32_t count)
{
    uint32_t tickstart;
    const uint32_t timeout = 1000U;
    const uint32_t color32 = ((uint32_t)color << 16) | color;   /* 32 位快路径：两像素一批 */
    uint32_t remain = count;
    HAL_StatusTypeDef errorcode = HAL_OK;

    __HAL_LOCK(hspi);

    if (hspi->State != HAL_SPI_STATE_READY)
    {
        __HAL_UNLOCK(hspi);
        return HAL_BUSY;
    }
    if (count == 0U)
    {
        __HAL_UNLOCK(hspi);
        return HAL_ERROR;
    }

    /* 切换 16 位数据宽度 */
    hspi->Init.DataSize = SPI_DATASIZE_16BIT;
    if (HAL_SPI_Init(hspi) != HAL_OK)
    {
        hspi->Init.DataSize = SPI_DATASIZE_8BIT;
        HAL_SPI_Init(hspi);
        __HAL_UNLOCK(hspi);
        return HAL_ERROR;
    }

    tickstart = HAL_GetTick();
    hspi->State = HAL_SPI_STATE_BUSY_TX;
    hspi->ErrorCode = HAL_SPI_ERROR_NONE;
    hspi->pRxBuffPtr = NULL;
    hspi->TxISR = NULL;
    hspi->RxISR = NULL;

    Lcd_SpiStartTransfer(hspi);

    while (remain > 0U)
    {
        if (__HAL_SPI_GET_FLAG(hspi, SPI_FLAG_TXP))
        {
            if ((remain > 1U) && (hspi->Init.FifoThreshold > SPI_FIFO_THRESHOLD_01DATA))
            {
                *(__IO uint32_t *)&hspi->Instance->TXDR = color32;
                remain -= 2U;
            }
            else
            {
                *(__IO uint16_t *)&hspi->Instance->TXDR = color;
                remain--;
            }
        }
        else if (((HAL_GetTick() - tickstart) >= timeout) || (timeout == 0U))
        {
            Lcd_SpiCloseTransfer(hspi);
            hspi->Init.DataSize = SPI_DATASIZE_8BIT;
            HAL_SPI_Init(hspi);
            __HAL_UNLOCK(hspi);
            SET_BIT(hspi->ErrorCode, HAL_SPI_ERROR_TIMEOUT);
            hspi->State = HAL_SPI_STATE_READY;
            return HAL_ERROR;
        }
    }

    Lcd_SpiFinishTransfer(hspi, tickstart, timeout);
    if (hspi->ErrorCode != HAL_SPI_ERROR_NONE)
    {
        errorcode = HAL_ERROR;
    }

    /* 恢复 8 位数据宽度（命令/参数按 8 位传输） */
    hspi->Init.DataSize = SPI_DATASIZE_8BIT;
    HAL_SPI_Init(hspi);

    __HAL_UNLOCK(hspi);
    hspi->State = HAL_SPI_STATE_READY;
    return errorcode;
}

/* ========== 命令/数据底层写入（软件 CS：整条命令期间 CS 保持低） ========== */

static void Lcd_WriteCmd(uint8_t cmd)
{
    HAL_GPIO_WritePin(LCD_CS_PORT, LCD_CS_PIN, GPIO_PIN_RESET);
    HAL_GPIO_WritePin(LCD_DC_PORT, LCD_DC_PIN, GPIO_PIN_RESET);
    HAL_SPI_Transmit(&hspi4, &cmd, 1U, 100U);
    HAL_GPIO_WritePin(LCD_DC_PORT, LCD_DC_PIN, GPIO_PIN_SET);
    HAL_GPIO_WritePin(LCD_CS_PORT, LCD_CS_PIN, GPIO_PIN_SET);
}

static void Lcd_WriteData8(uint8_t val)
{
    HAL_GPIO_WritePin(LCD_CS_PORT, LCD_CS_PIN, GPIO_PIN_RESET);
    HAL_GPIO_WritePin(LCD_DC_PORT, LCD_DC_PIN, GPIO_PIN_SET);
    HAL_SPI_Transmit(&hspi4, &val, 1U, 100U);
    HAL_GPIO_WritePin(LCD_CS_PORT, LCD_CS_PIN, GPIO_PIN_SET);
}

/* 16 位参数：高字节在前（拆成两个 8 位发送，与 ST7789 时序一致） */
static void Lcd_WriteData16(uint16_t val)
{
    Lcd_WriteData8((uint8_t)(val >> 8));
    Lcd_WriteData8((uint8_t)(val & 0xFFU));
}

/* 设置显存写入窗口并发 RAMWR(0x2C)，坐标叠加当前方向偏移 */
static void Lcd_SetAddress(uint16_t x1, uint16_t y1, uint16_t x2, uint16_t y2)
{
    Lcd_WriteCmd(0x2A);
    Lcd_WriteData16(x1 + s_XOffset);
    Lcd_WriteData16(x2 + s_XOffset);

    Lcd_WriteCmd(0x2B);
    Lcd_WriteData16(y1 + s_YOffset);
    Lcd_WriteData16(y2 + s_YOffset);

    Lcd_WriteCmd(0x2C);
}

/* ========== 公开接口 ========== */

void LCD_BacklightOn(void)
{
    HAL_GPIO_WritePin(LCD_BL_PORT, LCD_BL_PIN, GPIO_PIN_SET);
}

void LCD_BacklightOff(void)
{
    HAL_GPIO_WritePin(LCD_BL_PORT, LCD_BL_PIN, GPIO_PIN_RESET);
}

/* ========== 方向：硬件扫描方向（4 种）+ 软件写入布局（横/竖） ========== */

/* MADCTL 取值表：只有 MY/MX 参与；MV/ML/MH/RGB 恒为 0（原因见 lcd_st7789.h）。
 *   MY=0x80 行地址序、MX=0x40 列地址序、MV=0x20 行列交换、
 *   ML=0x10 垂直刷新序、RGB=0x08 色彩序、MH=0x04 水平刷新序。 */
static uint8_t Lcd_ScanToMadctl(LcdScan_t scan)
{
    switch (scan)
    {
    case LCD_SCAN_ROTATE_180:   return 0xC0U;   /* MY=1 MX=1 */
    case LCD_SCAN_MIRROR_X:     return 0x40U;   /* MX=1      */
    case LCD_SCAN_MIRROR_Y:     return 0x80U;   /* MY=1      */
    case LCD_SCAN_NORMAL:
    default:                    return 0x00U;
    }
}

/* 驱动芯片方向：**只有正 / 180° / 左右镜像 / 上下镜像这 4 种**，没有 90°/270°。
 * 纯硬件行为：MY/MX 翻转 GRAM 写入地址计数器的方向，缓冲区内容不用动，芯片自己把地址翻过来。
 * ⚠ 非 LCD_SCAN_NORMAL 时写入方向与面板扫描方向反向，一帧内两指针必然交叉一次
 *   → 必定一条水平缝。因此默认只用 LCD_SCAN_NORMAL；这 4 个方向是给面板反贴等
 *   软件无法补偿的装配留的出口，不是常规显示方向的手段。 */
void LCD_SetScan(LcdScan_t scan)
{
    /* 改 MADCTL 会影响在途 DMA 的地址推进，必须先等发送结束 */
    LCD_WaitFlushIdle();

    Lcd_WriteCmd(0x36);
    Lcd_WriteData8(Lcd_ScanToMadctl(scan));
    s_Scan = scan;

    /* 窗口偏移与扫描方向无关：MY/MX 只翻转窗口内的地址计数方向，窗口本身由 CASET/RASET 显式给出 */
    s_XOffset = 0U;
    s_YOffset = LCD_NATIVE_Y_OFFSET;
}

LcdScan_t LCD_GetScan(void)
{
    return s_Scan;
}

/* 缓冲区写入布局：横屏 280x240 / 竖屏 240x280。**横竖屏只由这里决定**。
 * 纯软件映射（改 Lcd_LogicalToNative 的分支），不写任何硬件寄存器，
 * 因此切换横竖屏不会改变「DMA 写入与面板扫描同轴」这个前提，不会引入斜纹。 */
void LCD_SetLayout(LcdLayout_t layout)
{
    /* 虽不动寄存器，仍先等在途 DMA：布局切换后发送缓冲的映射含义变了 */
    LCD_WaitFlushIdle();
    s_Layout = layout;
}

LcdLayout_t LCD_GetLayout(void)
{
    return s_Layout;
}

uint16_t LCD_GetLogicalWidth(void)
{
    return (s_Layout == LCD_LAYOUT_LANDSCAPE) ? LCD_LANDSCAPE_WIDTH : LCD_PORTRAIT_WIDTH;
}

uint16_t LCD_GetLogicalHeight(void)
{
    return (s_Layout == LCD_LAYOUT_LANDSCAPE) ? LCD_LANDSCAPE_HEIGHT : LCD_PORTRAIT_HEIGHT;
}

/* 逻辑坐标 → 面板原生坐标（MV=0，nx∈[0,240)、ny∈[0,280)）
 * 这里只做「转置」一件事——横竖屏；镜像/180° 交给硬件 MADCTL（LCD_SetScan），两者正交。
 * 横屏取向与原固件 MADCTL=0x70(MV=1,MX=1,MY=0) 逐点等价：MV=1 让 CASET 驱动物理 Y，
 * MX=1 反转该计数器 → 物理 Y = 299-x（缓冲相对坐标 ny = 279-lx）；RASET 驱动物理 X
 * 且 MY=0 不反转 → nx = ly。
 * 注意纯转置 (nx=ly, ny=lx) 数学上是**镜像**（仿射行列式 -1）不是旋转，必须再翻转一个轴。 */
static void Lcd_LogicalToNative(uint32_t lx, uint32_t ly, uint32_t *nx, uint32_t *ny)
{
    if (s_Layout == LCD_LAYOUT_LANDSCAPE)
    {
        *nx = ly;                                 /* 逻辑 y → 物理列 */
        *ny = (LCD_LANDSCAPE_WIDTH - 1U) - lx;    /* 逻辑 x → 物理行（反向） */
    }
    else
    {
        *nx = lx;                                 /* 竖屏：逻辑坐标即原生坐标 */
        *ny = ly;
    }
}

/* ST7789 上电初始化（序列与反客例程一致）
 * 收尾时把方向拆成两件事分别设定：硬件扫描方向 = 正（MADCTL=0x00），写入布局 = 横屏 280x240。 */
void LCD_Init(void)
{
    HAL_GPIO_WritePin(LCD_CS_PORT, LCD_CS_PIN, GPIO_PIN_SET);
    HAL_GPIO_WritePin(LCD_DC_PORT, LCD_DC_PIN, GPIO_PIN_SET);
    LCD_BacklightOff();
    HAL_Delay(10);            /* 上电/复位后需等待至少 5ms 才能发指令 */

    Lcd_WriteCmd(0x01);       /* SWRESET 软复位：MCU 中途复位可能让面板停在半截命令状态，先复位接口状态机 */
    HAL_Delay(10);            /* SWRESET 后需 ≥5ms 才能发后续指令 */

    Lcd_WriteCmd(0x3A); Lcd_WriteData8(0x05);    /* 接口像素格式：16 位 RGB565 */

    /* 电源/电压类寄存器：厂家固定值 */
    Lcd_WriteCmd(0xB2);                                       /* 后门电压 */
    Lcd_WriteData8(0x0C); Lcd_WriteData8(0x0C); Lcd_WriteData8(0x00);
    Lcd_WriteData8(0x33); Lcd_WriteData8(0x33);
    Lcd_WriteCmd(0xB7); Lcd_WriteData8(0x35);                 /* 栅极电压 VGH/VGL */
    Lcd_WriteCmd(0xBB); Lcd_WriteData8(0x19);                 /* 公共电压 VCOM */
    Lcd_WriteCmd(0xC0); Lcd_WriteData8(0x2C);                 /* LCM 控制 */
    Lcd_WriteCmd(0xC2); Lcd_WriteData8(0x01);                 /* VDV/VRH 用户可调 */
    Lcd_WriteCmd(0xC3); Lcd_WriteData8(0x12);                 /* VRH */
    Lcd_WriteCmd(0xC4); Lcd_WriteData8(0x20);                 /* VDV */
    /* 帧率取 LCD_FRCTRL2_RTNA（见文件头推导）：让面板周期贴近整帧 DMA 的 17.92 ms，
     * 使「写入指针 vs 扫描指针」的相位差最小，水平缝出现概率最低。
     * 注：早期注释记录的「0x08 面板不显示 / 0x1E 被钳位」与手册不符——
     * 0x08 实为 76.9 Hz（比 60 Hz 更快），0x1E 实为 39.8 Hz（合法值），都不该异常，
     * 当时多半是寄存器未生效或观察方式有误，不作为本屏不可调帧率的依据。 */
    Lcd_WriteCmd(0xC6); Lcd_WriteData8(LCD_FRCTRL2_RTNA);
    Lcd_WriteCmd(0xD0);                                       /* 电源控制 */
    Lcd_WriteData8(0xA4); Lcd_WriteData8(0xA1);

    /* Gamma 校正：正极 / 负极 */
    Lcd_WriteCmd(0xE0);
    Lcd_WriteData8(0xD0); Lcd_WriteData8(0x04); Lcd_WriteData8(0x0D); Lcd_WriteData8(0x11);
    Lcd_WriteData8(0x13); Lcd_WriteData8(0x2B); Lcd_WriteData8(0x3F); Lcd_WriteData8(0x54);
    Lcd_WriteData8(0x4C); Lcd_WriteData8(0x18); Lcd_WriteData8(0x0D); Lcd_WriteData8(0x0B);
    Lcd_WriteData8(0x1F); Lcd_WriteData8(0x23);
    Lcd_WriteCmd(0xE1);
    Lcd_WriteData8(0xD0); Lcd_WriteData8(0x04); Lcd_WriteData8(0x0C); Lcd_WriteData8(0x11);
    Lcd_WriteData8(0x13); Lcd_WriteData8(0x2C); Lcd_WriteData8(0x3F); Lcd_WriteData8(0x44);
    Lcd_WriteData8(0x51); Lcd_WriteData8(0x2F); Lcd_WriteData8(0x1F); Lcd_WriteData8(0x1F);
    Lcd_WriteData8(0x20); Lcd_WriteData8(0x23);

    Lcd_WriteCmd(0x21);                                       /* 反显开（常黑面板） */

    /* 硬件方向：正（MY=0 MX=0，MADCTL=0x00）。MV/ML/MH 恒 0，写入与扫描同轴。
     * 横竖屏不在这里配——它由缓冲区写入布局决定，见下一行。 */
    LCD_SetScan(LCD_SCAN_NORMAL);
    /* 写入布局：默认横屏 280x240（逻辑 (x,y) → 原生 (nx=y, ny=279-x)） */
    LCD_SetLayout(LCD_LAYOUT_LANDSCAPE);

    Lcd_WriteCmd(0x11); HAL_Delay(120);                       /* 退出休眠，等待电源/时钟稳定 */
    Lcd_WriteCmd(0x29);                                       /* 开显示 */

    LCD_Clear(LCD_COLOR_BLACK);                               /* 清屏 */
    LCD_BacklightOn();                                        /* 最后开背光，避免闪白 */
}

void LCD_Clear(uint16_t color)
{
    /* 始终按原生全窗口清屏，与逻辑方向无关 */
    Lcd_SetAddress(0U, 0U, (uint16_t)(LCD_NATIVE_WIDTH - 1U), (uint16_t)(LCD_NATIVE_HEIGHT - 1U));

    HAL_GPIO_WritePin(LCD_CS_PORT, LCD_CS_PIN, GPIO_PIN_RESET);
    HAL_GPIO_WritePin(LCD_DC_PORT, LCD_DC_PIN, GPIO_PIN_SET);
    Lcd_SpiTransmitFill(&hspi4, color, LCD_NATIVE_PIXELS);
    HAL_GPIO_WritePin(LCD_CS_PORT, LCD_CS_PIN, GPIO_PIN_SET);
}

/* ========== 显示缓冲与 SPI DMA 路径 ========== */

/* 收尾：拉高片选、恢复 8 位、清忙标志，并通知完成回调（LVGL 靠它解除 flush 等待） */
static void Lcd_FinishFlush(void)
{
    HAL_GPIO_WritePin(LCD_CS_PORT, LCD_CS_PIN, GPIO_PIN_SET);
    hspi4.Init.DataSize = SPI_DATASIZE_8BIT;
    (void)HAL_SPI_Init(&hspi4);
    s_FlushBusy = false;

    if (s_FlushDoneCb != NULL)
    {
        s_FlushDoneCb();
    }
}

/* 发送一段（内部）：从 s_SendOffset 起最多 LCD_SEND_CHUNK 像素；启动失败时内部收尾并返回 false */
static bool Lcd_SendChunk(void)
{
    uint32_t remain = s_SendTotal - s_SendOffset;
    uint16_t len = (remain > LCD_SEND_CHUNK) ? (uint16_t)LCD_SEND_CHUNK : (uint16_t)remain;

    if (HAL_SPI_Transmit_DMA(&hspi4, (const uint8_t *)(s_SendBase + s_SendOffset), len) != HAL_OK)
    {
        /* 启动失败：释放片选并恢复 8 位，避免 SPI 停在发送态 */
        Lcd_FinishFlush();
        return false;
    }
    s_SendOffset += len;
    return true;
}

/* 当前布局下，原生缓冲索引对逻辑 x/y 的步长：
 * idx = ny*LCD_NATIVE_WIDTH + nx，代入 Lcd_LogicalToNative 后对 (lx,ly) 是线性的。
 * 只需在循环外判断一次布局，内层退化成纯加法（摄像头 30fps 每帧 67200 像素）。
 * 硬件扫描方向（s_Scan）不参与这里——它由芯片在 GRAM 地址计数时翻转。 */
static void Lcd_GetStrides(int32_t *stride_x, int32_t *stride_y)
{
    if (s_Layout == LCD_LAYOUT_LANDSCAPE)
    {
        /* nx=ly, ny=279-lx → idx = (279-lx)*NW + ly */
        *stride_x = -(int32_t)LCD_NATIVE_WIDTH;
        *stride_y = 1;
    }
    else
    {
        /* nx=lx, ny=ly     → idx = ly*NW + lx */
        *stride_x = 1;
        *stride_y = (int32_t)LCD_NATIVE_WIDTH;
    }
}

/* 居中裁切 + 按当前布局写入原生缓冲。
 * 8x8 分块：源端按行连续读（步长 src_width），目标端按块内步长写，
 * 一个块只碰 8 条源 cache line 和 8 条目标 cache line，避免整帧转置时的 cache 抖动。
 * 源帧任一轴小于逻辑尺寸时返回 false：320x240 的摄像头源在竖屏布局（240x280）下
 * 高度不足，无法填满屏幕，需上层改用缩放或保持横屏布局。 */
bool LCD_CropToBuffer(const uint16_t *src, uint16_t src_width, uint16_t src_height)
{
    int32_t  stride_x;
    int32_t  stride_y;
    uint32_t log_w;
    uint32_t log_h;
    uint32_t x_offset;
    uint32_t y_offset;
    uint32_t nx;
    uint32_t ny;
    uint32_t by;
    uint32_t bx;

    log_w = LCD_GetLogicalWidth();
    log_h = LCD_GetLogicalHeight();

    if ((src == NULL) || (src_width < log_w) || (src_height < log_h))
    {
        return false;
    }

    x_offset = (uint32_t)((src_width - log_w) / 2U);
    y_offset = (uint32_t)((src_height - log_h) / 2U);
    Lcd_GetStrides(&stride_x, &stride_y);

    for (by = 0U; by < log_h; by += LCD_ROT_BLOCK)
    {
        uint32_t ly_end = ((by + LCD_ROT_BLOCK) < log_h) ? (by + LCD_ROT_BLOCK) : log_h;

        for (bx = 0U; bx < log_w; bx += LCD_ROT_BLOCK)
        {
            uint32_t lx_end = ((bx + LCD_ROT_BLOCK) < log_w) ? (bx + LCD_ROT_BLOCK) : log_w;

            Lcd_LogicalToNative(bx, by, &nx, &ny);
            int32_t dst = (int32_t)(ny * LCD_NATIVE_WIDTH + nx);

            for (uint32_t ly = by; ly < ly_end; ly++)
            {
                const uint16_t *srow = &src[(ly + y_offset) * src_width + x_offset + bx];
                int32_t d = dst;

                for (uint32_t lx = bx; lx < lx_end; lx++)
                {
                    s_ShowBuf[d] = *srow++;
                    d += stride_x;
                }
                dst += stride_y;
            }
        }
    }

    return true;
}

/* 按逻辑坐标在原生缓冲内填充矩形（纯内存，不碰 SPI），边界按当前布局的逻辑宽高自动裁剪 */
void LCD_FillRectBuffer(uint16_t x, uint16_t y, uint16_t width, uint16_t height, uint16_t color)
{
    uint32_t log_w = LCD_GetLogicalWidth();
    uint32_t log_h = LCD_GetLogicalHeight();
    uint32_t row;
    uint32_t col;

    if (((uint32_t)x >= log_w) || ((uint32_t)y >= log_h))
    {
        return;
    }
    if (((uint32_t)x + width) > log_w)
    {
        width = (uint16_t)(log_w - x);
    }
    if (((uint32_t)y + height) > log_h)
    {
        height = (uint16_t)(log_h - y);
    }

    for (row = 0U; row < height; row++)
    {
        for (col = 0U; col < width; col++)
        {
            uint32_t nx;
            uint32_t ny;

            Lcd_LogicalToNative((uint32_t)x + col, (uint32_t)y + row, &nx, &ny);
            s_ShowBuf[ny * LCD_NATIVE_WIDTH + nx] = color;
        }
    }
}

/* 记一次推屏失败并返回 false：调用点写成 `return Lcd_Fail();`，保证"丢块"必留痕 */
static bool Lcd_Fail(void)
{
    s_FlushFailCount++;
    return false;
}

/* ========== 显示所有权（UI 与摄像头互斥） ========== */

/* 申请所有权：已被他人占用返回 false；成功前先等在途整帧 DMA 发完 */
bool LCD_Acquire(LcdOwner_t owner)
{
    if ((s_Owner != LCD_OWNER_NONE) && (s_Owner != owner))
    {
        return false;
    }

    LCD_WaitFlushIdle();
    s_Owner = owner;
    return true;
}

/* 释放所有权：非持有者调用无效；释放前先等在途整帧 DMA 发完 */
void LCD_Release(LcdOwner_t owner)
{
    if (s_Owner != owner)
    {
        return;
    }

    LCD_WaitFlushIdle();
    s_Owner = LCD_OWNER_NONE;
}

LcdOwner_t LCD_GetOwner(void)
{
    return s_Owner;
}

uint16_t *LCD_GetShowBuffer(void)
{
    return s_ShowBuf;
}

void LCD_SetFlushDoneCallback(LcdFlushDoneFn cb)
{
    s_FlushDoneCb = cb;
}

/* 启动发送（内部）：设原生窗口 → 切 16 位 → 拉低片选 → 清 cache → 首段 DMA
 * 窗口用原生坐标；启动失败时内部已收尾并触发完成回调，避免 LVGL 一直等 flush_ready */
static bool Lcd_StartSend(uint16_t nx1, uint16_t ny1, uint16_t nx2, uint16_t ny2,
                          const uint16_t *base, uint32_t pixels)
{
    /* 1) 8 位模式下设置窗口并发 RAMWR（命令/参数必须 8 位，须在切 16 位前完成） */
    Lcd_SetAddress(nx1, ny1, nx2, ny2);

    /* 2) 切 16 位数据宽度（HAL 按 HALFWORD 对齐搬运），准备像素 DMA */
    hspi4.Init.DataSize = SPI_DATASIZE_16BIT;
    if (HAL_SPI_Init(&hspi4) != HAL_OK)
    {
        Lcd_FinishFlush();
        return false;
    }

    s_FlushBusy  = true;
    s_SendBase   = base;
    s_SendTotal  = pixels;
    s_SendOffset = 0U;

    /* 3) 拉低片选进入数据阶段，分段之间保持低 */
    HAL_GPIO_WritePin(LCD_CS_PORT, LCD_CS_PIN, GPIO_PIN_RESET);
    HAL_GPIO_WritePin(LCD_DC_PORT, LCD_DC_PIN, GPIO_PIN_SET);

    /* DMA 从内存取数，发送前必须把 D-Cache 刷回（长度向上取整到 cache line） */
    SCB_CleanDCache_by_Addr((uint32_t *)((uintptr_t)base & ~(uintptr_t)31U),
                            (int32_t)((pixels * 2U + 31U) & ~31U));

    return Lcd_SendChunk();
}

/* 整帧发送：缓冲按原生 240x280 行主序存放，窗口恒为原生全窗口（与布局/扫描方向都无关）
 * 只有显示所有者能发起发送；上一帧未发完直接返回 false（调用方丢帧） */
bool LCD_FlushBuffer(LcdOwner_t owner)
{
    if (s_Owner != owner)
    {
        return false;   /* 非所有者：UI 与摄像头互斥 */
    }
    if (s_FlushBusy)
    {
        return false;   /* 上一帧未发完，主动丢弃本帧 */
    }

    return Lcd_StartSend(0U, 0U,
                         (uint16_t)(LCD_NATIVE_WIDTH - 1U), (uint16_t)(LCD_NATIVE_HEIGHT - 1U),
                         s_ShowBuf, LCD_NATIVE_PIXELS);
}

/* UI 局部刷新：把 LVGL 逻辑矩形按当前布局映射拷入缓冲后半区，再按对应原生窗口 DMA 发送。
 * src 为 LVGL 绘制缓冲（逻辑行主序，行宽 = x2-x1+1），像素数必须 ≤ LCD_UI_BUF_PIXELS。
 * 拷贝完成后立即返回，DMA 在后台发送；下一次进入本函数时调用方应先等上一次发完。
 * 窗口取逻辑矩形两对角映射后的最小/最大：布局映射是转置或恒等，结果仍是轴对齐矩形。 */
bool LCD_FlushRect(LcdOwner_t owner, uint16_t x1, uint16_t y1, uint16_t x2, uint16_t y2,
                   const uint16_t *src)
{
    uint16_t *dst = s_ShowBuf + LCD_UI_BUF_PIXELS;   /* 后半区作映射后的 DMA 发送缓冲 */
    uint32_t  log_w = LCD_GetLogicalWidth();
    uint32_t  log_h = LCD_GetLogicalHeight();
    uint32_t  w;
    uint32_t  h;
    uint32_t  nx_a;
    uint32_t  ny_a;
    uint32_t  nx_b;
    uint32_t  ny_b;
    uint32_t  nx1;
    uint32_t  ny1;
    uint32_t  nx2;
    uint32_t  ny2;

    if ((s_Owner != owner) || (src == NULL))
    {
        return Lcd_Fail();   /* 非持有者 / 空源：这块脏区不会上屏 */
    }
    if (s_FlushBusy)
    {
        return Lcd_Fail();   /* 上一条带未发完，调用方（UI_FlushCb）已先 WaitFlushIdle，这里只做兜底 */
    }
    if ((x1 > x2) || (y1 > y2) || (x2 >= log_w) || (y2 >= log_h))
    {
        /* 脏区超出当前逻辑分辨率：典型是运行期切了 LCD_SetLayout() 却没同步
         * lv_display_set_resolution()，LVGL 仍按旧分辨率给矩形 */
        return Lcd_Fail();
    }

    w = (uint32_t)x2 - x1 + 1U;
    h = (uint32_t)y2 - y1 + 1U;
    if ((w * h) > LCD_UI_BUF_PIXELS)
    {
        return Lcd_Fail();   /* 超出后半区容量：LVGL 应保证单次脏区不超过绘制缓冲 */
    }

    /* 逻辑矩形的两个对角映射到原生坐标，取最小/最大得原生窗口 */
    Lcd_LogicalToNative(x1, y1, &nx_a, &ny_a);
    Lcd_LogicalToNative(x2, y2, &nx_b, &ny_b);
    nx1 = (nx_a < nx_b) ? nx_a : nx_b;
    nx2 = (nx_a < nx_b) ? nx_b : nx_a;
    ny1 = (ny_a < ny_b) ? ny_a : ny_b;
    ny2 = (ny_a < ny_b) ? ny_b : ny_a;

    /* 按布局映射拷贝：目标按原生行主序连续存放，供 DMA 线性取数 */
    for (uint32_t ly = y1; ly <= y2; ly++)
    {
        const uint16_t *srow = &src[(ly - y1) * w];

        for (uint32_t lx = x1; lx <= x2; lx++)
        {
            uint32_t nx;
            uint32_t ny;

            Lcd_LogicalToNative(lx, ly, &nx, &ny);
            dst[(ny - ny1) * (nx2 - nx1 + 1U) + (nx - nx1)] = srow[lx - x1];
        }
    }

    if (!Lcd_StartSend((uint16_t)nx1, (uint16_t)ny1, (uint16_t)nx2, (uint16_t)ny2, dst, w * h))
    {
        return Lcd_Fail();   /* 窗口已设但 DMA 启动失败（内部已收尾），本块不上屏 */
    }

    return true;
}

bool LCD_IsFlushBusy(void)
{
    return s_FlushBusy;
}

uint32_t LCD_GetFlushFailCount(void)
{
    return s_FlushFailCount;
}

/* 阻塞等待在途整帧 DMA 发完（整帧 60 Mbit/s 下最长约 17.9 ms） */
void LCD_WaitFlushIdle(void)
{
    uint32_t tick = HAL_GetTick();

    /* 忙等：调用方都是任务上下文，且期间高优先级任务仍可抢占
     * 超时说明在途 DMA 丢了完成中断：强制中止并收尾，否则调用方（UI / 摄像头任务）会永久卡死在这里 */
    while (s_FlushBusy)
    {
        if ((HAL_GetTick() - tick) >= LCD_FLUSH_TIMEOUT_MS)
        {
            (void)HAL_SPI_Abort(&hspi4);
            Lcd_FinishFlush();   /* 拉高片选、恢复 8 位、清忙标志、触发完成回调 */
            s_FlushFailCount++;  /* 丢完成中断 = 本次发送被截断，记一次失败 */
            break;
        }
    }
}

/* DMA 发送完成（EOT 中断）：还有剩余就续发下一段，否则收尾 */
void HAL_SPI_TxCpltCallback(SPI_HandleTypeDef *hspi)
{
    if (hspi->Instance != SPI4)
    {
        return;
    }

    if (s_SendOffset < s_SendTotal)
    {
        if (!Lcd_SendChunk())     /* 续发下一段；启动失败已在内部收尾，本帧只发出一部分 */
        {
            s_FlushFailCount++;
        }
    }
    else
    {
        Lcd_FinishFlush();         /* 本次发送结束：释放片选、恢复 8 位、通知完成回调 */
    }
}
