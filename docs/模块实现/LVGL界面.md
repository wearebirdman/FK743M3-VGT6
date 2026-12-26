# 模块 · LVGL 界面

> [索引](../README.md)　|　LVGL v9.2.2 精简版（`Middlewares/Third_Party/lvgl`），280×240，串口按键输入

## 1. 移植层（[ui_task.c](file:///d:/.wm/MCU/STM32H7xx/FK743M3-VGT6/APP/ui/ui_task.c)）

- **配置**：`lv_conf.h` 放在 lvgl 目录内（靠 `__has_include` 命中），EIDE 包含路径需含该目录；`LV_USE_FONT_COMPRESSED=1`（内部 RLE 字库必需）；断言 `LV_USE_ASSERT_NULL/MALLOC=1`、`LV_USE_LOG=0`——触发后静默 `while(1)`，界面卡死先怀疑断言。
- **显示**：`lv_display_create(LCD_GetLogicalWidth(), LCD_GetLogicalHeight())`（当前写入布局为横屏 280×240）+ **PARTIAL** 渲染模式，绘制缓冲用 `LCD_GetShowBuffer()` 前半区（67200 B / 33600 像素）；`flush_cb`：`LCD_WaitFlushIdle` → `LCD_FlushRect(UI)` → **拷完即 `lv_display_flush_ready()`**（数据已按当前布局映射拷入缓冲后半区，LVGL 可并行渲染下一条带；下次进回调先等上次 DMA 发完）。LVGL 按 `get_max_row()` 自动把整屏脏区切成 2 条 280×120 条带。
- **横竖屏**：由 BSP 的写入布局决定（`LCD_SetLayout()`），切布局后须同步 `lv_display_set_resolution()`；摄像头页在竖屏布局下不成立（320×240 源帧高度不足）。
- **输入**：`LV_INDEV_TYPE_KEYPAD` + 焦点组；读回调每次"按下"后补一次"松开"（LVGL 只在跳变派发）。键值来自串口命令，经 8 项环形缓冲（临界区）传递。
- **与摄像头互斥**：显示所有权不在 UI 时**完全不跑 `lv_timer_handler()`**，避免抢缓冲撕裂。
- **推屏失败可见化**：`flush_cb` 无论成败都放行 `flush_ready`，丢块本身是静默的；UI 任务每 5 s 读 `LCD_GetFlushFailCount()`，**只在计数变化时**打印 `[UI] lcd flush fail count=N`（典型诱因：切了 `LCD_SetLayout()` 却没同步 `lv_display_set_resolution()`）。
- 任务：10 ms 周期、栈 6 KB、Normal。

## 2. 页面层（[ui_pages.c](file:///d:/.wm/MCU/STM32H7xx/FK743M3-VGT6/APP/ui/ui_pages.c)）

主菜单（摄像头/系统信息/关于/资源烧录）+ 各子页。要点：

- 切页 `lv_screen_load()`（**无动画**：动画期间连续推屏会撕出斜纹），焦点组每次清空重加，防按键落到隐藏页；同时 `UI_FlushKeys()` 清空键值环形缓冲与"补松开"状态——摄像头页 STARTING/STOPPING 期间不消费按键，残留的 `up/down/ok` 回到主菜单会被 LVGL 逐个读出，表现为焦点乱跳甚至误进页面。
- 摄像头页交接状态机 `STARTING/RUNNING/STOPPING/ABORT/ERROR`：进入时先 `lv_refr_now()` 把"正在启动…"推上屏，再暂停 LVGL、`LCD_Release(UI)`、`Camera_Start()`；RUNNING 只认 `back`；失败/停止后 UI 收回显示、恢复刷新、回主菜单强制重绘。
- **启动超时**：STARTING 超过 3 s（`Cam_DoStart()` 里有 I2C 重试、初始化表、AF 固件下载，阻塞期间看不到停止请求，串口 `back` 也救不了）→ 主动 `Camera_Stop()` 转 `ABORT`，**等摄像头任务真正退出**（IDLE/ERROR）再 `LCD_Acquire(UI)` 并显示"启动超时"。不能立刻收回显示：摄像头任务可能刚好在这时接管了所有权，UI 会一直推不上屏。
- 资源烧录页：进入 `FlashRes_Start()`、每 200 ms 轮询进度，离开 `FlashRes_Stop()` + 恢复外拓字库，见 [外拓Flash与字库](外拓Flash与字库.md)。

命令入口在 [ui_cmd.c](file:///d:/.wm/MCU/STM32H7xx/FK743M3-VGT6/APP/ui/ui_cmd.c)：覆盖弱回调 `Uart_OnLine()`，把 `up/down/left/right/ok/back/help` 转键值；摄像头非 IDLE 时 `back` **直接 `Camera_Stop()`**，不经 UI 状态机，保证任何情况都能退出。

## 3. 字库

- **内部保底**：[tools/gen_font.ps1](file:///d:/.wm/MCU/STM32H7xx/FK743M3-VGT6/tools/gen_font.ps1)（`npx lv_font_conv` + simhei）扫描 `APP/ui` 字符串生成，仅收录实际用到的 82 字，RLE 压缩。**改界面文字必须重跑**，否则新汉字是方块。
- **外拓全量**：`res_font` 从 QSPI Flash 映射直读约 4000 字（16/24 px），主题/标题字体优先取 `ResFont_Get()`，NULL 自动回退内部库。细节见 [外拓Flash与字库](外拓Flash与字库.md)。
- 英文字库 LVGL 自带 Montserrat 多字号（默认开 14px），改 `lv_conf.h` 宏即可。

## 4. 构建注意

EIDE `excludeList` 排除了 `lv_blend_helium.S`/`lv_blend_neon.S`（无条件 include C 头导致汇编报错；本工程 `LV_USE_DRAW_SW_ASM=NONE` 用不到）。LVGL 目录下 50 个 `.cpp` 可正常编为空单元，无需排除。
