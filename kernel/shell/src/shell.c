#include "uart.h"
#include "task.h"
#include "mem.h"
#include "string.h"
#include "shell.h"
#include "inner_shell_err.h"

extern UINT32 __cmd_start;
extern UINT32 __cmd_end;
UINT32 g_cmd_start = (UINT32)&__cmd_start;
UINT32 g_cmd_end = (UINT32)&__cmd_end;

#define SHELL_NAME                  "OSZ$ "
#define SHELL_NAME_SIZE             (sizeof(SHELL_NAME))
#define SHELL_CMD_KEY_LEN_MAX       (0x16)
#define SHELL_FIFO_MAX_SIZE         (0x40)
#define SHELL_FIFO_READ_VALID       (0x1)
#define SHELL_CMD_CURSOR_INVALID    (255)

#define SHELL_SPECIAL_CHAR_DEL      (0x7F)          // Delete
#define SHELL_SPECIAL_CHAR_HT       (0x9)           // Horizental Tab
#define SHELL_SPECIAL_CHAR_CR       (0xD)           // Carriage Return
#define SHELL_SPECIAL_CHAR_ESC      (0x1B)          // ESC
#define SHELL_SPECIAL_CHAR_LSB      (0x5B)          // Left Square Bracket
#define SHELL_SPECIAL_CHAR_A        (0x41)          // A, ESC + LSB + A is up arrow
#define SHELL_SPECIAL_CHAR_B        (0x42)          // B, ESC + LSB + B is down arrow
#define SHELL_SPECIAL_CHAR_C        (0x43)          // C, ESC + LSB + C is left arrow
#define SHELL_SPECIAL_CHAR_D        (0x44)          // D, ESC + LSB + D is right arrow
#define SHELL_SPECIAL_CHAR_SPACE    (0x20)          // Space
#define SHELL_CLEAN_LINE            "\033[2K\r"
#define SHELL_MV_CURSOR_LEFT        "\033[1D"
#define SHELL_MV_CURSOR_RIGHT       "\033[1C"

#define SHELL_PRINT                 printf

STATIC CMD_NODE g_cmd_head;
STATIC SHELL_CB g_shell_cb;
STATIC CMD_HISTORY g_shell_history;

STATIC VOID inner_shell_task_create(VOID)
{
    UCHAR *task_stack = osz_malloc(0x800);
    if (task_stack == NULL) {
        printf("Failed to allocate task stack\n");
        return;
    }
    
    osz_task_params_t params = {
        .name = "shell_task",
        .stack_attr = STACK_MEM_DYNAMIC,
        .stack_base = (UINTPTR)task_stack,
        .stack_size = 0x800,
        .priority = 0x9,
        .thread = (task_callback_t)shell_loop,
        .data = NULL
    };
    UINT16 task_id;
    UINT32 ret = osz_create_task(&task_id, &params);
    if (ret != OS_OK) {
        printf("ret: %#x\n", ret);
        osz_free(task_stack);
        return;
    }
    osz_task_resume(task_id);
}

/*
 * 命令节点的"锚"：把同一静态库里的命令 TU 钉进链接。
 *
 * 为什么需要它：命令注册靠 `.osz_cmd` 段 + 链接脚本的 KEEP(*(.osz_cmd))
 * 遍历。但 KEEP 只作用于**已经进入链接**的输入节，而链接器从静态库取 .o 的
 * 依据是"该成员里是否定义了当前未定义的符号"—— 一个只定义 `cmd_node_xxx`、
 * 不导出别的东西的命令 TU，没人引用时整个 .o 都不会被拉进来。
 *
 * 实测（产品镜像 target_qemu，实测方法：删掉本段、只留 shell.c 原有引用）：
 *   - 没有本段：nm 里根本没有 cmd_node_err，`__cmd_start..__cmd_end` 里
 *     只有 cmd_node_task（dfx 提供）。敲 `err` 报 No such command。
 *   - 加上本段：cmd_node_err / cmd_node_err_clear 都出现在镜像里。
 *   两次构建、链接全绿，没有任何报错 —— 这类静默失败只能靠显式引用防。
 *
 * 注意板上 systest 镜像**测不出**这个缺陷：用例自己调用
 * shell_err_render_slot，等于引用了 cmd_err.o，于是它无论如何都会被拉进来。
 * 所以这里只做产品镜像的 nm 核对，不写板上断言（写了也是假绿）。
 *
 * 边界：**只钉同一个静态库内**的命令节点（k_shell 里的命令实现文件）。
 * 别的模块的命令（如 dfx 的 task）不能写进来 —— 那会让 k_shell 反向依赖
 * k_dfx，而单遍扫描时 k_shell 先于 k_dfx 处理，结果是 undefined reference；
 * 分层上也不该由 shell 知道 dfx 的内部符号。
 */
