#include "res_font.h"

#include "flash_res.h"
#include "ui_font.h"
#include "usart.h"
#include "w25qxx.h"

#include <string.h>

/* ========== 容量上限（当前全量 bin 约 4111 个字形 / 每字号 cmap 子表 <16 个） ========== */
#define RF_MAX_GLYPHS     4200U
#define RF_MAX_CMAPS      16U
#define RF_LIST_WORDS     (RF_MAX_GLYPHS * 2U)    /* unicode_list + glyph_id_ofs_list 合计上限 */

/* bin 文件头（与 lv_binfont_loader.c 的 font_header_bin_t 布局一致，40 字节） */
typedef struct __attribute__((packed)) {
    uint32_t version;
    uint16_t tables_count;
    uint16_t font_size;
    uint16_t ascent;
    int16_t  descent;
    uint16_t typo_ascent;
    int16_t  typo_descent;
    uint16_t typo_line_gap;
    int16_t  min_y;
    int16_t  max_y;
    uint16_t default_advance_width;
    uint16_t kerning_scale;
    uint8_t  index_to_loc_format;
    uint8_t  glyph_id_format;
    uint8_t  advance_width_format;
    uint8_t  bits_per_pixel;
    uint8_t  xy_bits;
    uint8_t  wh_bits;
    uint8_t  advance_width_bits;
    uint8_t  compression_id;
    uint8_t  subpixels_mode;
    uint8_t  padding;
    int16_t  underline_position;
    uint16_t underline_thickness;
} RfHeader_t;

/* cmap 子表目录项（与 cmap_table_bin_t 一致，16 字节） */
typedef struct __attribute__((packed)) {
    uint32_t data_offset;
    uint32_t range_start;
    uint16_t range_length;
    uint16_t glyph_id_start;
    uint16_t data_entries_count;
    uint8_t  format_type;
    uint8_t  padding;
} RfCmapEnt_t;

/* 单个外拓字体的运行期上下文 */
typedef struct {
    lv_font_t                 font;     /* 交给 LVGL 的字体对象 */
    lv_font_fmt_txt_dsc_t     txt;      /* fmt_txt 描述符（glyph_dsc/cmaps 指向下面的 RAM 池） */
    const uint32_t           *bitpos;   /* 每字形位图起始位（分区内 bit 偏移） */
    uint32_t                  part_addr;/* 资源在芯片内的字节偏移（解析时记录） */
    uint8_t                   loaded;   /* 解析成功标志 */
} RfFont_t;

/* ========== RAM 池：放 D2（.font_ram 段，DTCM 已满） ========== */
__attribute__((section(".font_ram"), aligned(4)))
static lv_font_fmt_txt_glyph_dsc_t s_Gdsc[RF_COUNT][RF_MAX_GLYPHS];
__attribute__((section(".font_ram"), aligned(4)))
static uint32_t s_Bitpos[RF_COUNT][RF_MAX_GLYPHS];    /* 每字形位图起始位（分区内 bit 偏移） */
__attribute__((section(".font_ram"), aligned(4)))
static lv_font_fmt_txt_cmap_t s_Cmaps[RF_COUNT][RF_MAX_CMAPS];
__attribute__((section(".font_ram"), aligned(4)))
static uint16_t s_List[RF_COUNT][RF_LIST_WORDS];      /* cmap 的 unicode/偏移列表拷贝区 */

static RfFont_t s_Fonts[RF_COUNT];

static volatile uint8_t s_Enabled;                    /* 外拓字体可用（内存映射在位） */
static volatile uint8_t s_Dirty[RF_COUNT];            /* 分区被重写，需重解析 */

/* 4bpp 灰度表（与 lv_font_fmt_txt.c 的 opa4_table 一致） */
static const uint8_t s_Opa4[16] = {
    0, 17, 34, 51, 68, 85, 102, 119, 136, 153, 170, 187, 204, 221, 238, 255
};

/* ========== bin 读取辅助（QSPI 映射区不能保证对齐，一律逐字节组装） ========== */

