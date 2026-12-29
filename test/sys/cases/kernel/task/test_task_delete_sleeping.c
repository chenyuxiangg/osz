#include "osz_test.h"
#include "task.h"
#include "inner_task_err.h"
#include "mem.h"

/* ============================================================================
 * task 域：删除「正在睡眠」的任务时，必须把它从 sortlink 超时链上摘掉
 *
 * 背景：osz_delete_task 对 BLOCKING 任务的清理只清标志位，不摘 sortlink，
 * 紧接着就把动态栈 osz_free 掉。定时器到期后 inner_task_check_timeout 仍会
 * 走到这条已释放任务：改它的 tsk_state、按它的 tsk_priority 入 ready 队列，
 * 于是优先级越界 + 已释放内存被写。
 *
 * 更隐蔽的一条：事件/信号量带超时等待的任务状态是 PENDING|BLOCKING=0x18，
 * 而 osz_delete_task 用 switch (TASK_STATE) 精确匹配，0x18 两个 case 都不中，
 * 走 default 完全跳过清理 —— pend_list 与 sortlink 同时残留。
 *
 * 本用例覆盖前者：删掉一个正在睡的短超时任务，再睡过它的超时点，检查
 *   - 该任务状态仍为 FREE（没被 timer 复活成 READY）；
 *   - 当前任务状态正常、能继续被调度（没被越界优先级搞坏 ready 队列）；
 *   - 期间没有触发 trap（由 harness 的断言计数/完成哨兵兜底）。
 * ========================================================================= */

STATIC void_t tc_del_sleep_thread(void_t *arg)
{
    (void)arg;
    /* 睡够久，保证删除发生时它一定在 sortlink 上。
     * 数值刻意压小：sim 后端 1 条指令 == 1ns、总预算 30M 条（约 30ms 客态时间），
     * 用例整体睡眠要远小于这个量级，否则会「预算耗尽」被误判成卡死。 */
    osz_msleep(4);
    /* 正常情况下走不到这里（主用例会先把它删掉） */
}

OSZ_TEST(task, delete_sleeping, .tags = TC_TAG_FAST, .cost = 2)
{
    uint16_t tid = 0xFFFF;
    void_t *stack = osz_malloc(0x400);

    TC_ASSERT(stack != NULL);

    osz_task_params_t params = {
        .name = (int8_t *)"tcdelslp",
        .stack_attr = STACK_MEM_DYNAMIC,
        .stack_base = (uintptr_t)stack,
        .stack_size = 0x400,
        .priority = TASK_PRIORITY_DEFAULT - 1,
        .thread = (task_callback_t)tc_del_sleep_thread,
        .data = NULL,
    };

    TC_ASSERT_EQ(osz_create_task(&tid, &params), (uintptr_t)OS_OK);
    osz_task_resume(tid);

    /* 让新任务先跑起来并进入 sleep（它优先级更高，会立刻抢到 CPU） */
    osz_msleep(1);

    /* 此刻它应在 BLOCKING（睡着），删除时会把 4ms 的 sortlink 残留下来 */
    TC_ASSERT((TASK_STATE(tid) & TSK_FLAG_BLOCKING) != 0);

    osz_delete_task(tid);
    TC_ASSERT((TASK_STATE(tid) & TSK_FLAG_FREE) != 0);

    /* 越过它原来的 4ms 超时点：修前 timer 会把已释放的任务塞进 ready 队列 */
    osz_msleep(6);

    /* 关键断言：它没有被定时器复活 */
    TC_ASSERT_EQ((TASK_STATE(tid) & (TSK_FLAG_READY | TSK_FLAG_RUNNING | TSK_FLAG_BLOCKING)),
                 (uintptr_t)0);

    /* 系统仍然可调度 */
    TC_ASSERT((TASK_STATE(osz_get_current_tid()) & TSK_FLAG_RUNNING) != 0);
    osz_msleep(1);
    TC_ASSERT((TASK_STATE(osz_get_current_tid()) & TSK_FLAG_RUNNING) != 0);
}
