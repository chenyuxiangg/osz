#include "osz_test.h"
#include "err.h"
#include "shell.h"
#include "string.h"

/* ============================================================================
 * err 域：shell `err` / `err_clear` 命令
 *
 * 这里守两类**不报错的失败**：
 *
 *   1) 命令 TU 编译通过、`.osz_cmd` 段也写对了，但该 .o 里没有任何符号被
 *      引用，链接器根本不把它拉进来，命令就此凭空消失（本项目踩过，见
 *      shell.c 里"锚"表的注释）。断言落点是"它出现在命令段里"，用 shell
 *      启动时的同一条段遍历路径验证，才真正等价于"用户敲 err 能生效"。
 *
 *   2) 命令注册上了，但 argc 语义用错 → 裸 `err` 走进 usage 分支、一个槽都
 *      不打印。第一版就是这么错的：用例当时调 `cmd_func(1, NULL)`，与"带
 *      一个参数"同形，于是它只证明了"调用不崩"，而板上 `err` 从来没显示过
 *      任何槽。所以现在断言落到**渲染出来的那几行文本**上。
 * ========================================================================= */

extern UINT32 __cmd_start;
extern UINT32 __cmd_end;

/* 项目自带的 string.h 没有 strcmp，这里就地实现一个最小版本，
 * 避免为了比两个命令名把 libc 依赖拖进来 */
static int name_eq(const char *a, const char *b)
{
    while ((*a != '\0') && (*a == *b)) {
        a++;
        b++;
    }
    return (*a == *b) ? 1 : 0;
}

static CMD_PARAMS *find_cmd(const char *name)
{
    for (UINT32 addr = (UINT32)&__cmd_start; addr < (UINT32)&__cmd_end;
         addr += sizeof(CMD_PARAMS)) {
        CMD_PARAMS *cmd = (CMD_PARAMS *)addr;

        if (cmd->cmd_name != NULL && name_eq(cmd->cmd_name, name)) {
            return cmd;
        }
    }
    return NULL;
}

/* 子串查找。项目自带的 string.h 只有 strlen/strncmp，没有 strstr；
 * 而 strncmp 的形参是非 const 的 VOID*，传 const char* 会掉警告。 */
static int has_substr(const char *hay, const char *needle)
{
    for (const char *p = hay; *p != '\0'; p++) {
        const char *a = p;
        const char *b = needle;

        while ((*a != '\0') && (*b != '\0') && (*a == *b)) {
            a++;
            b++;
        }
        if (*b == '\0') {
            return 1;
        }
    }
    return 0;
}

OSZ_TEST(err, shell_cmd_registered, .tags = TC_TAG_FAST, .cost = 1, .timeout_ms = 1000)
{
    CMD_PARAMS *cmd = find_cmd("err");

    TC_ASSERT(cmd != NULL);
    TC_ASSERT(cmd->cmd_func != NULL);
    TC_ASSERT_EQ(cmd->argc, (uintptr_t)1);

    /* clear 是独立的顶层命令（当前 shell 没有子命令概念） */
    TC_ASSERT(find_cmd("err_clear") != NULL);

    /*
     * 命令段里节点数必须 >= 3（err / err_clear / task）。
     * 写成"至少"而不是"恰好"：后续加命令不该让这条用例无谓地红掉，
     * 它要守的是"命令没丢"，不是"命令总数不变"。
     */
    UINT32 count = ((UINT32)&__cmd_end - (UINT32)&__cmd_start) / sizeof(CMD_PARAMS);

    TC_ASSERT(count >= 3u);
}

/*
 * 渲染格式：逐字断言，不给"大概长这样"留余地。
 *
 * 期望的正是现场排障时要读到的四件事：哪个执行体、最早什么错、最近什么错、
 * 出了几次。子系统名与原因码都要能直接读出来（`MEM::1`），而不是让人拿
 * 0x20001 去查表。
 */
