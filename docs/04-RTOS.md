# 04 RTOS

> [索引](README.md)　|　FreeRTOS V10.6.2 + CMSIS-RTOS v2，heap_4（堆 40 KB 在 DTCM）

## 1. 任务清单（按优先级降序）

| 任务 | 入口 | 栈 B | 优先级 | 创建处 | 职责 |
|---|---|---|---|---|---|
| `EthIf` | `ethernetif_input` | 350 | Realtime | ethernetif.c | ETH 收包入栈 |
| `Vision_Proc` | `Vision_Proc` | 1536 | AboveNormal | vision_task.c | 连通域识别 |
| `Camera_Proc` | `Camera_Proc` | 1024 | Normal | camera_task.c | 采集调度/推屏 |
| `UI` | `UI_Proc` | 6144 | Normal | ui_task.c | LVGL 10 ms 循环 |
| `defaultTask` | `StartDefaultTask` | 2048 | Normal | freertos.c | 初始化 LwIP |
| `tcpip_thread` | — | 2048 | 24 | LwIP | 协议栈核心 |
| `Uart_Proc_Task` | `Uart_Proc` | 2048 | BelowNormal | freertos.c | 串口行处理 |
| `Net_Tx` | `Net_Tx` | 2048 | BelowNormal | net_task.c | UDP 帧发送 |
| `FlashRes` | `FlashRes_Task` | 2048 | BelowNormal | flash_res.c | 资源烧录 |
| `EthLink` | `ethernet_link_thread` | 1024 | BelowNormal | lwip.c | 链路 100 ms 轮询 |
| `Led_Disp_Task` | `Led_Disp` | 512 | Low | freertos.c | 1 Hz 心跳 |

> **Vision 必须高于 Camera**：推屏耗时接近帧周期，低优先级会让识别任务饿死、绿框固定不动。

## 2. 同步对象

- **任务通知**（主力）：ISR→Camera（帧完成）；Camera→Vision、Camera→Net_Tx（计数型，忙时合并只处理最新帧）；tcpip→FlashRes（收包）。
- **信号量**：串口 RX 就绪；LwIP `RxPktSemaphore`/`TxPktSemaphore`。
- **互斥锁**：串口打印整行原子；QSPI 总线（静态、优先级继承）。
- **临界区**：视觉结果读写、UI 键值环形缓冲、摄像头启停标志。
- **队列**：未使用。

## 3. 配置注意

- `configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY = 5`，外设中断统一配 5。
- `configENABLE_FPU 0` 与工具链 hard-float 库并存，未进一步确认，浮点相关改动前先实测。
- `configENABLE_MPU 0`（FreeRTOS 自身 MPU 特性未开，MPU 由 main 手工配置，见 [03-内存布局](03-内存布局.md)）。