static uint16_t RfGet16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t RfGet32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* 从 bitpos 起取 n 位（MSB 在前，n ≤ 16） */
static uint32_t RfBits(const uint8_t *f, uint32_t bitpos, uint8_t n)
{
    const uint8_t *p = f + (bitpos >> 3);
    uint8_t s = (uint8_t)(bitpos & 7U);
    uint32_t v = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];

    return (v >> (24U - s - n)) & ((1U << n) - 1U);
}

/* 同上，按补码符号扩展 */
static int32_t RfBitsS(const uint8_t *f, uint32_t bitpos, uint8_t n)
{
    uint32_t v = RfBits(f, bitpos, n);

    if ((v & (1U << (n - 1U))) != 0U)
    {
        v |= ~((1U << n) - 1U);
    }
    return (int32_t)v;
}

/* ========== LVGL 回调 ========== */

/* 取字形描述：禁用状态（烧录中/映射未开）直接返回 false，让 LVGL 走 fallback 内部字库 */
static bool RfGetGlyphDsc(const lv_font_t *font, lv_font_glyph_dsc_t *dsc_out,
                          uint32_t letter, uint32_t letter_next)
{
    if (s_Enabled == 0U)
    {
        return false;
    }
    return lv_font_get_glyph_dsc_fmt_txt(font, dsc_out, letter, letter_next);
}

/* 取字形位图：从内存映射区按位抽取 4bpp 数据，展开成 A8 写入 draw_buf（同 lv_font_get_bitmap_fmt_txt 约定）
 * 注意：bin 格式的行是位紧排的（每行 box_w*4 bit，不做字节补齐），与 fmt_txt 的字节行距不同，
 * 奇数宽字形若按字节行距读会逐行错位 */
static const void * RfGetGlyphBitmap(lv_font_glyph_dsc_t *g_dsc, lv_draw_buf_t *draw_buf)
{
    const RfFont_t *rf = (g_dsc->resolved_font == &s_Fonts[RF_16].font) ? &s_Fonts[RF_16] : &s_Fonts[RF_24];
    uint32_t gid = g_dsc->gid.index;
    uint32_t w = g_dsc->box_w;
    uint32_t h = g_dsc->box_h;
    uint32_t rowbytes;
    uint32_t rowbits;
    uint32_t stride;
    uint32_t bit;

    if ((gid == 0U) || (w == 0U) || (h == 0U) || (draw_buf == NULL))
    {
        return NULL;
    }

    rowbytes = (w + 1U) / 2U;           /* 每行占 ceil(w/2) 字节（4bpp） */
    rowbits  = w * 4U;                  /* 行距按位计，不补字节 */
    stride   = lv_draw_buf_width_to_stride(w, LV_COLOR_FORMAT_A8);
    bit      = rf->bitpos[gid];

    for (uint32_t y = 0U; y < h; y++)
    {
        uint8_t *o  = (uint8_t *)draw_buf->data + (y * stride);
        uint32_t rb = bit + (y * rowbits);

        for (uint32_t k = 0U; k < rowbytes; k++)
        {
            uint32_t pb = rb + k * 8U;
            const uint8_t *p = (const uint8_t *)(W25QXX_MEM_BASE + rf->part_addr + (pb >> 3));
            uint8_t s  = (uint8_t)(pb & 7U);
            uint8_t b  = s ? (uint8_t)((uint16_t)((p[0] << 8) | p[1]) >> (8U - s)) : p[0];
            uint32_t x = k * 2U;

            o[x] = s_Opa4[b >> 4];
            if ((x + 1U) < w)
            {
                o[x + 1U] = s_Opa4[b & 0xFU];
            }
        }
    }
    return draw_buf;
}

/* ========== bin 解析（要求已处于内存映射模式，f = 映射基址 + 分区偏移） ========== */

static uint32_t RfLocaOff(const uint8_t *f, uint32_t loca_start, uint8_t fmt, uint32_t i)
{
    if (fmt == 0U)
    {
        return RfGet16(f + loca_start + 12U + i * 2U);
    }
    return RfGet32(f + loca_start + 12U + i * 4U);
}

