# 模块 · LCD 显示（ST7789）

> [索引](../README.md)　|　280×240 横屏，SPI4 推屏，UI 与摄像头共用一块显示缓冲

## 1. MCU 底层（Core 层）

| 资源 | 配置 |
|---|---|
| SPI4 | 主机、NSS 软件、60 Mbit/s、8 位起步（推屏切 16 位）；引脚速度必须 VERY_HIGH |
| DMA1_Stream1 | SPI4_TX，半字宽、HIGH |
| GPIO | PE12=SCK、PE14=MOSI、PE11=CS（软件）、PE15=DC、PD15=背光 |
| 内存 | 显示缓冲 `s_ShowBuf[67200]` 落 `.dma_buffer`（AXI，32 对齐） |

## 2. BSP 层（[lcd_st7789.c](file:///d:/.wm/MCU/STM32H7xx/FK743M3-VGT6/BSP/lcd/lcd_st7789.c)）

- **初始化**：SPI 发命令序列（8 位）；随后 `LCD_SetScan(LCD_SCAN_NORMAL)` + `LCD_SetLayout(LCD_LAYOUT_LANDSCAPE)`。
- **方向 = 两个正交概念**（本模块的核心设计）：
  1. **驱动芯片方向 `LcdScan_t`（硬件，4 种）** —— MADCTL 的 `MY`/`MX`，即正 / 180° / 左右镜像 / 上下镜像。
     芯片**只有这 4 种，没有 90°/270°**；`MV`/`ML`/`MH`/`RGB` 恒为 0。纯硬件行为，缓冲区内容不用动。
  2. **缓冲区写入布局 `LcdLayout_t`（软件，2 种）** —— 横屏 280×240 / 竖屏 240×280。
     纯软件映射（`Lcd_LogicalToNative()`），不写任何寄存器；**横竖屏只由这里决定**。
  - 2 × 4 = 8 种观感，正好覆盖 240×280 图像的全部朝向（旋转 0/90/180/270 × 镜像 2 态 = 二面体群 D4）。
- **为什么硬件给不出 90°**：面板是 240 条源极线（物理列，源极驱动一次并行输出）+ 280 条栅极线（物理行，栅极驱动是移位寄存器、一次只开一条逐条推进）。"刷新"就是这个移位寄存器的推进，**永远沿 280 轴**，只能正走或倒走；转置需要另一种玻璃走线与驱动通道分配，寄存器层面不存在该开关。
- **MV 的真实语义**：只改 MCU 地址空间到 GRAM 的映射（CASET/RASET 谁驱动物理 X/Y），**不改面板扫描方向**。`MV=1` 后 DMA 外层推进方向变成物理 X，与扫描垂直相交 → 对角斜纹。故恒定 `MV=0`。
- **镜像陷阱**：纯转置 `(nx=ly, ny=lx)` 数学上是**镜像**（仿射行列式 -1）不是旋转，画面会翻转。横屏必须取 `nx=ly, ny=279-lx`，才与原 `MADCTL=0x70`(MV=1,MX=1,MY=0) 逐点等价（MX=1 反转 CASET 计数器 → 物理Y=299-x）。已用 Python 逐点比对 67200 点零差异。
- **⚠ 非 `LCD_SCAN_NORMAL` 的代价**：`MY`/`MX` 翻转的是 GRAM 写入地址计数方向，写入方向与面板扫描方向变成**反向**，一帧内两个指针必然交叉一次 → **必定一条水平缝**。所以默认只用 `LCD_SCAN_NORMAL`；这 4 个方向是给面板反贴等软件无法补偿的装配留的出口。
- **步长式映射**：映射对 (lx,ly) 是线性的，`Lcd_GetStrides()` 在循环外判断一次布局，内层退化成纯加法；`LCD_CropToBuffer()` 按 8×8 分块（块边界按逻辑尺寸钳位），源端按行连续读，避免整帧转置的 cache 抖动。
- **分段 DMA**：HAL NDTR 只有 16 位（≤65535），一帧 67200 像素分两段各 33600 发送；段间 CS 保持低、DC 保持高，`HAL_SPI_TxCpltCallback` 续发，整帧完才拉高 CS。
- **8/16 位动态切换**：像素阶段 `SPI_DATASIZE_16BIT` 重配 `HAL_SPI_Init`，完事切回——8 位外设直接写 16 位半字会字节错位。
- **推屏前** `SCB_CleanDCache_by_Addr()`（长度向上取整到 32 字节），否则 DMA 发的是 cache 里的旧数据。
- **裁切** `LCD_CropToBuffer(src, src_width, src_height)`：按当前布局的逻辑尺寸居中裁切并写入原生 240×280 缓冲，返回 `bool`。源帧任一轴不足时返回 false（320×240 源在竖屏布局下高度不足，无法填满）。
- **局部推屏** `LCD_FlushRect()`：UI（LVGL PARTIAL）把逻辑矩形按当前布局映射拷入缓冲**后半区**，按对应原生窗口 DMA 发送；像素数 ≤ `LCD_UI_BUF_PIXELS`(33600)，超限返回 false。
- **失败计数** `LCD_GetFlushFailCount()`：`LCD_FlushRect()` 的每一次 false（非持有者 / 空源 / 上一条带未发完 / 脏区超逻辑分辨率 / 超容量 / DMA 启动失败）、分段续发失败、`LCD_WaitFlushIdle()` 超时中止都会累加。UI 的 `flush_cb` 无论成败都放行 `flush_ready`（宁可丢块也不卡死 LVGL），没有这个计数丢块就是完全静默的；UI 任务每 5 s 在计数变化时打印 `[UI] lcd flush fail count=N`。**不计** `LCD_FlushBuffer()` 的返回值——摄像头"上一帧未发完主动丢帧"是设计内行为。
- **所有权仲裁**：`LcdOwner_t{NONE, UI, CAMERA}`，只有持有者能发起发送；Acquire/Release 前都 `LCD_WaitFlushIdle()`；`LCD_SetScan()`/`LCD_SetLayout()` 内部也会先等在途 DMA。
- **超时兜底**：`LCD_WaitFlushIdle()` 带 60 ms 超时，DMA 完成中断丢失时强制 `HAL_SPI_Abort()` 收尾，防调用方永久卡死。
- **完成回调**：`LCD_SetFlushDoneCallback()` 在 TxCplt 收尾后触发（当前 UI 走"拷完即放行"，未注册此回调）。

