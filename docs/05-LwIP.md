# 05 LwIP

> [索引](README.md)　|　LwIP 2.2.1（Cube 版）+ STM32 ETH 外设 DMA

## 1. 关键配置（[lwipopts.h](file:///d:/.wm/MCU/STM32H7xx/FK743M3-VGT6/LWIP/Target/lwipopts.h)）

| 项 | 值 |
|---|---|
| IP | 静态 192.168.1.100/24，网关 192.168.1.1，DHCP 关 |
| `MEM_SIZE` / `LWIP_RAM_HEAP_POINTER` | 16 KB / 0x30008000（D2，UDP pbuf 来源） |
| RX_POOL | 12 × 1536 B，零拷贝 |
| `LWIP_TCPIP_CORE_LOCKING` | 1，跨线程 raw API 用 `LOCK_TCPIP_CORE()` |
| 校验和 | 硬件（GEN/CHECK 全关） |
| 链路回调 | `LWIP_NETIF_LINK_CALLBACK 1`，EthLink 线程轮询 |
| tcpip 线程 | 栈 2048、优先级 24、邮箱 6 |

## 2. 实现要点

- 初始化：`MX_LWIP_Init()`（defaultTask 内）→ `tcpip_init` → 静态 IP → `netif_add` → up。
- [ethernetif.c](file:///d:/.wm/MCU/STM32H7xx/FK743M3-VGT6/LWIP/Target/ethernetif.c)：`low_level_init` 里 `HAL_ETH_Init` + Rx Pool + LAN8742 配置 + `HAL_ETH_Start_IT`；收发零拷贝——Rx 缓冲直接给 ETH DMA，Tx 缓冲来自 LwIP 堆，收包回调中 `SCB_InvalidateDCache_by_Addr`。
- 内存：描述符与 Rx Pool 放 `.lwip_sec`（D2 SRAM，ETH DMA 域内直达），MPU Region2 非缓存 + Region3 Shared Device，免逐包 cache 维护。16 KB 堆实测稳定承载 20 fps 原始帧，无需加大。

## 3. 内存占用与布局

### 3.1 D2 SRAM 布局（[.ld .lwip_sec](file:///d:/.wm/MCU/STM32H7xx/FK743M3-VGT6/FK743M3-VGT6.ld) 硬定位）

| 地址 | 内容 | 大小 | 说明 |
|---|---|---|---|
| 0x30000000 | Rx 描述符表 | 96 B | 4×24 B，MPU Region3 Shared Device |
| 0x30000080 | Tx 描述符表 | 96 B | 4×24 B |
| 0x30000100 | RX_POOL | ~18.8 KB | 12 × sizeof(RxBuff_t)≈1568 B，MPU Region2 非缓存 |
| 0x30008000 | LwIP mem 堆 | 16 KB | `MEM_SIZE`，非链接器管理 |
| 0x30010000 | LVGL 堆 | 64 KB | 非 LwIP，布局已避让 |

D2 小计：LwIP 直接占用 ≈ 35 KB（占 288 KB 的 12%）。

D2 之外：`.bss`（AXI SRAM）中的 memp 静态池约 10~15 KB——`PBUF_POOL`（默认 16×~552 B≈9 KB）、PCB 池、`TCP_SEG`、`TCPIP_MSG` 等，均未在 lwipopts.h 覆盖、走 opt.h 默认值；另有 FreeRTOS 线程栈（tcpip 2 KB 等）。

### 3.2 关键参数依据

- `ETH_RX_BUFFER_SIZE 1536`：单个 Rx 缓冲净大小，只需容纳最大以太网帧（1518/1522 B，GUI 默认 1524 为下限）；取 1536 是为 32 B cache line 对齐，保证相邻缓冲不共享 cache line（`RxBuff_t` 已按 32 对齐）。收包吞吐由池深度 `ETH_RX_BUFFER_CNT 12` 决定，与此参数无关。
- `MEM_SIZE 16384`：`mem_malloc` 堆，承载所有 `PBUF_RAM`（发送侧拷贝缓冲）。UDP 1472 B 载荷 + pbuf 头 + 协议头预留 ≈ 1.55 KB/包，16 KB ≈ 10 包在途，20 fps 实测稳定。
- `LWIP_RAM_HEAP_POINTER 0x30008000`：CubeMX 默认 0x30004000 会被 RX_POOL（占到 ~0x30004B00）压住，必须后移避让。

### 3.3 收发路径的内存分工

- **收**：不走 mem 堆。零拷贝——DMA 直写 RX_POOL，pbuf 仅是套在缓冲头上的壳；容量 = 12 包。
- **发**：走 mem 堆。每包拷贝进 PBUF_RAM 再交 DMA；容量 ≈ 10 包。
- 两条路径缓冲均在 D2 SRAM（ETH DMA 直达域内），整段非缓存 MPU，免逐包 cache clean/invalidate。

## 4. 已知问题

- `heth.Init.MACAddr` 指向 `low_level_init` 局部数组，函数返回后悬空；当前只在 `HAL_ETH_Init` 用到，若将来重初始化 ETH 会读脏数据。
- `EthIf` 栈 350 B 为 CubeMX 默认值，收包路径加逻辑前需复核。
- 若改用 TCP，需重新评估 `TCP_SND_BUF`（仍是默认 2×MSS）与堆大小。

上层应用（UDP 帧传输、资源烧录）见 [以太网UDP应用](06-模块实现/以太网UDP应用.md)。