/* 解析一个字号的 bin，成功时填好 s_Fonts[id] 的 txt/font；失败返回 false（不留半成品） */
static bool RfParse(ResFontId_t id, uint32_t part_addr, uint32_t res_size)
{
    const uint8_t *f = (const uint8_t *)W25QXX_MEM_BASE + part_addr;
    RfFont_t *rf = &s_Fonts[id];
    RfHeader_t hdr;
    uint32_t head_len, cmap_start, cmap_len, loca_start, loca_len;
    uint32_t glyph_start, glyph_count;
    uint32_t list_used = 0U;
    uint32_t nbits;
    uint32_t i;

    /* head */
    head_len = RfGet32(f);
    if ((head_len < (8U + (uint32_t)sizeof(hdr))) || (res_size < (head_len + 24U)) ||
        (memcmp(f + 4, "head", 4) != 0))
    {
        return false;
    }
    memcpy(&hdr, f + 8, sizeof(hdr));

    /* 读取端只支持 4bpp 非压缩（gen_font.ps1 已加 --no-compress）
     * 注意：bin 的 tables_count 不含 head（head/cmap/loca/glyf → 3，带 kern → 4），
     * kern 表存在时直接忽略（kern_dsc=NULL），不做硬性要求 */
    if ((hdr.bits_per_pixel != 4U) || (hdr.compression_id != 0U) || (hdr.tables_count < 3U))
    {
        Uart_Printf("[ResFont] bad fmt bpp=%u cmp=%u\r\n", hdr.bits_per_pixel, hdr.compression_id);
        return false;
    }

    /* cmap：子表目录在表头后，列表数据拷入 s_List（映射区里半字可能不对齐，运行期不直接引用） */
    cmap_start = head_len;
    cmap_len   = RfGet32(f + cmap_start);
    if (memcmp(f + cmap_start + 4, "cmap", 4) != 0)
    {
        return false;
    }
    {
        uint32_t cmap_num = RfGet32(f + cmap_start + 8);
        const RfCmapEnt_t *ent;

        if (cmap_num > RF_MAX_CMAPS)
        {
            return false;
        }
        rf->txt.cmap_num = (uint16_t)cmap_num;

        for (i = 0; i < cmap_num; i++)
        {
            lv_font_fmt_txt_cmap_t *cm = &s_Cmaps[id][i];
            uint32_t data;
            uint32_t cnt;

            ent = (const RfCmapEnt_t *)(f + cmap_start + 12U + i * (uint32_t)sizeof(RfCmapEnt_t));
            memset(cm, 0, sizeof(*cm));
            cm->range_start    = ent->range_start;
            cm->range_length   = ent->range_length;
            cm->glyph_id_start = ent->glyph_id_start;
            cm->type           = (lv_font_fmt_txt_cmap_type_t)ent->format_type;
            data = cmap_start + ent->data_offset;
            cnt  = ent->data_entries_count;

            switch (ent->format_type) {
            case LV_FONT_FMT_TXT_CMAP_FORMAT0_FULL:
                /* glyph_id_ofs_list：uint8 数组 */
                if ((list_used + (cnt + 1U) / 2U) > RF_LIST_WORDS)
                {
                    return false;
                }
                cm->glyph_id_ofs_list = (const uint8_t *)&s_List[id][list_used];
                memcpy((uint8_t *)&s_List[id][list_used], f + data, cnt);
                list_used += (cnt + 1U) / 2U;
                cm->list_length = cm->range_length;
                break;
            case LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY:
                break;
            case LV_FONT_FMT_TXT_CMAP_SPARSE_TINY:
            case LV_FONT_FMT_TXT_CMAP_SPARSE_FULL: {
                    uint32_t need = cnt;   /* unicode_list：uint16 数组 */
                    if (ent->format_type == LV_FONT_FMT_TXT_CMAP_SPARSE_FULL)
                    {
                        need += cnt;      /* 外加 glyph_id_ofs_list：uint16 数组 */
                    }
                    if ((list_used + need) > RF_LIST_WORDS)
                    {
                        return false;
                    }
                    cm->unicode_list = &s_List[id][list_used];
                    memcpy(&s_List[id][list_used], f + data, cnt * 2U);
                    list_used += cnt;
                    if (ent->format_type == LV_FONT_FMT_TXT_CMAP_SPARSE_FULL)
                    {
                        cm->glyph_id_ofs_list = &s_List[id][list_used];
                        memcpy(&s_List[id][list_used], f + data + cnt * 2U, cnt * 2U);
                        list_used += cnt;
                    }
                    cm->list_length = (uint16_t)cnt;
                    break;
                }
            default:
                return false;
            }
        }
        rf->txt.cmaps = s_Cmaps[id];
    }

    /* loca：字形数与偏移表（解析期按需逐条读，不整体拷贝） */
    loca_start = cmap_start + cmap_len;
    loca_len   = RfGet32(f + loca_start);
    if (memcmp(f + loca_start + 4, "loca", 4) != 0)
    {
        return false;
    }
    glyph_count = RfGet32(f + loca_start + 8);
    if ((glyph_count == 0U) || (glyph_count > RF_MAX_GLYPHS))
    {
        Uart_Printf("[ResFont] bad glyphs %u\r\n", glyph_count);
        return false;
    }

    /* glyf：逐字形解位打包描述（adv_w/ofs/box），位图起始位记入 s_Bitpos（表长不必读，位图长度由 box 尺寸推算） */
    glyph_start = loca_start + loca_len;
    if (memcmp(f + glyph_start + 4, "glyf", 4) != 0)
    {
        return false;
    }
    nbits = (uint32_t)hdr.advance_width_bits + 2U * hdr.xy_bits + 2U * hdr.wh_bits;

    for (i = 0; i < glyph_count; i++)
    {
        lv_font_fmt_txt_glyph_dsc_t *gd = &s_Gdsc[id][i];
        uint32_t entry = glyph_start + RfLocaOff(f, loca_start, hdr.index_to_loc_format, i);
        uint32_t bit   = entry * 8U;
        uint32_t adv;

        if (hdr.advance_width_bits == 0U)
        {
            adv = hdr.default_advance_width;
        }
        else
        {
            adv = RfBits(f, bit, hdr.advance_width_bits);
            bit += hdr.advance_width_bits;
        }
        if (hdr.advance_width_format == 0U)
        {
            adv *= 16U;   /* fmt_txt 约定：8.4 格式存储 */
        }

        gd->ofs_x        = (int8_t)RfBitsS(f, bit, hdr.xy_bits);
        bit += hdr.xy_bits;
        gd->ofs_y        = (int8_t)RfBitsS(f, bit, hdr.xy_bits);
        bit += hdr.xy_bits;
        gd->box_w        = (uint8_t)RfBits(f, bit, hdr.wh_bits);
        bit += hdr.wh_bits;
        gd->box_h        = (uint8_t)RfBits(f, bit, hdr.wh_bits);
        gd->adv_w        = adv;
        gd->bitmap_index = 0U;   /* 位图位置走 s_Bitpos（20 bit 装不下分区级偏移） */
        s_Bitpos[id][i]  = entry * 8U + nbits;

        if (i == 0U)
        {
            /* .notdef：与 lv_binfont_loader 一致，描述清零 */
            gd->adv_w = 0U;
            gd->box_w = 0U;
            gd->box_h = 0U;
            gd->ofs_x = 0;
            gd->ofs_y = 0;
        }
    }

    /* 组装 fmt_txt 描述符与字体对象 */
    rf->part_addr            = part_addr;
    rf->txt.glyph_dsc        = s_Gdsc[id];
    rf->txt.glyph_bitmap     = NULL;    /* 位图不走 fmt_txt 路径，由 RfGetGlyphBitmap 直读映射区 */
    rf->bitpos               = s_Bitpos[id];
    rf->txt.bpp              = 4;
    rf->txt.bitmap_format    = LV_FONT_FMT_TXT_PLAIN;
    rf->txt.kern_dsc         = NULL;
    rf->txt.kern_classes     = 0;
    rf->txt.kern_scale       = 0;

    memset(&rf->font, 0, sizeof(rf->font));
    rf->font.line_height        = (int32_t)hdr.ascent - (int32_t)hdr.descent;
    rf->font.base_line          = -(int32_t)hdr.descent;
    rf->font.get_glyph_dsc      = RfGetGlyphDsc;
    rf->font.get_glyph_bitmap   = RfGetGlyphBitmap;
    rf->font.subpx              = hdr.subpixels_mode;
    rf->font.kerning            = LV_FONT_KERNING_NORMAL;
    rf->font.underline_position = (int8_t)hdr.underline_position;
    rf->font.underline_thickness = (int8_t)hdr.underline_thickness;
    rf->font.dsc                = &rf->txt;
    rf->font.fallback           = (id == RF_16) ? &ui_font_cn_16 : &ui_font_cn_24;

    return true;
}

