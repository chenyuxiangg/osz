#include "osz_test.h"
#include "shell.h"
#include "hook.h"
#include "dfx_task.h"
#include "string.h"

/* ============================================================================
 * dfx 域：`task` 命令不得因为「没带参数」而崩
 *
 * 这是一个只有板上真敲一次命令才会暴露的缺陷：
 *
 *   dfx_get_task_info 原先写的是 `argc > 1 就拒绝`，然后**无条件**解引用
 *   argv[0]。而 shell 的 argc 是"命令名之外的参数个数"，裸 `task` 进来是
 *   argc==0 且 argv==NULL。于是 strtoul(NULL) 直接 load access fault
 *   （实测 mcause=0x5, meval=0），整个内核被打停 —— 用户只是想看看任务列表。
 *
 * 为什么宿主管不了它：宿主单测里没有 shell、没有 .osz_cmd 段，也没有
 * "argv 可能为 NULL" 这个真实契约。所以断言必须落在板上，并且要覆盖
 * 三种调用形态：无参（argc=0）、有参（argc=1）、参数越界。
 *
 * 断言方式：命令实现返回即视为没崩（崩了会走 trap，用例根本到不了下一行）。
 * 这条用例的价值不在"验证输出内容"，而在"验证这条路径不会把系统带走"。
 * ========================================================================= */

/* 记录 hook 输出被调用了几次，用来区分"跑了"和"在循环里空转" */
STATIC UINT32 g_dfx_probe_calls;

STATIC int32_t inner_dfx_probe_print(const char *fmt, ...)
{
    (void)fmt;
    g_dfx_probe_calls++;
}

OSZ_TEST(dfx, task_cmd_no_arg_safe, .tags = TC_TAG_FAST, .cost = 2, .timeout_ms = 2000)
{
    /*
     * 先把 hook 换成探针，否则 dfx 的输出直接打到 UART，会把 runner 的
     * 行协议搅乱（runner 按行解析 [SZTEST] 前缀，多余的空行/表格会被忽略，
     * 但把 4 个任务全打出来仍是无谓的噪声）。用例结束必须还原。
     */
    osz_print_hook_t saved = g_os_hook.print;

    g_os_hook.print = (osz_print_hook_t)inner_dfx_probe_print;
    g_dfx_probe_calls = 0;

    /* ① 裸 `task`：argc=0、argv=NULL —— 就是崩过的那一种 */
    dfx_get_task_info(0, NULL);

    /* ② 显式指定一个任务：argc=1 */
    CHAR *argv_one[1] = { (CHAR *)"0" };

    dfx_get_task_info(1, argv_one);

    /* ③ 越界 task_id 必须被挡掉，而不是读到 g_tasks[] 之外 */
    CHAR *argv_bad[1] = { (CHAR *)"ff" };

    dfx_get_task_info(1, argv_bad);

    /* ④ 参数过多：明确拒绝（不该越界读 argv[1]） */
    dfx_get_task_info(2, argv_one);

    /* 前三种形态至少要产生过输出，否则说明函数被提前 return 掉了，
     * 本用例就退化成"没崩"的空断言 —— 那也会被当成绿。 */
    TC_ASSERT(g_dfx_probe_calls > 0u);

    g_os_hook.print = saved;
}