## 3. APP 层用法

- 摄像头路径：Camera 任务持权 → `LCD_CropToBuffer()` 裁切+叠加 → `LCD_FlushBuffer(CAMERA)`（整帧发原生窗口），见 [摄像头](摄像头.md)。竖屏布局下裁切返回 false，推屏分支直接跳过。
- UI 路径：LVGL `flush_cb` 持权局部推屏（PARTIAL 模式，前半区绘制/后半区发送），显示分辨率取 `LCD_GetLogicalWidth()/Height()`，见 [LVGL界面](LVGL界面.md)。
- 交接：进摄像头页 UI 释放所有权，退出时 UI 收回并强制整帧重绘（缓冲里残留摄像头画面）。
- 运行期切换横竖屏：`LCD_SetLayout()` 之后须同步 `lv_display_set_resolution()`（否则 LVGL 脏区超出逻辑宽高，`LCD_FlushRect()` 静默丢块——现在会体现在 `LCD_GetFlushFailCount()` 上），并注意视觉叠加层按横屏定义（`LCD_CROP_OFFSET` / `LCD_SHOW_*`；`Vision_DrawOverlay()` 开头已显式拦截非横屏布局）。

## 4. 踩坑记录

- **MV=1 硬件横屏 → 对角斜纹**：面板恒按物理行扫描，MV=1 后 DMA 外层却沿物理列推进，撕裂线呈斜线。解法是恒定 MV=0，转置交给缓冲区写入布局（见 §2）。
- **面板刷新率（0xC6 / FRCTRL2）应与整帧 DMA 耗时匹配，而不是越低越好**：
  手册公式 `Frame rate = 10MHz / ((320 + FPA + BPA) × (250 + RTNA × 16))`，本工程 FPA=BPA=0x0C（分母首项 344）。
  整帧 DMA 固定 `Tw = 67200×16 ÷ 60 Mbit/s = 17.92 ms`（SCK = D2PCLK1 120 MHz ÷ 2），摄像头 30 fps 推屏间隔 33.3 ms，与面板相位持续漂移。
  无 TE 时水平缝出现概率只取决于 `|Tw − Tp|`：`Tw<Tp` 时为 `(Tp−Tw)/Tp`，`Tw>Tp` 时为 `2(Tw−Tp)/Tp`，**都在 Tw≈Tp 取最小**。
  逐帧仿真撕裂帧占比：0x0F(59.3Hz) 3.2% / 0x10 1.7% / **0x11(55.7Hz) 0.3%** / 0x12 1.9% / 0x13 2.8% / 0x14 4.7% / 0x15(49.6Hz) 6.6% / 0x18 11.9%。
  结论：现状 `0x0F` → `0x11`；**降到 50 Hz（0x15）反而比 60 Hz 差一倍**，不是越慢越好。宏 `LCD_FRCTRL2_RTNA` 一处可改。
- 早期注释「0x08 面板不显示 / 0x1E 被钳位」与手册不符（0x08 实为 76.9 Hz，0x1E 实为 39.8 Hz，均合法），不作为本屏不可调帧率的依据。
- 无 TE 撕裂同步脚：原理图确认 LCD1 只有 SCK/MOSI/CS/DC/BL，TE 未引出；仅靠匹配刷新率只能把水平缝压到约 0.3% 的帧，**彻底消除需飞线引出 TE 并用它触发推屏**。
- SPI 往返开销大——批量像素必须走 DMA，命令/参数才用阻塞发送。
- 超过 65535 像素不分会段直接发 → HAL 静默截断 NDTR，画面缺半帧。