extern CMD_PARAMS cmd_node_err;
extern CMD_PARAMS cmd_node_err_clear;

/*
 * `used` 不能省，但它的作用容易被误解，这里写清：
 *   - 它保证**编译阶段**不会因为"没人读"而删掉这张表及其重定位；
 *   - 真正的效果发生在**静态库成员提取**阶段 —— 只要 shell.o 引用了
 *     cmd_node_err，链接器就必须把 cmd_err.o 拉进来，`.osz_cmd` 段里才有它。
 *   - 之后的 --gc-sections 仍可能把这张纯数据表本身收掉（实测确实被收掉），
 *     但那已经无关紧要：cmd_node_err 已进了链接、且被 KEEP 保住。
 */
STATIC CMD_PARAMS * const g_cmd_anchors[] __attribute__((used)) = {
    &cmd_node_err,
    &cmd_node_err_clear,
};

STATIC VOID inner_shell_register_system_cmd(VOID)
{
    for (UINT32 addr = g_cmd_start; addr < g_cmd_end; addr += sizeof(CMD_PARAMS)) {
        CMD_PARAMS *cmd = (CMD_PARAMS *)addr;
        shell_register_cmd(cmd);
    }
}

STATIC VOID inner_shell_init(VOID)
{
    dlink_init(&(g_cmd_head.list));
    memset((VOID *)(g_shell_history.history_cmds), 0, sizeof(g_shell_history.history_cmds));
    memset((VOID *)(g_shell_cb.buf), 0, sizeof(g_shell_cb.buf));
    g_shell_cb.shell_pre_input_char = '\0';
    g_shell_cb.shell_cur_char = '\0';
    g_shell_cb.fifo = fifo_create(SHELL_FIFO_MAX_SIZE);
    g_shell_cb.shell_capcity = SHELL_BUFFER_MAX_NUM - 1;    // SHELL_BUFFER_MAX_NUM reserve for '\0'
    g_shell_cb.shell_state = SHELL_STATE_NONE;
    g_shell_cb.shell_buf_cursor = g_shell_cb.buf;
    g_shell_history.history_next_cmd_idx = 0;
    g_shell_history.history_cursor = SHELL_CMD_CURSOR_INVALID;
    g_shell_history.history_cursor_up_stop = false;
    g_shell_history.history_cursor_down_stop = false;
    g_shell_history.history_has_cmd = 0;
    g_shell_history.history_max_cmd_len = 0;
    inner_shell_task_create();
    inner_shell_register_system_cmd();
}
MODULE_INIT(inner_shell_init, l4)

STATIC BOOL inner_shell_buf_is_full()
{
    return (g_shell_cb.buf_cur_size >= g_shell_cb.shell_capcity);
}

STATIC BOOL inner_shell_char_is_special(CHAR c)
{
    return ((c == SHELL_SPECIAL_CHAR_DEL) ||
            (c == SHELL_SPECIAL_CHAR_HT) ||
            (c == SHELL_SPECIAL_CHAR_CR) ||
            (c == SHELL_SPECIAL_CHAR_ESC) ||
            (c == SHELL_SPECIAL_CHAR_LSB));
}


// What???
STATIC BOOL inner_shell_buf_cursor_has_shifted(VOID)
{
    return (g_shell_cb.shell_buf_cursor != (g_shell_cb.buf + g_shell_cb.buf_cur_size));
}

STATIC VOID inner_shell_reset_line(VOID) 
{
    SHELL_PRINT(SHELL_CLEAN_LINE);
    SHELL_PRINT(SHELL_NAME);
}

// 修复插入字符时的显示问题：打印从插入点开始的字符串（包括插入字符和后续字符）
STATIC VOID inner_shell_reprint_with_cursor_shift(UINT32 gap_size)
{
    inner_shell_reset_line();
    SHELL_PRINT("%s", g_shell_cb.buf);
    // 移动光标到插入字符之后的位置
    UINT32 cursor_index = g_shell_cb.shell_buf_cursor - g_shell_cb.buf;
    UINT32 move_back = g_shell_cb.buf_cur_size - cursor_index;
    for (UINT32 i = 0; i < move_back; ++i) {
        SHELL_PRINT("\b");
    }
}

