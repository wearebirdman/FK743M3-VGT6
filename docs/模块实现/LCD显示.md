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

- **初始化**：SPI 发命令序列（8 位），默认横屏 280×240，与摄像头帧逐行同序，整帧直推无需旋转。
- **分段 DMA**：HAL NDTR 只有 16 位（≤65535），一帧 67200 像素分两段各 33600 发送；段间 CS 保持低、DC 保持高，`HAL_SPI_TxCpltCallback` 续发，整帧完才拉高 CS。
- **8/16 位动态切换**：像素阶段 `SPI_DATASIZE_16BIT` 重配 `HAL_SPI_Init`，完事切回——8 位外设直接写 16 位半字会字节错位。
- **推屏前** `SCB_CleanDCache_by_Addr(134400)`，否则 DMA 发的是 cache 里的旧数据。
- **裁切** `LCD_CropToBuffer()`：320 源宽居中取 280 列（X 偏移 20），逐行 memcpy。
- **所有权仲裁**：`LcdOwner_t{NONE, UI, CAMERA}`，只有持有者能 `LCD_FlushBuffer()`；Acquire/Release 前都 `LCD_WaitFlushIdle()`。
- **超时兜底**：`LCD_WaitFlushIdle()` 带 60 ms 超时，DMA 完成中断丢失时强制 `HAL_SPI_Abort()` 收尾，防调用方永久卡死。
- **完成回调**：`LCD_SetFlushDoneCallback()` 在 TxCplt 收尾后触发，供 LVGL `flush_ready`。

## 3. APP 层用法

- 摄像头路径：Camera 任务持权 → 裁切+叠加 → `LCD_FlushBuffer(CAMERA)`，见 [摄像头](摄像头.md)。
- UI 路径：LVGL `flush_cb` 持权整帧推屏，见 [LVGL界面](LVGL界面.md)。
- 交接：进摄像头页 UI 释放所有权，退出时 UI 收回并强制整帧重绘（缓冲里残留摄像头画面）。

## 4. 踩坑记录

- 无 TE 撕裂同步脚：一帧约 18 ms（60 Mbit/s），超面板刷新周期，摄像头画面有固有撕裂带，属已知限制。
- SPI 往返开销大——批量像素必须走 DMA，命令/参数才用阻塞发送。
- 超过 65535 像素不分会段直接发 → HAL 静默截断 NDTR，画面缺半帧。
