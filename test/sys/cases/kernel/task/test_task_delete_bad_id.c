#include "osz_test.h"
#include "task.h"
#include "inner_task_err.h"
#include "mem.h"

/* ============================================================================
 * task 域：osz_delete_task 的入参校验分支必须归还中断锁
 *
 * 背景：osz_delete_task 进来就 TASK_INT_LOCK 保存并清掉 mstatus.MIE，
 * 而 ARCH_INT_UNLOCK 是把保存的 mstatus 整个写回去。两个提前 return
 * （task_id 越界、task_id 已经是 FREE）漏了解锁，等于把中断永久关掉：
 * 调用之后 tick 不再进，任何 osz_msleep 都不再醒来，系统表现为静默死机，
 * 而且现场看不出任何 trap —— 只会看到 idle 在 wfi 空转。
 *
 * 本用例把这两条 early-return 都走一遍，然后要求「还能睡觉」：
 * osz_msleep 依赖 tick 中断唤醒，能返回就证明中断没被关死。
 * 若回归，用例会挂死，由 runner 的超时兜底暴露，而不是静默通过。
 * ========================================================================= */

STATIC void_t tc_dbi_sleep_thread(void_t *arg)
{
    (void)arg;
    while (1) {
        osz_msleep(1);
    }
}

OSZ_TEST(task, delete_bad_id_keeps_irq, .tags = TC_TAG_FAST, .cost = 2)
{
    uint16_t tid = 0xFFFF;
    void_t *stack = osz_malloc(0x400);

    TC_ASSERT(stack != NULL);

    /* 1) 越界 task_id：走第一个 early return */
    osz_delete_task((uint16_t)OSZ_CFG_TASK_LIMIT);

    /* 2) 已 FREE 的 task_id：走第二个 early return */
    osz_task_params_t params = {
        .name = (int8_t *)"tcdbi",
        .stack_attr = STACK_MEM_DYNAMIC,
        .stack_base = (uintptr_t)stack,
        .stack_size = 0x400,
        .priority = TASK_PRIORITY_DEFAULT - 1,
        .thread = (task_callback_t)tc_dbi_sleep_thread,
        .data = NULL,
    };

    TC_ASSERT_EQ(osz_create_task(&tid, &params), (uintptr_t)OS_OK);
    osz_delete_task(tid);                 /* 正常删除 */
    TC_ASSERT((TASK_STATE(tid) & TSK_FLAG_FREE) != 0);
    osz_delete_task(tid);                 /* 二次删除 → early return */

    /* 关键断言：走过这两条路径后，tick 中断仍然活着。
     * 中断被关死的话下面这次 osz_msleep 永远不返回，用例挂死。 */
    osz_msleep(2);

    TC_ASSERT((TASK_STATE(osz_get_current_tid()) & TSK_FLAG_RUNNING) != 0);
    osz_msleep(1);
    TC_ASSERT((TASK_STATE(osz_get_current_tid()) & TSK_FLAG_RUNNING) != 0);
}