STATIC VOID inner_shell_change_space_to_zero(VOID)
{
    CHAR *ptr = g_shell_cb.buf;
    CHAR *buf_end = g_shell_cb.buf + g_shell_cb.buf_cur_size;
    
    while (ptr < buf_end && *ptr != '\0') {
        if (*ptr == SHELL_SPECIAL_CHAR_SPACE) {
            *ptr = '\0';
        }
        ptr++;
    }
}

STATIC VOID inner_shell_record_history_cmd(VOID)
{
    if (strlen(g_shell_cb.buf) == 0) {
        return;
    }
    // 存在历史命令时，判断上一个命令与即将存入的命令是否相同，相同则不需要记录
    if (g_shell_history.history_has_cmd != 0) {
        UINT32 pre_history_num = (g_shell_history.history_next_cmd_idx == 0) ? 
                                 (OSZ_CFG_SHELL_HISTORY_CMD_NUM - 1) : 
                                 (g_shell_history.history_next_cmd_idx - 1);
        CHAR *history_cmd = g_shell_history.history_cmds[pre_history_num];
        if (history_cmd != NULL && 
            (strlen(g_shell_cb.buf) == strlen(history_cmd)) && 
            (strncmp((VOID *)g_shell_cb.buf, (VOID *)history_cmd, strlen(history_cmd)) == 0)) {
            return;
        }
    }

    // 释放已存在的命令，当前释放的命令是循环队列中最早记录的一个
    if (g_shell_history.history_cmds[g_shell_history.history_next_cmd_idx] != NULL) {
        osz_free(g_shell_history.history_cmds[g_shell_history.history_next_cmd_idx]);
        g_shell_history.history_cmds[g_shell_history.history_next_cmd_idx] = NULL;
    }
    
    // 更新历史命令中最长命令的长度
    UINT32 cur_cmd_len = strlen(g_shell_cb.buf);
    g_shell_history.history_max_cmd_len = (g_shell_history.history_max_cmd_len < cur_cmd_len) ? cur_cmd_len : g_shell_history.history_max_cmd_len;
    
    CHAR *history = (CHAR *)osz_zalloc(cur_cmd_len + 1);
    if (history != NULL) {
        memcpy((VOID *)history, (VOID *)g_shell_cb.buf, cur_cmd_len);
        g_shell_history.history_cmds[g_shell_history.history_next_cmd_idx] = history;
        g_shell_history.history_next_cmd_idx = (g_shell_history.history_next_cmd_idx+1)%OSZ_CFG_SHELL_HISTORY_CMD_NUM;
        g_shell_history.history_has_cmd = 1;
    }
    g_shell_history.history_cursor = SHELL_CMD_CURSOR_INVALID;
    g_shell_history.history_cursor_up_stop = false;
    g_shell_history.history_cursor_down_stop = false;
}


STATIC UINT32 inner_shell_get_cmd_key_count_by_tab()
{
    UINT32 cmd_cnt = 0;
    DLINK_NODE *iter = NULL;
    DLINK_FOREACH(iter, &(g_cmd_head.list)) {
        cmd_cnt++;
    }
    return cmd_cnt;
}

STATIC UINT32 inner_shell_get_cmd_key_by_tab(UINT32 *keys, CHAR *input)
{
    DLINK_NODE *iter = NULL;
    UINT32 key_index = 0;
    UINT32 *ptr = NULL;
    DLINK_FOREACH(iter, &(g_cmd_head.list)) {
        CMD_NODE *cmd = STRUCT_ENTRY(CMD_NODE, list, iter);
        if (strncmp((VOID *)input, cmd->cmd_name, strlen(input)) == 0) {
            ptr = &(keys[key_index++]);
            *ptr = (UINT32)&(cmd->cmd_name[0]);
        }
    }
    return key_index;
}

STATIC VOID inner_shell_get_history_cmd(VOID)
{
    memset(g_shell_cb.buf, 0, sizeof(g_shell_cb.buf));
    UINT32 cmd_len = strlen(g_shell_history.history_cmds[g_shell_history.history_cursor]);
    memcpy((VOID *)g_shell_cb.buf, g_shell_history.history_cmds[g_shell_history.history_cursor], cmd_len);
    g_shell_cb.shell_buf_cursor = g_shell_cb.buf + cmd_len;
    g_shell_cb.buf_cur_size = cmd_len;
}

