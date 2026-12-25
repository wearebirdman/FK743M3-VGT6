# 模块 · 以太网 UDP 应用

> [索引](../README.md)　|　协议栈本身见 [05-LwIP](../05-LwIP.md)；这里讲两个 raw API 应用通道

## 1. 帧传输通道（[net_task.c](file:///d:/.wm/MCU/STM32H7xx/FK743M3-VGT6/APP/net/net_task.c)）

把原始 RGB565 帧分片 UDP 发往 PC `192.168.1.2:5000`：

- **帧协议**：每包 = 20 B 帧头（magic `FIMG`、帧号、包序号、总包数、载荷长度、宽、高、格式，`_Static_assert` 校验）+ ≤1452 B 载荷；一帧 106 包。
- **任务模型**：`Net_Tx`（BelowNormal，栈 2 KB），Camera 每帧 `Net_PushFrame()` 只记帧指针+帧号，任务通知计数型合并（发送忙只处理最新帧）。
- **防撕裂**：不占独立缓冲，直接读 `s_FrameBuf`；逐包发送前比对 `Cam_GetFrameCount()`，采集一旦完成新帧（DMA 将回写该块）立即放弃本帧。安全窗口 = 下一帧完成前（约 50 ms），实测 106 包始终发得完（`aborted=0`）。
- **线程安全**：`udp_sendto` 在 `LOCK_TCPIP_CORE()` 下调用；启动先等 `netif_default` 链路 up。
- 每包 `pbuf_alloc(PBUF_RAM)` + memcpy，pbuf 来自 16 KB LwIP 堆，实测 20 fps `pktfail=0`。
- PC 端：[tools/net_viewer.py](file:///d:/.wm/MCU/STM32H7xx/FK743M3-VGT6/tools/net_viewer.py)（numpy + opencv-python）按帧头重组显示；帧头布局必须与 `net_task.h` 一致。

## 2. 资源烧录通道（[flash_res.c](file:///d:/.wm/MCU/STM32H7xx/FK743M3-VGT6/APP/flashres/flash_res.c)）

UDP 端口 5001 接收 PC 资源文件写入外拓 QSPI Flash——协议、分区表、与字库的协调详见 [外拓Flash与字库](外拓Flash与字库.md)。本通道只在「资源烧录」页开启（进入 `FlashRes_Start()` 绑端口，退出解绑），与摄像头运行互斥。

PC 端：[tools/flash_send.py](file:///d:/.wm/MCU/STM32H7xx/FK743M3-VGT6/tools/flash_send.py)（纯标准库），`python flash_send.py <文件> <res_id> [--host 192.168.1.100]`。

## 3. 注意

- 两条通道都用 LwIP raw API，**禁止在 ISR 里调**；跨线程必须持 TCPIP core 锁。
- 帧率/分辨率上调前，先重估发送安全窗口与 LwIP 堆水位。
