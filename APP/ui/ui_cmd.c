#include "uart_task.h"
#include "ui_task.h"

#include "camera_task.h"
#include "lvgl.h"
#include "usart.h"

#include <string.h>

/* 串口命令 → LVGL 键值
 * up/down 走焦点组的前后切换（LVGL 的 KEYPAD 只对 NEXT/PREV 做焦点移动） */
static const struct {
    const char *cmd;
    uint32_t    key;
} s_CmdMap[] = {
    { "up",    LV_KEY_PREV  },
    { "down",  LV_KEY_NEXT  },
    { "left",  LV_KEY_LEFT  },
    { "right", LV_KEY_RIGHT },
    { "ok",    LV_KEY_ENTER },
    { "back",  LV_KEY_ESC   },
};

/* 取出首个单词并转小写：命令不区分大小写，忽略前后空白 */
static void UI_CmdParse(const char *line, char *out, uint32_t out_size)
{
    uint32_t n = 0U;

    while ((*line == ' ') || (*line == '\t'))
    {
        line++;
    }

    while ((*line != '\0') && (*line != ' ') && (*line != '\t') && (n < (out_size - 1U)))
    {
        char c = *line++;

        if ((c >= 'A') && (c <= 'Z'))
        {
            c = (char)(c - 'A' + 'a');
        }
        out[n++] = c;
    }
    out[n] = '\0';
}

/* 串口消息处理（覆盖 uart_task.c 的弱定义）：解析 UI 导航命令并投递给 UI 任务 */
void Uart_OnLine(const char *line, uint16_t len)
{
    char cmd[12];

    (void)len;
    UI_CmdParse(line, cmd, sizeof(cmd));

    /* 摄像头画面显示中：back 直接请求停止，不经过 LVGL / UI 任务 */
    if ((strcmp(cmd, "back") == 0) && (Camera_GetState() != CAM_STATE_IDLE))
    {
        Camera_Stop();
        Uart_Printf("[UI] camera stop requested\r\n");
        return;
    }

    for (uint32_t i = 0U; i < (sizeof(s_CmdMap) / sizeof(s_CmdMap[0])); i++)
    {
        if (strcmp(cmd, s_CmdMap[i].cmd) == 0)
        {
            UI_PostKey(s_CmdMap[i].key);
            Uart_Printf("[UI] key=%s\r\n", s_CmdMap[i].cmd);
            return;
        }
    }

    if (strcmp(cmd, "help") == 0)
    {
        Uart_Printf("[UI] cmd: up/down/left/right/ok/back\r\n");
        return;
    }

    Uart_Printf("[UI] unknown '%s', try: up/down/ok/back\r\n", cmd);
}
