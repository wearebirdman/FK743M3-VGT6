#ifndef __FLASH_RES_H
#define __FLASH_RES_H

#include "main.h"

#include <stdbool.h>

/* ========== 资源烧录（UDP → W25Qxx 外拓 Flash） ==========
 * PC 端运行 tools/flash_send.py，按分块协议把资源文件写入外拓 Flash 的固定分区，
 * 并在扇区 0 维护一份 manifest 清单（id / 偏移 / 大小 / CRC32），供后续按 id 读取。 */

/* 设备监听端口（PC 发到这里，ACK 原路返回） */
#define FR_UDP_PORT         5001U

/* 单包 = 20 B 包头 + ≤1400 B 载荷（ETH_RX_BUFFER_SIZE 1536 内） */
#define FR_HDR_SIZE         20U
#define FR_PAYLOAD_MAX      1400U
#define FR_PKT_MAX          (FR_HDR_SIZE + FR_PAYLOAD_MAX)

/* 包头 magic："FWUP"（小端） */
#define FR_PKT_MAGIC        0x50555746UL

/* 包类型 */
#define FR_TYPE_BEGIN       0U      /* 会话开始：res_id + total_size */
#define FR_TYPE_DATA        1U      /* 数据块：seq 从 0 递增 */
#define FR_TYPE_END         2U      /* 结束：seq 字段携带整文件 CRC32 */
#define FR_TYPE_ABORT       3U      /* 放弃会话 */
#define FR_TYPE_ACK         0x80U   /* 应答：total_size 字段为状态 */

/* ACK 状态 */
#define FR_ACK_OK           0U
#define FR_ACK_RETRY        1U      /* CRC 错，重发本块 */
#define FR_ACK_ERR          2U      /* 参数/状态错误，会话作废 */

/* 资源 id（与分区表、PC 脚本保持一致） */
#define FR_RES_FONT_16      1U
#define FR_RES_FONT_24      2U
#define FR_RES_AF_FW        3U
#define FR_RES_USER         4U

/* UI 显示用的会话状态 */
typedef enum {
    FR_UI_IDLE = 0,     /* 等待 PC 连接 */
    FR_UI_ERASE,        /* 擦除分区中 */
    FR_UI_RECV,         /* 接收写入中 */
    FR_UI_VERIFY,       /* 整区回读校验中 */
    FR_UI_DONE,         /* 烧录完成 */
    FR_UI_FAIL,         /* 失败 */
} FrUiState_t;

/* 失败原因（FR_UI_FAIL 时有效） */
typedef enum {
    FR_ERR_NONE = 0,
    FR_ERR_FLASH,       /* W25Qxx 初始化/写/擦失败 */
    FR_ERR_NET,         /* LwIP 未就绪或 pcb 创建失败 */
    FR_ERR_PARAM,       /* 资源 id 非法或超出分区容量 */
    FR_ERR_CRC,         /* 整文件 CRC32 校验失败 */
} FrErr_t;

typedef struct {
    FrUiState_t state;
    uint32_t    recv;       /* 已写入字节 */
    uint32_t    total;      /* 本次会话总字节 */
    FrErr_t     err;
} FrStatus_t;

/* 函数接口 */
void FlashRes_Init(void);                 /* 创建烧录任务（main.c USER CODE 2） */
int8_t FlashRes_Start(void);              /* 进入烧录页：退出字库映射/初始化 QSPI/绑定 UDP，0 成功 */
void   FlashRes_Stop(void);               /* 退出烧录页：解绑 UDP、作废会话、恢复字库映射 */
void   FlashRes_GetStatus(FrStatus_t *st);/* UI 任务轮询 */
bool   FlashRes_GetResource(uint16_t res_id, uint32_t *addr, uint32_t *size); /* 查清单（res_font 用） */

#endif /* __FLASH_RES_H */