STATIC VOID inner_shell_reset_shellcb_buf(VOID)
{
    memset(g_shell_cb.buf, 0, g_shell_cb.buf_cur_size);
    g_shell_cb.shell_buf_cursor = g_shell_cb.buf;
    g_shell_cb.buf_cur_size = 0;
}

STATIC BOOL inner_shell_check_equal_in_last_two_char(VOID)
{
    return (g_shell_cb.shell_cur_char == g_shell_cb.shell_pre_input_char);
}

STATIC VOID inner_shell_deal_get_phase()
{
    if (inner_shell_buf_is_full()) {
        g_shell_cb.shell_state = SHELL_STATE_ERR;
        g_shell_cb.shell_err_code = SHELL_BUFFER_FULL_ERR;
        return;
    }
    g_shell_cb.shell_pre_input_char = g_shell_cb.shell_cur_char;
    UINT32 ret = shell_read_fifo();
    if (ret != SHELL_FIFO_READ_VALID) {
        g_shell_cb.shell_state = SHELL_STATE_ERR;
        g_shell_cb.shell_err_code = SHELL_FIFO_READ_ERR;
        return;
    }
    if (inner_shell_char_is_special(g_shell_cb.shell_cur_char)) {
        g_shell_cb.shell_state = SHELL_STATE_SWITCH;
        return;
    }
    BOOL cursor_has_shifted = inner_shell_buf_cursor_has_shifted();
    CHAR *tmp_buf = NULL;
    UINT32 gap_size = 0;
    if (cursor_has_shifted) {
        gap_size = g_shell_cb.buf_cur_size - (g_shell_cb.shell_buf_cursor - g_shell_cb.buf);
        tmp_buf = (CHAR *)osz_zalloc(gap_size+1);
        memcpy((VOID *)tmp_buf, (VOID *)g_shell_cb.shell_buf_cursor, gap_size);
    }
    *g_shell_cb.shell_buf_cursor = g_shell_cb.shell_cur_char;
    g_shell_cb.buf_cur_size++;
    g_shell_cb.shell_buf_cursor++;
    if (cursor_has_shifted && (tmp_buf != NULL)) {
        memcpy((VOID *)g_shell_cb.shell_buf_cursor, (VOID *)tmp_buf, gap_size);
        osz_free(tmp_buf);
        tmp_buf = NULL;
        // 刷新显示：清除当前行并显示提示符，然后打印缓冲区内容
        inner_shell_reset_line();
        inner_shell_reprint_with_cursor_shift(gap_size);
        // 清除shell_cur_char，避免drv_uart_putc重复输出插入字符
        g_shell_cb.shell_cur_char = 0;
    } else {
        // 光标在末尾时也需要刷新显示，确保字符正确显示
        inner_shell_reset_line();
        SHELL_PRINT("%s", g_shell_cb.buf);
        // 清除shell_cur_char，避免drv_uart_putc重复输出插入字符
        g_shell_cb.shell_cur_char = 0;
    }
    g_shell_history.history_max_cmd_len = (g_shell_history.history_max_cmd_len >= g_shell_cb.buf_cur_size) ? g_shell_history.history_max_cmd_len : g_shell_cb.buf_cur_size;
    g_shell_cb.shell_state = SHELL_STATE_NONE;
}

STATIC VOID inner_shell_back_key_do(VOID)
{
    if (g_shell_cb.buf_cur_size == 0) {
        return;
    }
    
    if (g_shell_cb.shell_buf_cursor - g_shell_cb.buf == 0) {
        return;
    }
    
    inner_shell_reset_line();
    
    CHAR *tmp_buf = NULL;
    UINT32 gap_size = g_shell_cb.buf_cur_size - (g_shell_cb.shell_buf_cursor - g_shell_cb.buf);
    if (gap_size > 0) {
        tmp_buf = (CHAR *)osz_zalloc(gap_size + 1);
        if (tmp_buf != NULL) {
            memcpy((VOID *)tmp_buf, (VOID *)g_shell_cb.shell_buf_cursor, gap_size);
        }
    }
    
    g_shell_cb.shell_buf_cursor--;
    g_shell_cb.buf_cur_size--;
    
    if (tmp_buf != NULL) {
        memcpy((VOID *)g_shell_cb.shell_buf_cursor, (VOID *)tmp_buf, gap_size);
        osz_free(tmp_buf);
    }
    
    g_shell_cb.buf[g_shell_cb.buf_cur_size] = '\0';
    SHELL_PRINT("%s", g_shell_cb.buf);
    // 移动光标到正确位置（删除字符后光标应位于原位置的前一个字符处）
    for (UINT32 i = 0; i < gap_size; ++i) {
        SHELL_PRINT(SHELL_MV_CURSOR_LEFT);
    }
}

