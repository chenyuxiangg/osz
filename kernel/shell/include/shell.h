#ifndef __SHELL_H__
#define __SHELL_H__
#include "menuconfig.h"
#include "comm.h"
#include "dlink.h"
#include "fifo.h"

#define SHELL_BUFFER_MAX_NUM        (0x400)
#define SECTION_STATIC_CMD          __attribute__((section(".osz_cmd")))

#define REGISTER_STATIC_CMD(cmd_, func_, max_argc_) \
CMD_PARAMS cmd_node_##cmd_ SECTION_STATIC_CMD = { \
    .cmd_name = #cmd_, \
    .cmd_func = func_, \
    .argc = max_argc_, \
};

/*
 * 命令回调。**argc 语义是跨模块契约，务必按这一节理解**：
 *
 *   argc  = 命令名**之外**的参数个数。裸 `err` 传 0，`err foo` 传 1。
 *           （由 shell.c 的 parse 阶段逐段计数得出；不要按"含命令名"理解。）
 *   argv  = 参数数组，argv[0] 是第一个参数。**argc==0 时 argv 为 NULL**，
 *           实现必须判空 —— 这里踩过两次：`err` 永远走进 usage 分支、
 *           `task` 直接 strtoul(NULL) 把内核打停（见 bugs.md B023/B024）。
 *
 * REGISTER_STATIC_CMD 的第三个参数是**能接收的参数上限**（max_argc），
 * 不是 argc 的初值。注意 shell 目前只把前 max_argc 个参数写进 argv，
 * 但 cur_argc 会照实累加 —— 所以 argc 可能**大于** argv 里实际可存的个数，
 * 实现里别拿 argc 当数组长度用。
 */
typedef void (*CMD_CALLBACK_FUNC)(UINT32 argc, CHAR *argv[]);

typedef enum {
    SHELL_STATE_NONE = 0,
    SHELL_STATE_GET,
    SHELL_STATE_SWITCH,
    SHELL_STATE_PARSE,
    SHELL_STATE_EXC,
    SHELL_STATE_ERR,
} SHELL_STATE;

typedef struct {
    CHAR *history_cmds[OSZ_CFG_SHELL_HISTORY_CMD_NUM];
    UINT32 history_next_cmd_idx : 8;
    UINT32 history_cursor : 8;
    UINT32 history_has_cmd : 1;
    UINT32 history_max_cmd_len : 7;
    UINT32 history_cursor_up_stop : 1;
    UINT32 history_cursor_down_stop : 1;
    UINT32 reserv : 6;
} CMD_HISTORY;

typedef struct {
    DLINK_NODE          list;
    CHAR               *cmd_name;
    CMD_CALLBACK_FUNC   cmd_func;
    CHAR               **args;
    UINT16              max_argc;
    UINT16              cur_argc;
} CMD_NODE;

typedef struct {
    CHAR               *cmd_name;
    CMD_CALLBACK_FUNC   cmd_func;
    UINT32              argc;
} CMD_PARAMS;

typedef struct {
    CHAR buf[SHELL_BUFFER_MAX_NUM];
    FIFO *fifo;
    UINT32 buf_cur_size : 10;
    UINT32 shell_capcity : 11;
    /*
     * shell_cur_char 与 shell_err_code 原先共用同一个 8 bit 位域 union，这是
     * 旧约定「错误码只有低 8 位」的遗留。错误码改成 (ss << 16) | code 之后，
     * 8 bit 装不下：SHELL_BUFFER_FULL_ERR 会被截成 1（高位静默丢失，编译器
     * 只给 -Woverflow 警告），错误码彻底失真。两者语义无关、代码里也从不
     * 同时读取，所以拆成独立字段 —— 比把位域加宽到 32 bit 更小，也不会
     * 改变 shell_cur_char 的偏移。
     */
    UINT32 shell_cur_char : 8;
    UINT32 shell_err_code;
    UINT32 shell_state : 3;
    CHAR *shell_buf_cursor;
    CMD_NODE *cur_cmd;
    UINT32 shell_pre_input_char : 8;
    UINT32 rev : 24;
} SHELL_CB;

VOID shell_register_cmd(CMD_PARAMS *params);
VOID shell_loop();
SHELL_STATE shell_get_state(VOID);
VOID shell_set_state(SHELL_STATE state);
VOID shell_write_fifo(CHAR c);
UINT32 shell_read_fifo(VOID);

/*
 * `err` 命令的一行渲染（S1.5）。
 *
 * 单独暴露是为了能在板上用例里逐字断言输出格式 —— 直接对着 UART 打印的话，
 * "格式对不对"只能靠人眼看，门禁记不住。空槽/越界槽返回 0 且 buf 被清空。
 * 返回值为写入 buf 的字符数（不含结尾 '\0'）。
 */
UINT32 shell_err_render_slot(INT32 owner, CHAR *buf, UINT32 size);

#endif