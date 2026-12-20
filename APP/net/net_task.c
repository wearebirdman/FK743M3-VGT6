#include "net_task.h"

#include "cmsis_os2.h"
#include "FreeRTOS.h"
#include "task.h"

#include "cam_dcmi.h"
#include "usart.h"

#include "lwip/err.h"
#include "lwip/ip_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"
#include "lwip/udp.h"

#include <string.h>

/* ========== 任务参数 ========== */
#define NET_TASK_STACK         (512U * 4U)      /* 2 KB：只做切片拷贝与 UDP 发送 */
#define NET_PRINT_PERIOD       20U              /* 每 20 帧打印一次统计（20fps 下约 1s） */

/* ========== 帧头（20 字节，小端，PC 端按同样布局解析） ========== */
typedef struct __attribute__((packed))
{
    uint32_t magic;        /* NET_PKT_MAGIC */
    uint32_t frame_id;     /* 采集帧计数 */
    uint16_t pkt_idx;      /* 包序号，从 0 开始 */
    uint16_t pkt_total;    /* 本帧总包数 */
    uint16_t payload_len;  /* 本包图像载荷字节数 */
    uint16_t width;        /* 帧宽 */
    uint16_t height;       /* 帧高 */
    uint16_t format;       /* NET_FORMAT_RGB565 */
} NetPktHeader_t;

_Static_assert(sizeof(NetPktHeader_t) == NET_PKT_HEADER_SIZE, "NetPktHeader_t size mismatch");

/* ========== 模块内状态 ========== */
static osThreadId_t   s_NetTaskHandle;
static struct udp_pcb *s_UdpPcb;
static ip_addr_t      s_DestIp;

static const uint8_t *s_PendingFrame;           /* 待发送帧首地址，始终保存最新一帧 */
static uint32_t       s_PendingFrameNo;

static uint32_t s_StatSentFrames;               /* 完整发完的帧数 */
static uint32_t s_StatAbortedFrames;            /* 中途放弃的帧数（缓冲被覆盖/内存不足/链路断开） */
static uint32_t s_StatFailedPkts;               /* 分配或发送失败的包数 */

static void Net_Tx(void *argument);
static void Net_SendFrame(const uint8_t *frame, uint32_t frame_no);

/* ========== 对外接口 ========== */

/* 创建发送任务，需在 osKernelStart 之前调用（main.c USER CODE 2） */
void Net_Init(void)
{
    const osThreadAttr_t attr = {
        .name       = "Net_Tx",
        .stack_size = NET_TASK_STACK,
        .priority   = osPriorityBelowNormal,    /* 低于采集与视觉，避免抢帧 */
    };

    s_NetTaskHandle = osThreadNew(Net_Tx, NULL, &attr);
}

/* 采集任务每帧调用：只记录最新帧指针并唤醒发送任务，不做任何拷贝 */
void Net_PushFrame(const uint8_t *frame, uint32_t frame_no)
{
    if (s_NetTaskHandle == NULL)
    {
        return;
    }

    taskENTER_CRITICAL();
    s_PendingFrame   = frame;
    s_PendingFrameNo = frame_no;
    taskEXIT_CRITICAL();

    /* 通知为计数型，发送任务忙时多次通知会合并，自动只处理最新帧 */
    xTaskNotifyGive((TaskHandle_t)s_NetTaskHandle);
}

/* ========== 内部实现 ========== */