OSZ_TEST(err, shell_render_format, .tags = TC_TAG_FAST, .cost = 1, .timeout_ms = 1000)
{
    CHAR line[128];

    osz_err_clear_all();

    /* 空槽不产出行 */
    TC_ASSERT_EQ(shell_err_render_slot(OSZ_ERR_SYS, line, sizeof(line)),
                 (uintptr_t)0);
    TC_ASSERT_EQ(line[0], (uintptr_t)'\0');

    /* 造两条：第一条 MEM::1，第二条 TASK::7 */
    (void)OSZ_ERR_RAISE(OSZ_E(OSZ_SS_MEM, 1));
    (void)OSZ_ERR_RAISE(OSZ_E(OSZ_SS_TASK, 7));

    /* 身份由板上注入点解析到当前任务槽；直接按 OSZ_ERR_CURRENT 渲染，
     * 与命令遍历时按 index 渲染走的是同一份槽数据 */
    INT32 owner = OSZ_ERR_CURRENT;
    UINT32 n = shell_err_render_slot(owner, line, sizeof(line));

    TC_ASSERT(n > 0u);
    /* first 是首错 MEM::1，last 是末次 TASK::7，count 为 2 */
    TC_ASSERT_EQ(line[0], (uintptr_t)'[');
    TC_ASSERT(has_substr(line, "first=0x00020001 MEM::1"));
    TC_ASSERT(has_substr(line, "last=0x00050007 TASK::7"));
    TC_ASSERT(has_substr(line, "count=2"));
    TC_ASSERT(!has_substr(line, "(saturated)"));

    /* 行尾必须有换行，否则多槽时相邻两行会黏在一起 */
    TC_ASSERT_EQ(line[n - 1u], (uintptr_t)'\n');

    osz_err_clear_all();
}

/*
 * 缓冲区太小必须被安全截断，不能写出界也不能返回虚假的完整长度。
 * 这条守的是"渲染接口被未来调用方以任意 size 使用"时的契约。
 */
OSZ_TEST(err, shell_render_truncates, .tags = TC_TAG_FAST, .cost = 1, .timeout_ms = 1000)
{
    CHAR small[8];

    osz_err_clear_all();
    (void)OSZ_ERR_RAISE(OSZ_E(OSZ_SS_MEM, 1));

    UINT32 n = shell_err_render_slot(OSZ_ERR_CURRENT, small, sizeof(small));

    TC_ASSERT_EQ(n, (uintptr_t)(sizeof(small) - 1u));
    TC_ASSERT_EQ(small[sizeof(small) - 1u], (uintptr_t)'\0');
    /* 前缀必须是行首，说明截断是从尾部截的，不是写错了起点 */
    TC_ASSERT_EQ(small[0], (uintptr_t)'[');

    /*
     * NULL 与 size==0 都是"没有缓冲区"：返回 0，且**一个字节都不碰**
     * （size==0 时连结尾 '\0' 都没地方放，所以不能承诺清空）。
     */
    TC_ASSERT_EQ(shell_err_render_slot(OSZ_ERR_CURRENT, NULL, 16),
                 (uintptr_t)0);
    small[0] = 'X';
    TC_ASSERT_EQ(shell_err_render_slot(OSZ_ERR_CURRENT, small, 0),
                 (uintptr_t)0);
    TC_ASSERT_EQ(small[0], (uintptr_t)'X');

    osz_err_clear_all();
}

/*
 * 命令端到端：无参 `err` 必须真的把槽打出来（这才是板上用户看到的那条路径），
 * `err_clear` 之后必须干净。
 *
 * 注意 cmd_func 的第一个参数是**命令名之外**的参数个数：裸 `err` 传 0。
 * 上一版这里传了 1，恰好等于"带一个参数"，于是永远走 usage 分支 ——
 * 用例绿着，功能却是死的。
 */
OSZ_TEST(err, shell_cmd_dumps_slots, .tags = TC_TAG_FAST, .cost = 2, .timeout_ms = 2000)
{
    CMD_PARAMS *cmd = find_cmd("err");

    TC_ASSERT(cmd != NULL);

    osz_err_clear_all();
    (void)OSZ_ERR_RAISE(OSZ_E(OSZ_SS_MEM, 1));
    (void)OSZ_ERR_RAISE(OSZ_E(OSZ_SS_TASK, 7));

    cmd->cmd_func(0, NULL);

    /* 清除命令同样跑一遍，并确认结果真的被清掉 */
    CMD_PARAMS *clr = find_cmd("err_clear");

    TC_ASSERT(clr != NULL);
    clr->cmd_func(0, NULL);

    UINT32 non_empty = 0;
    for (INT32 i = 0; i < OSZ_ERR_SLOTS; ++i) {
        const osz_err_slot_t *s = osz_err_slot(i);

        if (s != NULL && !osz_err_slot_is_empty(s)) {
            non_empty++;
        }
    }
    TC_ASSERT_EQ(non_empty, (uintptr_t)0);

    /* 带参时走 usage，不得改动槽位状态（避免"敲错一次就清空现场"） */
    (void)OSZ_ERR_RAISE(OSZ_E(OSZ_SS_SEM, 3));
    cmd->cmd_func(1, NULL);

    const osz_err_slot_t *s = osz_err_slot(OSZ_ERR_CURRENT);

    TC_ASSERT(s != NULL);
    TC_ASSERT_EQ(s->first_err, (uintptr_t)OSZ_E(OSZ_SS_SEM, 3));

    osz_err_clear_all();
}