/* ========== 加载 / 烧录协调 ========== */

/* 查询清单 + 进映射 + 解析；任一字体成功即保持映射开启并置 s_Enabled */
static void RfLoadAll(void)
{
    static const uint16_t res_ids[RF_COUNT] = { FR_RES_FONT_16, FR_RES_FONT_24 };
    uint32_t addr[RF_COUNT];
    uint32_t size[RF_COUNT];
    uint8_t  has[RF_COUNT];
    uint8_t  any = 0U;

    s_Enabled = 0U;
    s_Fonts[RF_16].loaded = 0U;
    s_Fonts[RF_24].loaded = 0U;

    if (W25Qxx_Init() != W25QXX_OK)
    {
        Uart_Printf("[ResFont] w25qxx init fail\r\n");
        return;
    }

    for (uint32_t i = 0; i < RF_COUNT; i++)
    {
        has[i] = FlashRes_GetResource(res_ids[i], &addr[i], &size[i]) ? 1U : 0U;
    }
    if ((has[RF_16] == 0U) && (has[RF_24] == 0U))
    {
        return;     /* 还没烧过字库：用内部保底库 */
    }

    if (W25Qxx_MemoryMappedEnter() != W25QXX_OK)
    {
        Uart_Printf("[ResFont] mmap enter fail\r\n");
        return;
    }

    for (uint32_t i = 0; i < RF_COUNT; i++)
    {
        if ((has[i] != 0U) && RfParse((ResFontId_t)i, addr[i], size[i]))
        {
            s_Fonts[i].loaded = 1U;
            any = 1U;
        }
    }

    if (any == 0U)
    {
        W25Qxx_MemoryMappedExit();
        return;
    }
    s_Enabled = 1U;
    Uart_Printf("[ResFont] loaded 16:%d 24:%d\r\n", s_Fonts[RF_16].loaded, s_Fonts[RF_24].loaded);
}

