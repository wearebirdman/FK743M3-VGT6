#ifndef __NET_TASK_H__
#define __NET_TASK_H__

#include <stdint.h>

/* ========== PC 端接收地址 ========== */
#define NET_PC_IP_A             192U
#define NET_PC_IP_B             168U
#define NET_PC_IP_C             1U
#define NET_PC_IP_D             2U
#define NET_PC_PORT             5000U

/* ========== 分片协议 ========== */
/* 每包 = 20 字节帧头 + 图像载荷；载荷上限 1452 字节
 * （1500 MTU 扣除 IP 20 + UDP 8 + 帧头 20，且保持偶数对齐 RGB565 半字） */
#define NET_PKT_MAGIC           0x474D4946UL    /* "FIMG" */
#define NET_PKT_HEADER_SIZE     20U
#define NET_PKT_PAYLOAD_MAX     1452U
#define NET_FORMAT_RGB565       0U

/* 创建发送任务，需在 osKernelStart 之前调用（main.c USER CODE 2） */
void Net_Init(void);

/* 采集任务每帧调用：只记录最新帧指针并唤醒发送任务，发送跟不上时自动丢弃旧帧 */
void Net_PushFrame(const uint8_t *frame, uint32_t frame_no);

#endif /* __NET_TASK_H__ */
