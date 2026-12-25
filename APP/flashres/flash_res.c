#include "flash_res.h"
#include "res_font.h"

#include "cmsis_os2.h"
#include "FreeRTOS.h"
#include "task.h"

#include "usart.h"
#include "w25qxx.h"

#include "lwip/err.h"
#include "lwip/ip_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"
#include "lwip/udp.h"

#include <stdbool.h>
#include <string.h>

/* ========== 任务参数 ========== */
#define FR_TASK_STACK     (512U * 4U)     /* 2 KB：QSPI 写 + LwIP 发送 + 少量栈上解析 */

/* 会话状态 */
typedef enum {
    FR_SES_IDLE = 0,
    FR_SES_RECV,
} FrSession_t;

/* ========== 分区表（固定布局，与 PC 脚本一致） ========== */
#define FR_MANIFEST_ADDR  0x000000U       /* 扇区 0：清单 */
#define FR_MANIFEST_SIZE  W25QXX_SECTOR_SIZE

typedef struct {
    uint16_t res_id;
    uint32_t addr;
    uint32_t max_size;
    const char *name;
} FrPart_t;

/* 分区布局（8 MB W25Q64，与 tools/flash_send.py 的 res_id 对应）：
 *   0x000000 manifest(4K) | 0x010000 font16(1M) | 0x110000 font24(2M)
 *   0x310000 af_fw(32K)   | 0x400000 user(4M)
 * 全量字库为不压缩 bin（res_font 直接按位抽取），16px 约 550 KB、24px 约 1.3 MB */
static const FrPart_t s_Parts[] = {
    { FR_RES_FONT_16, 0x010000U, 0x00100000U, "font16" },  /* 1 MB */
    { FR_RES_FONT_24, 0x110000U, 0x00200000U, "font24" },  /* 2 MB */
    { FR_RES_AF_FW,   0x310000U, 0x00008000U, "af_fw"  },  /* 32 KB  */
    { FR_RES_USER,    0x400000U, 0x00400000U, "user"   },  /* 4 MB   */
};
#define FR_PART_COUNT   (sizeof(s_Parts) / sizeof(s_Parts[0]))
#define FR_MANIFEST_MAX 8U

/* 清单结构：整表写入扇区 0，crc 覆盖 crc 字段之前的所有字节 */
typedef struct __attribute__((packed)) {
    uint16_t res_id;
    uint16_t flags;
    uint32_t offset;
    uint32_t size;
    uint32_t crc32;
} FrEntry_t;

typedef struct __attribute__((packed)) {
    uint32_t magic;                     /* FR_MANIFEST_MAGIC */
    uint32_t version;
    uint16_t count;
    uint16_t reserved;
    FrEntry_t entries[FR_MANIFEST_MAX];
    uint32_t crc;
} FrManifest_t;

#define FR_MANIFEST_MAGIC 0x53525746UL  /* "FWRS" */
#define FR_MANIFEST_VER   1U

_Static_assert(sizeof(FrManifest_t) <= FR_MANIFEST_SIZE, "manifest too big");

/* ========== 包头（20 B，小端） ========== */
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t type;
    uint16_t res_id;
    uint32_t seq;           /* DATA：块号；END：整文件 CRC32 */
    uint32_t total_size;    /* BEGIN：总字节数；ACK：状态 */
    uint16_t payload_len;
    uint16_t crc16;         /* 载荷 CRC16-CCITT */
} FrPktHeader_t;

_Static_assert(sizeof(FrPktHeader_t) == FR_HDR_SIZE, "FrPktHeader_t size mismatch");

/* ========== 模块状态 ========== */
static osThreadId_t   s_TaskHandle;
static struct udp_pcb *s_Pcb;
static volatile uint8_t s_Active;       /* 烧录页开启标志 */

/* 单槽接收缓冲：tcpip 线程写、烧录任务读；停等协议保证一次只有一包在途 */
static uint8_t  s_RxBuf[FR_PKT_MAX];
static uint16_t s_RxLen;
static ip_addr_t s_RemoteIp;
static uint16_t  s_RemotePort;
static volatile uint8_t s_RxReady;