void ResFont_Load(void)
{
    RfLoadAll();
}

const lv_font_t * ResFont_Get(ResFontId_t id)
{
    if ((id >= RF_COUNT) || (s_Fonts[id].loaded == 0U))
    {
        return NULL;
    }
    return &s_Fonts[id].font;
}

/* 烧录前：先禁用（回调改走 fallback），再退出内存映射，让 W25Qxx 可擦写 */
void ResFont_Release(void)
{
    s_Enabled = 0U;
    (void)W25Qxx_MemoryMappedExit();
}

/* 退出烧录页：分区被重写过则重解析，否则直接恢复内存映射 */
void ResFont_Acquire(void)
{
    if ((s_Dirty[RF_16] == 0U) && (s_Dirty[RF_24] == 0U) &&
        ((s_Fonts[RF_16].loaded != 0U) || (s_Fonts[RF_24].loaded != 0U)))
    {
        if (W25Qxx_MemoryMappedEnter() == W25QXX_OK)
        {
            s_Enabled = 1U;
        }
        return;
    }

    s_Dirty[RF_16] = 0U;
    s_Dirty[RF_24] = 0U;
    RfLoadAll();
}

void ResFont_MarkDirty(ResFontId_t id)
{
    if (id < RF_COUNT)
    {
        s_Dirty[id] = 1U;
    }
}