STATIC VOID inner_shell_tab_key_do(VOID)
{
    if (g_shell_cb.buf_cur_size == 0) {
        UINT32 cmd_cnt = inner_shell_get_cmd_key_count_by_tab();
        UINT32 *keys = (UINT32 *)osz_zalloc(sizeof(UINT32) * cmd_cnt);
        if (keys != NULL) {
            UINT32 matched_cnt = inner_shell_get_cmd_key_by_tab(keys, g_shell_cb.buf);
            SHELL_PRINT("\n");  // 先换行，在新一行显示命令列表
            for (UINT32 i = 0; i < matched_cnt; i++) {
                CHAR *cmd_name = (CHAR *)keys[i];
                SHELL_PRINT("%s ", cmd_name);
            }
            osz_free(keys);
        }
        SHELL_PRINT("\n");
        inner_shell_reset_line();
        return;
    }

    UINT32 cmd_cnt = inner_shell_get_cmd_key_count_by_tab();
    UINT32 *keys = (UINT32 *)osz_zalloc(sizeof(UINT32) * cmd_cnt);
    if (keys == NULL) {
        return;
    }

    UINT32 matched_cnt = inner_shell_get_cmd_key_by_tab(keys, g_shell_cb.buf);
    if (matched_cnt == 0) {
        osz_free(keys);
        return;
    }

    if (matched_cnt == 1) {
        CHAR *cmd_name = (CHAR *)keys[0];
        UINT32 cmd_len = strlen(cmd_name);
        UINT32 cur_len = g_shell_cb.buf_cur_size;

        // 查找匹配的命令节点以更新cur_cmd
        DLINK_NODE *iter = NULL;
        CMD_NODE *matched_cmd = NULL;
        DLINK_FOREACH(iter, &(g_cmd_head.list)) {
            CMD_NODE *cmd = STRUCT_ENTRY(CMD_NODE, list, iter);
            if (strncmp((VOID *)g_shell_cb.buf, cmd->cmd_name, cur_len) == 0 && 
                strlen(cmd->cmd_name) == cmd_len) {
                matched_cmd = cmd;
                break;
            }
        }

        if (cur_len < cmd_len) {
            UINT32 copy_len = cmd_len - cur_len;
            if (copy_len + g_shell_cb.buf_cur_size <= g_shell_cb.shell_capcity) {
                // 使用数组索引避免指针算术（符合MISRA-C规则17.1）
                memcpy((VOID *)&g_shell_cb.buf[cur_len], (VOID *)&cmd_name[cur_len], copy_len);
                g_shell_cb.buf_cur_size += copy_len;
                g_shell_cb.shell_buf_cursor = &g_shell_cb.buf[g_shell_cb.buf_cur_size];
                g_shell_cb.buf[g_shell_cb.buf_cur_size] = '\0';
                inner_shell_reset_line();
                SHELL_PRINT("%s", g_shell_cb.buf);
            }
        } else {
            // 输入已经完整或超过命令名，至少重置显示
            inner_shell_reset_line();
            SHELL_PRINT("%s", g_shell_cb.buf);
        }

        // 更新cur_cmd（符合文档要求）
        if (matched_cmd != NULL) {
            g_shell_cb.cur_cmd = matched_cmd;
        }
    } else {
        SHELL_PRINT("\n");
        for (UINT32 i = 0; i < matched_cnt; i++) {
            CHAR *cmd_name = (CHAR *)keys[i];
            SHELL_PRINT("%s ", cmd_name);
        }
        SHELL_PRINT("\n");
        inner_shell_reset_line();
        SHELL_PRINT("%s", g_shell_cb.buf);
    }

    osz_free(keys);
}

