# 模块 · 外拓 Flash 与字库

> [索引](../README.md)　|　W25Q64（8 MB，QSPI）：资源分区 + UDP 烧录 + 内存映射直读中文字库

## 1. MCU 底层

- QUADSPI：SCK ≈ 120 MHz（240/2），**`ClockPrescaler=1`、`FlashSize=22`、`SampleShifting=HALFCYCLE` 三参数为硬性要求**，禁止 CubeMX 默认占位值；引脚 PB2=CLK、PB6=NCS、PD11/PD12/PE2/PD13=IO0~3。
- 内存映射基址 `0x90000000`，MPU Region1 必须 8MB / 非缓存 / 允许取指 / **显式 `FULL_ACCESS`**（CubeMX 会省略等于默认值的字段，漏配即访问硬故障）。

## 2. QSPI 驱动（[w25qxx.c](file:///d:/.wm/MCU/STM32H7xx/FK743M3-VGT6/BSP/qspi/w25qxx.c)）

接口与 SPI 版 W25Qxx 对齐、跨型号通用：读 / 自动跨 256B 页拆分的写 / 扇区块擦 / 掉电唤醒 / 内存映射进出。忙等用 QSPI 硬件自动轮询；写使能后回读 WEL、写擦前查写保护位；出错统一 `RecoverBus`（ABORT，锁死时 DeInit/Init 兜底）；静态互斥锁保护，调度器未运行直接放行。**映射态/掉电态下写擦与间接读返回状态错误**——修改类操作必须先退出映射模式。

## 3. 分区表与 manifest（代码与 PC 脚本三方一致，均 64K 对齐）

| 分区 | 偏移 | 大小 |
|---|---|---|
| manifest | 0x000000 | 4 KB |
| font16 | 0x010000 | 1 MB |
| font24 | 0x110000 | 2 MB |
| af_fw | 0x310000 | 32 KB |
| user | 0x400000 | 4 MB |

无文件系统：manifest 存首扇区，记录资源 id/偏移/大小/CRC32，带自身 CRC，坏则视为空表重建。

## 4. 烧录通道（[flash_res.c](file:///d:/.wm/MCU/STM32H7xx/FK743M3-VGT6/APP/flashres/flash_res.c)）

UDP 5001 停等 ARQ（传输层细节见 [以太网UDP应用](以太网UDP应用.md)）：每包 20 B 头（magic `FWUP`、type、res_id、seq=字节偏移、载荷 CRC16-CCITT）+ ≤1400 B；ACK 0 成功/1 重发/2 作废。BEGIN 阶段擦除（块擦约 0.15 s/块，每 16 扇区当量 `osDelay(1)` 让出 CPU）；END 比对整文件 CRC32（同 zlib）后**整区回读再算一遍**，双通过才写 manifest。烧录期间与字库读取协调：`FlashRes_Start` 先 `ResFont_Release()` 退出映射，`Stop` 末尾 `ResFont_Acquire()` 恢复；font 分区重写后 `MarkDirty`，Acquire 时重解析，**无需重启即生效**。中途退出页面会话作废（擦写与映射互斥），建议烧完再离开。

## 5. 外拓字库读取端（[res_font.c](file:///d:/.wm/MCU/STM32H7xx/FK743M3-VGT6/APP/flashres/res_font.c)）

把 `lv_font_conv --format bin --no-compress` 生成的全量字库（约 4000 汉字）直接注册为 LVGL 字体：

- **零拷贝**：字形描述（adv_w/ofs/box）、位图位序、cmap 列表解析进 D2 `.font_ram`（两字号约 135 KB）；位图不搬运，映射模式下按位直读。
- **bin 格式关键点**：表序列 head/cmap/loca/glyf（每表 4B 长度+4B 标签，长度含表头）；`tables_count` 不含 head（无 kern=3）；**位图行按位紧排（box_w×4 bit 不补字节）**，与内部 fmt_txt 库的字节行距不同——`get_glyph_bitmap` 用双字节滑窗按位抽取、行距 `w*4` bit，4bpp→A8 直接展开进 LVGL draw_buf。
- 映射区读数逐字节组装（不保证对齐且不可缓存）。
- 烧录期间 `s_Enabled=0`，`get_glyph_dsc` 返回 false → LVGL fallback 链自动切内部字库。
- 约束：必须 `--no-compress`；字形 ≤4200、cmap 子表 ≤16，超限回退内部库。

## 6. 未接线的预留能力

AF 固件等资源目前只"写入 + manifest 登记"，读取方待按 manifest 加载；`W25Qxx_PowerDown/WakeUp/MemRead` 暂无调用者。