/* 会话（仅烧录任务读写） */
static FrSession_t      s_Session;
static const FrPart_t  *s_Part;
static uint32_t         s_WriteOffset;
static uint32_t         s_TotalSize;
static uint32_t         s_FileCrc32;

/* UI 状态（烧录任务写、UI 任务读） */
static volatile FrUiState_t s_UiState = FR_UI_IDLE;
static volatile uint32_t    s_UiRecv;
static volatile uint32_t    s_UiTotal;
static volatile FrErr_t     s_UiErr;

static void FlashRes_Task(void *argument);

/* ========== CRC（无查表，省 1 KB Flash；512 KB 全程约几十 ms，可接受） ========== */

static uint16_t Fr_Crc16(const uint8_t *data, uint32_t len)
{
    uint16_t crc = 0xFFFFU;

    for (uint32_t i = 0U; i < len; i++)
    {
        crc ^= (uint16_t)data[i] << 8;
        for (uint8_t b = 0U; b < 8U; b++)
        {
            crc = ((crc & 0x8000U) != 0U) ? (uint16_t)((crc << 1) ^ 0x1021U) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

/* 标准反射 CRC32（与 Python zlib.crc32 一致），支持增量计算 */
static uint32_t Fr_Crc32Update(uint32_t crc, const uint8_t *data, uint32_t len)
{
    crc = ~crc;
    for (uint32_t i = 0U; i < len; i++)
    {
        crc ^= data[i];
        for (uint8_t b = 0U; b < 8U; b++)
        {
            crc = (crc >> 1) ^ (0xEDB88320UL & (uint32_t)(-(int32_t)(crc & 1U)));
        }
    }
    return ~crc;
}

/* ========== 收发辅助 ========== */

/* 回 ACK：total_size 字段携带状态 */
static void Fr_Ack(uint16_t res_id, uint32_t seq, uint32_t status)
{
    FrPktHeader_t hdr;
    struct pbuf  *p;

    if (s_Pcb == NULL)
    {
        return;
    }

    hdr.magic       = FR_PKT_MAGIC;
    hdr.type        = FR_TYPE_ACK;
    hdr.res_id      = res_id;
    hdr.seq         = seq;
    hdr.total_size  = status;
    hdr.payload_len = 0U;
    hdr.crc16       = 0U;

    p = pbuf_alloc(PBUF_TRANSPORT, FR_HDR_SIZE, PBUF_RAM);
    if (p == NULL)
    {
        return;
    }
    memcpy(p->payload, &hdr, FR_HDR_SIZE);

    LOCK_TCPIP_CORE();
    (void)udp_sendto(s_Pcb, p, &s_RemoteIp, s_RemotePort);
    UNLOCK_TCPIP_CORE();

    pbuf_free(p);
}

/* udp_recv 回调（tcpip 线程上下文）：只拷单槽 + 通知，不碰 Flash */
static void Fr_RecvCb(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                      const ip_addr_t *addr, u16_t port)
{
    (void)arg;
    (void)pcb;

    if ((p == NULL) || (s_RxReady != 0U) || (p->tot_len > FR_PKT_MAX))
    {
        pbuf_free(p);   /* 槽忙/超长：丢弃，PC 端超时重发 */
        return;
    }

    s_RxLen = (uint16_t)pbuf_copy_partial(p, s_RxBuf, FR_PKT_MAX, 0U);
    ip_addr_copy(s_RemoteIp, *addr);
    s_RemotePort = port;
    pbuf_free(p);

    s_RxReady = 1U;
    if (s_TaskHandle != NULL)
    {
        (void)xTaskNotifyGive((TaskHandle_t)s_TaskHandle);
    }
}

/* ========== manifest ========== */

static const FrPart_t *Fr_FindPart(uint16_t res_id)
{
    for (uint32_t i = 0U; i < FR_PART_COUNT; i++)
    {
        if (s_Parts[i].res_id == res_id)
        {
            return &s_Parts[i];
        }
    }
    return NULL;
}

/* 更新（或追加）清单条目并整扇区重写；失败返回 false */
static bool Fr_ManifestUpdate(uint16_t res_id, uint32_t size, uint32_t crc32)
{
    FrManifest_t mf;
    uint32_t crc;
    bool found = false;

    if (W25Qxx_Read(FR_MANIFEST_ADDR, (uint8_t *)&mf, sizeof(mf)) != W25QXX_OK)
    {
        return false;
    }
    crc = Fr_Crc32Update(0U, (const uint8_t *)&mf, offsetof(FrManifest_t, crc));
    if ((mf.magic != FR_MANIFEST_MAGIC) || (crc != mf.crc))
    {
        /* 无有效清单：新建 */
        memset(&mf, 0, sizeof(mf));
        mf.magic   = FR_MANIFEST_MAGIC;
        mf.version = FR_MANIFEST_VER;
        mf.count   = 0U;
    }

    for (uint16_t i = 0U; i < mf.count; i++)
    {
        if (mf.entries[i].res_id == res_id)
        {
            mf.entries[i].offset = 0U;   /* 偏移由分区表决定，这里只记大小与校验 */
            mf.entries[i].size   = size;
            mf.entries[i].crc32  = crc32;
            found = true;
            break;
        }
    }
    if (!found)
    {
        if (mf.count >= FR_MANIFEST_MAX)
        {
            return false;
        }
        mf.entries[mf.count].res_id = res_id;
        mf.entries[mf.count].flags  = 0U;
        mf.entries[mf.count].offset = 0U;
        mf.entries[mf.count].size   = size;
        mf.entries[mf.count].crc32  = crc32;
        mf.count++;
    }

    mf.crc = Fr_Crc32Update(0U, (const uint8_t *)&mf, offsetof(FrManifest_t, crc));

    if (W25Qxx_SectorErase(FR_MANIFEST_ADDR) != W25QXX_OK)
    {
        return false;
    }
    return W25Qxx_Write(FR_MANIFEST_ADDR, (const uint8_t *)&mf, sizeof(mf)) == W25QXX_OK;
}

/* ========== 包处理（烧录任务上下文） ========== */

static void Fr_HandleBegin(const FrPktHeader_t *hdr)
{
    const FrPart_t *part;
    uint32_t erase_len;

    if ((s_Session != FR_SES_IDLE) || (hdr->payload_len != 0U))
    {
        Fr_Ack(hdr->res_id, 0U, FR_ACK_ERR);
        return;
    }

    part = Fr_FindPart(hdr->res_id);
    if ((part == NULL) || (hdr->total_size == 0U) || (hdr->total_size > part->max_size))
    {
        Uart_Printf("[Fr] begin bad param (id=%u size=%u)\r\n", hdr->res_id, hdr->total_size);
        Fr_Ack(hdr->res_id, 0U, FR_ACK_ERR);
        s_UiState = FR_UI_FAIL;
        s_UiErr   = FR_ERR_PARAM;
        return;
    }

    s_UiState   = FR_UI_ERASE;
    s_UiTotal   = hdr->total_size;
    s_UiRecv    = 0U;
    erase_len   = (hdr->total_size + W25QXX_SECTOR_SIZE - 1U) & ~(uint32_t)(W25QXX_SECTOR_SIZE - 1U);

    /* 擦除：分区均 64K 对齐，整块走块擦（约 0.15 s/64K，远快于扇区累加），尾数用扇区擦 */
    for (uint32_t off = 0U; off < erase_len; )
    {
        uint32_t step;

        if (((off % W25QXX_BLOCK_SIZE) == 0U) && ((erase_len - off) >= W25QXX_BLOCK_SIZE))
        {
            if (W25Qxx_BlockErase(part->addr + off) != W25QXX_OK)
            {
                s_UiState = FR_UI_FAIL;
                s_UiErr   = FR_ERR_FLASH;
                Fr_Ack(hdr->res_id, 0U, FR_ACK_ERR);
                return;
            }
            step = W25QXX_BLOCK_SIZE;
        }
        else
        {
            if (W25Qxx_SectorErase(part->addr + off) != W25QXX_OK)
            {
                s_UiState = FR_UI_FAIL;
                s_UiErr   = FR_ERR_FLASH;
                Fr_Ack(hdr->res_id, 0U, FR_ACK_ERR);
                return;
            }
            step = W25QXX_SECTOR_SIZE;
        }
        s_UiRecv = off + step;
        off     += step;
        if (((off / W25QXX_SECTOR_SIZE) % 16U) == 0U)
        {
            osDelay(1);
        }
    }

    s_Session     = FR_SES_RECV;
    s_Part        = part;
    s_WriteOffset = 0U;
    s_TotalSize   = hdr->total_size;
    s_FileCrc32   = 0U;

    s_UiState = FR_UI_RECV;
    s_UiRecv  = 0U;
    Uart_Printf("[Fr] begin id=%u size=%u erase ok\r\n", hdr->res_id, hdr->total_size);
    Fr_Ack(hdr->res_id, 0U, FR_ACK_OK);
}

static void Fr_HandleData(const FrPktHeader_t *hdr, const uint8_t *payload)
{
    uint8_t dup;

    if ((s_Session != FR_SES_RECV) ||
        (hdr->payload_len > FR_PAYLOAD_MAX) ||
        (hdr->seq != s_WriteOffset))
    {
        /* 乱序或越界：若正好是上一块的重发（ACK 丢失）则直接回 OK */
        dup = ((s_Session == FR_SES_RECV) && (hdr->payload_len <= s_WriteOffset) &&
               ((s_WriteOffset - hdr->payload_len) == hdr->seq)) ? 1U : 0U;
        if (dup == 0U)
        {
            Uart_Printf("[Fr] data bad seq=%u want=%u\r\n", hdr->seq, s_WriteOffset);
            Fr_Ack(hdr->res_id, hdr->seq, FR_ACK_ERR);
            s_Session = FR_SES_IDLE;
            s_UiState = FR_UI_FAIL;
            s_UiErr   = FR_ERR_PARAM;
            return;
        }
        Fr_Ack(hdr->res_id, hdr->seq, FR_ACK_OK);
        return;
    }

    if (hdr->crc16 != Fr_Crc16(payload, hdr->payload_len))
    {
        Fr_Ack(hdr->res_id, hdr->seq, FR_ACK_RETRY);
        return;
    }
    if ((s_WriteOffset + hdr->payload_len) > s_TotalSize)
    {
        Fr_Ack(hdr->res_id, hdr->seq, FR_ACK_ERR);
        s_Session = FR_SES_IDLE;
        s_UiState = FR_UI_FAIL;
        s_UiErr   = FR_ERR_PARAM;
        return;
    }

    if (W25Qxx_Write(s_Part->addr + s_WriteOffset, payload, hdr->payload_len) != W25QXX_OK)
    {
        Fr_Ack(hdr->res_id, hdr->seq, FR_ACK_ERR);
        s_Session = FR_SES_IDLE;
        s_UiState = FR_UI_FAIL;
        s_UiErr   = FR_ERR_FLASH;
        return;
    }

    s_FileCrc32   = Fr_Crc32Update(s_FileCrc32, payload, hdr->payload_len);
    s_WriteOffset += hdr->payload_len;
    s_UiRecv      = s_WriteOffset;

    Fr_Ack(hdr->res_id, hdr->seq, FR_ACK_OK);
}

/* 从分区首地址回读 total 字节算 CRC32，与接收时增量值比对；每 16 KB 让出一次 CPU */
static bool Fr_ReadbackCheck(void)
{
    uint8_t  rb[256];
    uint32_t crc = 0U;
    uint32_t off = 0U;

    while (off < s_TotalSize)
    {
        uint32_t n = s_TotalSize - off;
        if (n > sizeof(rb))
        {
            n = sizeof(rb);
        }
        if (W25Qxx_Read(s_Part->addr + off, rb, n) != W25QXX_OK)
        {
            return false;
        }
        crc = Fr_Crc32Update(crc, rb, n);
        off += n;
        if ((off % (16U * 1024U)) == 0U)
        {
            osDelay(1);
        }
    }
    return crc == s_FileCrc32;
}

static void Fr_HandleEnd(const FrPktHeader_t *hdr)
{
    if (s_Session != FR_SES_RECV)
    {
        Fr_Ack(hdr->res_id, hdr->seq, FR_ACK_ERR);
        return;
    }

    s_Session = FR_SES_IDLE;

    if ((s_WriteOffset != s_TotalSize) || (hdr->seq != s_FileCrc32))
    {
        Uart_Printf("[Fr] end crc mismatch got=%08X want=%08X recv=%u/%u\r\n",
                    hdr->seq, s_FileCrc32, s_WriteOffset, s_TotalSize);
        s_UiState = FR_UI_FAIL;
        s_UiErr   = FR_ERR_CRC;
        Fr_Ack(hdr->res_id, hdr->seq, FR_ACK_ERR);
        return;
    }

    /* 整区回读校验：证明数据真的写进了外拓 Flash（接收时的 CRC 只证明传输无误） */
    s_UiState = FR_UI_VERIFY;
    if (!Fr_ReadbackCheck())
    {
        s_UiState = FR_UI_FAIL;
        s_UiErr   = FR_ERR_FLASH;
        Fr_Ack(hdr->res_id, hdr->seq, FR_ACK_ERR);
        return;
    }

    if (!Fr_ManifestUpdate(hdr->res_id, s_TotalSize, s_FileCrc32))
    {
        s_UiState = FR_UI_FAIL;
        s_UiErr   = FR_ERR_FLASH;
        Fr_Ack(hdr->res_id, hdr->seq, FR_ACK_ERR);
        return;
    }

    /* 字库分区被重写：通知读取端退出烧录页后重解析 */
    if (hdr->res_id == FR_RES_FONT_16)
    {
        ResFont_MarkDirty(RF_16);
    }
    else if (hdr->res_id == FR_RES_FONT_24)
    {
        ResFont_MarkDirty(RF_24);
    }

    s_UiState = FR_UI_DONE;
    Uart_Printf("[Fr] done id=%u size=%u crc=%08X\r\n", hdr->res_id, s_TotalSize, s_FileCrc32);
    Fr_Ack(hdr->res_id, hdr->seq, FR_ACK_OK);
}

static void Fr_HandlePacket(void)
{
    FrPktHeader_t hdr;
    const uint8_t *payload;

    taskENTER_CRITICAL();
    if (s_RxReady == 0U)
    {
        taskEXIT_CRITICAL();
        return;
    }
    memcpy(&hdr, s_RxBuf, FR_HDR_SIZE);
    payload = &s_RxBuf[FR_HDR_SIZE];
    taskEXIT_CRITICAL();

    if ((hdr.magic != FR_PKT_MAGIC) || (s_Active == 0U))
    {
        return;
    }
    if ((uint32_t)hdr.payload_len > (uint32_t)(s_RxLen - FR_HDR_SIZE))
    {
        return;   /* 长度字段与实际不符：坏包，忽略 */
    }

    switch (hdr.type)
    {
    case FR_TYPE_BEGIN: Fr_HandleBegin(&hdr);           break;
    case FR_TYPE_DATA:  Fr_HandleData(&hdr, payload);   break;
    case FR_TYPE_END:   Fr_HandleEnd(&hdr);             break;
    case FR_TYPE_ABORT:
        s_Session = FR_SES_IDLE;
        s_UiState = FR_UI_IDLE;
        Fr_Ack(hdr.res_id, hdr.seq, FR_ACK_OK);
        break;
    default:
        break;
    }

    taskENTER_CRITICAL();
    s_RxReady = 0U;
    taskEXIT_CRITICAL();
}

/* ========== 对外接口 ========== */

void FlashRes_Init(void)
{
    const osThreadAttr_t attr = {
        .name       = "FlashRes",
        .stack_size = FR_TASK_STACK,
        .priority   = osPriorityBelowNormal,
    };

    s_TaskHandle = osThreadNew(FlashRes_Task, NULL, &attr);
}

/* 进入烧录页调用：初始化 QSPI、绑定 UDP 端口；返回 0 成功 */
int8_t FlashRes_Start(void)
{
    /* 擦写前必须退出内存映射，外拓字库临时禁用（UI 自动回退内部字库） */
    ResFont_Release();

    if (W25Qxx_Init() != W25QXX_OK)
    {
        Uart_Printf("[Fr] W25Qxx init fail\r\n");
        s_UiState = FR_UI_FAIL;
        s_UiErr   = FR_ERR_FLASH;
        ResFont_Acquire();
        return -1;
    }
    if ((netif_default == NULL) || (!netif_is_up(netif_default)))
    {
        Uart_Printf("[Fr] netif not ready\r\n");
        s_UiState = FR_UI_FAIL;
        s_UiErr   = FR_ERR_NET;
        ResFont_Acquire();
        return -2;
    }

    LOCK_TCPIP_CORE();
    s_Pcb = udp_new();
    if (s_Pcb != NULL)
    {
        if (udp_bind(s_Pcb, IP_ANY_TYPE, FR_UDP_PORT) != ERR_OK)
        {
            udp_remove(s_Pcb);
            s_Pcb = NULL;
        }
        else
        {
            udp_recv(s_Pcb, Fr_RecvCb, NULL);
        }
    }
    UNLOCK_TCPIP_CORE();

    if (s_Pcb == NULL)
    {
        Uart_Printf("[Fr] udp bind %u fail\r\n", FR_UDP_PORT);
        s_UiState = FR_UI_FAIL;
        s_UiErr   = FR_ERR_NET;
        ResFont_Acquire();
        return -3;
    }

    s_Session   = FR_SES_IDLE;
    s_RxReady   = 0U;
    s_UiState   = FR_UI_IDLE;
    s_UiRecv    = 0U;
    s_UiTotal   = 0U;
    s_UiErr     = FR_ERR_NONE;
    s_Active    = 1U;

    Uart_Printf("[Fr] listening udp :%u (192.168.1.100)\r\n", FR_UDP_PORT);
    return 0;
}

/* 退出烧录页调用：解绑端口、作废会话 */
void FlashRes_Stop(void)
{
    s_Active  = 0U;
    s_Session = FR_SES_IDLE;

    LOCK_TCPIP_CORE();
    if (s_Pcb != NULL)
    {
        udp_recv(s_Pcb, NULL, NULL);
        udp_disconnect(s_Pcb);
        udp_remove(s_Pcb);
        s_Pcb = NULL;
    }
    UNLOCK_TCPIP_CORE();

    s_UiState = FR_UI_IDLE;
    s_RxReady = 0U;

    /* 退出烧录页：恢复外拓字库（分区被重写过会自动重解析） */
    ResFont_Acquire();
}

/* 查询已烧录资源：校验 manifest 后返回分区地址与大小（须在非内存映射模式下调用） */
bool FlashRes_GetResource(uint16_t res_id, uint32_t *addr, uint32_t *size)
{
    const FrPart_t *part = Fr_FindPart(res_id);
    FrManifest_t mf;
    uint32_t crc;

    if (part == NULL)
    {
        return false;
    }
    if (W25Qxx_Read(FR_MANIFEST_ADDR, (uint8_t *)&mf, sizeof(mf)) != W25QXX_OK)
    {
        return false;
    }
    crc = Fr_Crc32Update(0U, (const uint8_t *)&mf, offsetof(FrManifest_t, crc));
    if ((mf.magic != FR_MANIFEST_MAGIC) || (crc != mf.crc))
    {
        return false;
    }

    for (uint16_t i = 0U; i < mf.count; i++)
    {
        if ((mf.entries[i].res_id == res_id) && (mf.entries[i].size > 0U) &&
            (mf.entries[i].size <= part->max_size))
        {
            *addr = part->addr;
            *size = mf.entries[i].size;
            return true;
        }
    }
    return false;
}

void FlashRes_GetStatus(FrStatus_t *st)
{
    st->state = s_UiState;
    st->recv  = s_UiRecv;
    st->total = s_UiTotal;
    st->err   = s_UiErr;
}

/* ========== 任务主体 ========== */

static void FlashRes_Task(void *argument)
{
    (void)argument;

    for (;;)
    {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        Fr_HandlePacket();
    }
}