STATIC VOID inner_shell_uarrow_key_do(VOID)
{
    if (g_shell_history.history_has_cmd == 0) {
        return;
    }
    g_shell_history.history_cursor_down_stop = false;
    if (g_shell_history.history_cursor_up_stop) {
        return;
    }
    
    UINT32 current_his_cursor = SHELL_CMD_CURSOR_INVALID;
    if (g_shell_history.history_cursor == SHELL_CMD_CURSOR_INVALID) {
        g_shell_history.history_cursor = (g_shell_history.history_next_cmd_idx == 0) ? (OSZ_CFG_SHELL_HISTORY_CMD_NUM - 1) : (g_shell_history.history_next_cmd_idx - 1);
    } else {
        current_his_cursor = g_shell_history.history_cursor;
        g_shell_history.history_cursor = (g_shell_history.history_cursor == 0) ? (OSZ_CFG_SHELL_HISTORY_CMD_NUM - 1) : (g_shell_history.history_cursor - 1);
    }
    if (g_shell_history.history_cmds[g_shell_history.history_cursor] == NULL || 
        (g_shell_history.history_cursor == g_shell_history.history_next_cmd_idx - 1 && inner_shell_check_equal_in_last_two_char())) {
        g_shell_history.history_cursor_up_stop = true;
        g_shell_history.history_cursor = current_his_cursor;
        return;
    }
    
    inner_shell_get_history_cmd();
    inner_shell_reset_line();
    SHELL_PRINT("%s", g_shell_cb.buf);
}

STATIC VOID inner_shell_darrow_key_do(VOID)
{
    if (g_shell_history.history_has_cmd == 0) {
        return;
    }
    g_shell_history.history_cursor_up_stop = false;
    if (g_shell_history.history_cursor_down_stop) {
        return;
    }
    UINT32 current_his_cursor = SHELL_CMD_CURSOR_INVALID;
    if (g_shell_history.history_cursor == SHELL_CMD_CURSOR_INVALID) {
        g_shell_history.history_cursor = (g_shell_history.history_next_cmd_idx == 0) ? (OSZ_CFG_SHELL_HISTORY_CMD_NUM - 1) : (g_shell_history.history_next_cmd_idx);
        if (g_shell_history.history_cmds[g_shell_history.history_cursor] == NULL) {
            g_shell_history.history_cursor = 0;
        }
    } else {
        current_his_cursor = g_shell_history.history_cursor;
        g_shell_history.history_cursor = (g_shell_history.history_cursor + 1) % OSZ_CFG_SHELL_HISTORY_CMD_NUM;
    }
    
    if (g_shell_history.history_cmds[g_shell_history.history_cursor] == NULL || 
        (g_shell_history.history_cursor == g_shell_history.history_next_cmd_idx && inner_shell_check_equal_in_last_two_char())) {
        g_shell_history.history_cursor_down_stop = true;
        g_shell_history.history_cursor = current_his_cursor;
        return;
    }
    
    inner_shell_get_history_cmd();
    inner_shell_reset_line();
    SHELL_PRINT("%s", g_shell_cb.buf);
}

STATIC VOID inner_shell_larrow_key_do(VOID)
{
    if (g_shell_cb.buf_cur_size == 0) {
        return;
    }
    
    if (g_shell_cb.shell_buf_cursor - g_shell_cb.buf == 0) {
        return;
    }
    
    g_shell_cb.shell_buf_cursor--;
    SHELL_PRINT(SHELL_MV_CURSOR_LEFT);
}

STATIC VOID inner_shell_rarrow_key_do(VOID)
{
    if (g_shell_cb.buf_cur_size == 0) {
        return;
    }
    
    if (g_shell_cb.shell_buf_cursor - g_shell_cb.buf == g_shell_cb.buf_cur_size) {
        return;
    }
    
    g_shell_cb.shell_buf_cursor++;
    SHELL_PRINT(SHELL_MV_CURSOR_RIGHT);
}