/* 把整帧按 NET_PKT_PAYLOAD_MAX 切片，逐包加帧头后 UDP 发送 */
static void Net_SendFrame(const uint8_t *frame, uint32_t frame_no)
{
    const uint32_t frame_bytes = CAM_FRAME_BYTES;
    const uint16_t pkt_total   = (uint16_t)((frame_bytes + NET_PKT_PAYLOAD_MAX - 1U) / NET_PKT_PAYLOAD_MAX);
    uint32_t offset  = 0U;
    uint16_t pkt_idx = 0U;
    uint8_t  aborted = 0U;

    while (pkt_idx < pkt_total)
    {
        uint32_t remain      = frame_bytes - offset;
        uint16_t payload_len = (remain > NET_PKT_PAYLOAD_MAX) ? NET_PKT_PAYLOAD_MAX : (uint16_t)remain;
        NetPktHeader_t hdr;
        struct pbuf   *p;
        err_t          err;

        /* 帧缓冲只在下一帧完成前有效：一旦采集又完成一帧，DMA 会回写本块 */
        if (Cam_GetFrameCount() != frame_no)
        {
            aborted = 1U;
            break;
        }

        /* 链路未就绪时不发，避免空转占用 CPU 与 LwIP 堆 */
        if (!netif_is_link_up(netif_default))
        {
            aborted = 1U;
            break;
        }

        p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)(NET_PKT_HEADER_SIZE + payload_len), PBUF_RAM);
        if (p == NULL)
        {
            s_StatFailedPkts++;
            aborted = 1U;
            break;
        }

        hdr.magic       = NET_PKT_MAGIC;
        hdr.frame_id    = frame_no;
        hdr.pkt_idx     = pkt_idx;
        hdr.pkt_total   = pkt_total;
        hdr.payload_len = payload_len;
        hdr.width       = CAM_OUT_WIDTH;
        hdr.height      = CAM_OUT_HEIGHT;
        hdr.format      = NET_FORMAT_RGB565;

        memcpy(p->payload, &hdr, sizeof(hdr));
        memcpy((uint8_t *)p->payload + sizeof(hdr), frame + offset, payload_len);

        /* raw API 需在 tcpip 核心锁保护下调用（LWIP_TCPIP_CORE_LOCKING 默认开启） */
        LOCK_TCPIP_CORE();
        err = udp_sendto(s_UdpPcb, p, &s_DestIp, NET_PC_PORT);
        UNLOCK_TCPIP_CORE();

        /* 驱动层持有引用，DMA 发送完成后由 TxFreeCallback 释放，这里只释放本次分配 */
        pbuf_free(p);

        if (err != ERR_OK)
        {
            s_StatFailedPkts++;
            aborted = 1U;
            break;
        }

        offset += payload_len;
        pkt_idx++;
    }

    if (aborted != 0U)
    {
        s_StatAbortedFrames++;
    }
    else
    {
        s_StatSentFrames++;
    }
}

/* 发送任务：等待帧就绪通知 → 取最新帧 → 分片发送 */
static void Net_Tx(void *argument)
{
    (void)argument;

    /* LwIP 由 defaultTask 内的 MX_LWIP_Init 初始化，早于它调用 raw API 会用到未创建的 core 锁 */
    while (netif_default == NULL)
    {
        osDelay(10);
    }

    IP_ADDR4(&s_DestIp, NET_PC_IP_A, NET_PC_IP_B, NET_PC_IP_C, NET_PC_IP_D);

    s_UdpPcb = udp_new();
    if (s_UdpPcb == NULL)
    {
        Uart_Printf("[Net] udp_new fail\r\n");
        for (;;)
        {
            osDelay(1000);
        }
    }

    Uart_Printf("[Net] UDP -> %u.%u.%u.%u:%u, %u B/pkt, %u pkts/frame\r\n",
                NET_PC_IP_A, NET_PC_IP_B, NET_PC_IP_C, NET_PC_IP_D, NET_PC_PORT,
                NET_PKT_PAYLOAD_MAX,
                (CAM_FRAME_BYTES + NET_PKT_PAYLOAD_MAX - 1U) / NET_PKT_PAYLOAD_MAX);

    for (;;)
    {
        const uint8_t *frame;
        uint32_t       frame_no;

        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        taskENTER_CRITICAL();
        frame          = s_PendingFrame;
        frame_no       = s_PendingFrameNo;
        s_PendingFrame = NULL;
        taskEXIT_CRITICAL();

        if (frame == NULL)
        {
            continue;
        }

        Net_SendFrame(frame, frame_no);

        if (((s_StatSentFrames + s_StatAbortedFrames) % NET_PRINT_PERIOD) == 0U)
        {
            Uart_Printf("[Net] sent=%u aborted=%u pktfail=%u\r\n",
                        s_StatSentFrames, s_StatAbortedFrames, s_StatFailedPkts);
        }
    }
}