STATIC VOID inner_shell_deal_switch_phase()
{
    if (g_shell_cb.shell_cur_char == SHELL_SPECIAL_CHAR_DEL) {
        g_shell_cb.shell_state = SHELL_STATE_NONE;
        return inner_shell_back_key_do();
    } else if (g_shell_cb.shell_cur_char == SHELL_SPECIAL_CHAR_HT) {
        g_shell_cb.shell_state = SHELL_STATE_NONE;
        return inner_shell_tab_key_do();
    } else if (g_shell_cb.shell_cur_char == SHELL_SPECIAL_CHAR_CR) {
        g_shell_cb.shell_state = SHELL_STATE_PARSE;
        return;
    } else if (g_shell_cb.shell_cur_char == SHELL_SPECIAL_CHAR_ESC) {
        g_shell_cb.shell_state = SHELL_STATE_SWITCH;
        UINT32 ret = shell_read_fifo();
        if (ret != SHELL_FIFO_READ_VALID) {
            g_shell_cb.shell_state = SHELL_STATE_ERR;
            g_shell_cb.shell_err_code = SHELL_FIFO_READ_ERR;
        }
        return;
    } else if (g_shell_cb.shell_cur_char == SHELL_SPECIAL_CHAR_LSB) {
        g_shell_cb.shell_state = SHELL_STATE_SWITCH;
        UINT32 ret = shell_read_fifo();
        if (ret != SHELL_FIFO_READ_VALID) {
            g_shell_cb.shell_state = SHELL_STATE_ERR;
            g_shell_cb.shell_err_code = SHELL_FIFO_READ_ERR;
        }
        return;
    } else if (g_shell_cb.shell_cur_char == SHELL_SPECIAL_CHAR_A) {
        g_shell_cb.shell_state = SHELL_STATE_NONE;
        return inner_shell_uarrow_key_do();
    } else if (g_shell_cb.shell_cur_char == SHELL_SPECIAL_CHAR_B) {
        g_shell_cb.shell_state = SHELL_STATE_NONE;
        return inner_shell_darrow_key_do();
    } else if (g_shell_cb.shell_cur_char == SHELL_SPECIAL_CHAR_C) {
        g_shell_cb.shell_state = SHELL_STATE_NONE;
        return inner_shell_rarrow_key_do();
    } else if (g_shell_cb.shell_cur_char == SHELL_SPECIAL_CHAR_D) {
        g_shell_cb.shell_state = SHELL_STATE_NONE;
        return inner_shell_larrow_key_do();
    }
    return;
}

STATIC VOID inner_shell_deal_parse_phase()
{
    CHAR name[SHELL_CMD_KEY_LEN_MAX] = { 0 };
    CHAR **args = NULL;
    CHAR *buf_ptr = g_shell_cb.buf;
    CHAR *buf_end = g_shell_cb.buf + g_shell_cb.buf_cur_size;
    inner_shell_record_history_cmd();
    inner_shell_change_space_to_zero();
    if (strlen(g_shell_cb.buf) >= SHELL_CMD_KEY_LEN_MAX) {
        g_shell_cb.shell_state = SHELL_STATE_ERR;
        g_shell_cb.shell_err_code = SHELL_CMD_KEY_OVER_LEN_ERR;
        memset(g_shell_cb.buf, 0, g_shell_cb.shell_capcity);
        return;
    }

    UINT32 cmd_name_len = strlen(g_shell_cb.buf);
    memcpy((VOID *)name, (VOID *)buf_ptr, cmd_name_len);
    buf_ptr += cmd_name_len + 1;

    DLINK_NODE *iter = NULL;
    CMD_NODE *cmd = NULL;
    DLINK_FOREACH(iter, &(g_cmd_head.list)) {
        cmd = STRUCT_ENTRY(CMD_NODE, list, iter);
        if (strncmp(cmd->cmd_name, name, strlen(cmd->cmd_name)) == 0) {
            break;
        }
    }
    if (iter != &(g_cmd_head.list)) {
        if (cmd->max_argc != 0) {
            args = osz_zalloc(sizeof(CHAR *) * cmd->max_argc);
            for (;(buf_ptr < buf_end); buf_ptr += (strlen(buf_ptr) + 1)) {
                if (cmd->cur_argc < cmd->max_argc) {
                    args[cmd->cur_argc] = buf_ptr;
                }
                cmd->cur_argc++;
            }
        }
        cmd->args = args;
    } else {
        cmd = NULL;
    }
    g_shell_cb.cur_cmd = cmd;
    g_shell_cb.shell_state = SHELL_STATE_EXC;
}

STATIC VOID inner_shell_deal_exc_phase()
{
    g_shell_cb.shell_state = SHELL_STATE_NONE;
    CMD_NODE *cmd = g_shell_cb.cur_cmd;
    if (cmd != NULL) {
        cmd->cmd_func(cmd->cur_argc, cmd->args);
    } else {
        if (g_shell_cb.buf_cur_size != 0) {
            // 提取命令名（第一个空格前的部分）
            CHAR cmd_name[SHELL_CMD_KEY_LEN_MAX] = {0};
            UINT32 i = 0;
            for (; i < g_shell_cb.buf_cur_size && i < SHELL_CMD_KEY_LEN_MAX - 1; i++) {
                if (g_shell_cb.buf[i] == ' ' || g_shell_cb.buf[i] == '\0') {
                    break;
                }
                cmd_name[i] = g_shell_cb.buf[i];
            }
            cmd_name[i] = '\0';
            SHELL_PRINT("\n%s: No such command.",cmd_name);
        }
    }
    
    memset(g_shell_cb.buf, 0, g_shell_cb.shell_capcity);
    g_shell_cb.buf_cur_size = 0;
    g_shell_cb.shell_buf_cursor = g_shell_cb.buf;
    g_shell_history.history_cursor = SHELL_CMD_CURSOR_INVALID;
    g_shell_history.history_cursor_up_stop = false;
    g_shell_history.history_cursor_down_stop = false;
    if (cmd != NULL && cmd->args != NULL) {
        osz_free(cmd->args);
        cmd->args = NULL;
        cmd->cur_argc = 0;
    }
}

STATIC VOID inner_shell_deal_err_phase()
{
    memset(g_shell_cb.buf, 0, g_shell_cb.shell_capcity);
    g_shell_cb.buf_cur_size = 0;
    g_shell_cb.shell_err_code = '\0';
    g_shell_cb.shell_buf_cursor = g_shell_cb.buf;
    g_shell_cb.shell_state = SHELL_STATE_NONE;
}

STATIC UINT32 inner_shell_check_params(CMD_PARAMS *params)
{
    if (strlen(params->cmd_name) == 0) {
        return SHELL_PARAMS_NAME_INVALID_ERR;
    }
    if (params->cmd_func == NULL) {
        return SHELL_PARAMS_CALLBACK_INVALID_ERR;
    }
    return OS_OK;
}

VOID shell_register_cmd(CMD_PARAMS *params)
{
    ASSERT(params);
    if (inner_shell_check_params(params) != OS_OK) {
        return;
    }
    CMD_NODE *cmd = (CMD_NODE *)osz_zalloc(sizeof(CMD_NODE));
    cmd->max_argc = params->argc;
    cmd->cmd_func = params->cmd_func;
    cmd->cmd_name = params->cmd_name;
    dlink_insert_tail(&(g_cmd_head.list), &(cmd->list));
}

VOID shell_loop(VOID)
{
    inner_shell_reset_line();
    while (TRUE) {
        switch (g_shell_cb.shell_state) {
            case SHELL_STATE_NONE:
                if (!fifo_is_empty(g_shell_cb.fifo)) {
                    g_shell_cb.shell_state = SHELL_STATE_GET;
                } else {
                    osz_msleep(20);
                }
                break;
            case SHELL_STATE_GET:
                inner_shell_deal_get_phase();
                break;
            case SHELL_STATE_SWITCH:
                inner_shell_deal_switch_phase();
                break;
            case SHELL_STATE_PARSE:
                inner_shell_deal_parse_phase();
                break;
            case SHELL_STATE_EXC:
                inner_shell_deal_exc_phase();
                SHELL_PRINT("\n");
                inner_shell_reset_line();
                break;
            case SHELL_STATE_ERR:
                inner_shell_deal_err_phase();
                SHELL_PRINT("err-code: %#x\n", g_shell_cb.shell_err_code);
                SHELL_PRINT("\n");
                inner_shell_reset_line();
                break;
            default:
                break;
        }
    }
}

SHELL_STATE shell_get_state(VOID)
{
    return g_shell_cb.shell_state;
}

VOID shell_set_state(SHELL_STATE state)
{
    g_shell_cb.shell_state = state;
}

VOID shell_write_fifo(CHAR c)
{
    fifo_write(g_shell_cb.fifo, (VOID *)(&c), 1, FIFO_WRITE_STOP);
}

UINT32 shell_read_fifo(VOID)
{
    CHAR c = 0;
    UINT32 cnt = fifo_read(g_shell_cb.fifo, &c, 1);
    g_shell_cb.shell_cur_char = c;
    return cnt;
}
