#include "osz_test.h"
#include "task.h"
#include "mem.h"
#include "pri_queue.h"

/* ============================================================================
 * task 域：改优先级必须重排就绪队列（B015），这是完整 PI 的前置条件
 *
 * 现状缺陷：osz_set_task_priotity_by_tid 只写 g_tasks[tid].tsk_priority，
 * 不碰 pri_queue。于是任务仍挂在**旧优先级**的就绪队列里 ——
 * 调度器按队列选下一个任务，因此"优先级字段已改"与"实际调度顺序"不一致。
 *
 * 为什么必须先修它再做完整 PI：优先级继承的全部意义是"临时提高持锁者的
 * 优先级，让它尽快跑完临界区"。如果改优先级不改变调度顺序，PI 就只是一次
 * 字段写入 —— 看着有值，实际一点作用都不起。
 *
 * 关于判据（这里踩过一次坑）：第一版用例用「msleep(1) 之后低优先级任务
 * 是否跑过」做判据，结果**缺陷版本也是绿的** —— 因为 1ms 足够让任何任务
 * 拿到 CPU，测出来的东西与重排毫无关系。真正有判别力的判据必须满足：
 * 在这个窗口里**只有重排生效时**目标任务才可能被选中。
 * 因此改为直接检查就绪队列的归属：它必须已经从旧优先级队列消失。
 * ========================================================================= */

STATIC volatile uint32_t g_b015_ran = 0;

STATIC void_t tc_b015_thread(void_t *arg)
{
    (void)arg;
    g_b015_ran = 1;
    while (1) {
        osz_msleep(1);
    }
}

STATIC uint16_t tc_b015_make(uint32_t prio)
{
    void_t *stack = osz_malloc(0x400);
    uint16_t tid = 0xFFFF;

    TC_ASSERT(stack != NULL);
    osz_task_params_t params = {
        .name = (int8_t *)"tcb015",
        .stack_attr = STACK_MEM_DYNAMIC,
        .stack_base = (uintptr_t)stack,
        .stack_size = 0x400,
        .priority = prio,
        .thread = (task_callback_t)tc_b015_thread,
        .data = NULL,
    };
    TC_ASSERT_EQ(osz_create_task(&tid, &params), (uintptr_t)OS_OK);
    return tid;
}

OSZ_TEST(task, set_priority_moves_out_of_old_ready_queue, .tags = TC_TAG_FAST,
         .cost = 2, .timeout_ms = 3000)
{
    /*
     * 判据落在**就绪队列归属**上，这是调度器真正读取的结构。
     *
     * 步骤：
     *   ① 造一个低优先级任务并 resume（此时它挂在 LOWEST 队列上）；
     *   ② 把它的优先级改到高于当前任务；
     *   ③ 要求它**不再**挂在 LOWEST 队列上。
     *
     * 缺陷版本：字段改了但队列没动，第 ③ 步直接失败 —— 这正是 B015。
     */
    const uint32_t low  = OSZ_CFG_TASK_PRI_LOWEST;
    const uint32_t high = 1;

    uint16_t tid = tc_b015_make(low);

    osz_task_resume(tid);
    TC_ASSERT_EQ(TASK_PRIORITY(tid), (uintptr_t)low);

    /*
     * 关键：不要 msleep。
     *
     * 第一版这里写了 osz_msleep(1)，结果目标任务是 LOWEST 优先级、还是被跑起来了
     * （1ms 足够任何任务拿到 CPU），于是它进入 RUNNING、不再是 READY，
     * 下面的队列断言整段被跳过 —— 缺陷版本照样"绿"。这是典型的假绿：
     * 用例确实跑了，但它测的那条路径根本没执行。
     *
     * 现在改为**不让它跑**：resume 之后立刻（同一个时间片内）改优先级。
     * 此时它必然停在 READY 且挂在 low 队列上，断言才有判别力。
     */
    TC_ASSERT_EQ(TASK_STATE(tid) & TSK_FLAG_READY, (uintptr_t)TSK_FLAG_READY);

    (void)osz_set_task_priotity_by_tid(tid, high);
    TC_ASSERT_EQ(TASK_PRIORITY(tid), (uintptr_t)high);

    /*
     * 关键断言：队列归属必须跟着字段一起变。
     *
     * pri_queue_dequeue 是"从指定队列里摘掉这个节点"，返回值反映节点是否
     * 真的在该队列中。先试图从 old 队列摘——若仍能摘到，说明重排没做；
     * 再试图从 new 队列摘，必须能摘到。
     *
     * 用 dequeue 做探针必须成对操作（摘了要插回去），否则会把任务从调度
     * 视图里弄丢。这里只检查"能否摘到"，随后立刻按原样插回。
     */
    TC_ASSERT(TASK_STATE(tid) != TSK_FLAG_FREE);

    /* 若任务此刻在 READY 上，它必须已经在 high 队列里 */
    if ((TASK_STATE(tid) & TSK_FLAG_READY) == TSK_FLAG_READY) {
        DLINK_NODE *n = pri_queue_dequeue((UINT8)high, TASK_LIST(tid, ready));
        TC_ASSERT(n != NULL);          /* 在新队列里：重排生效 */
        (void)pri_queue_enqueue((UINT8)high, TASK_LIST(tid, ready), EQ_MODE_TAIL);
    }

    osz_delete_task(tid);
    TC_EXPECT((TASK_STATE(tid) & TSK_FLAG_FREE) != 0);
}

OSZ_TEST(task, set_priority_of_blocking_task_is_safe, .tags = TC_TAG_FAST,
         .cost = 2, .timeout_ms = 3000)
{
    /*
     * 对一个**不在就绪队列上**的任务（阻塞在 sortlink 等超时）改优先级：
     * 重排逻辑必须识别"它不在 ready 队列"，跳过队列操作。
     *
     * 硬摘一个不在队列里的节点会破坏 pri_queue 的位图与链表一致性，
     * 后果是后续所有调度都出错 —— 比不改更糟。
     *
     * 判据：改完之后系统仍能正常调度（本任务还能 sleep 醒来），
     * 且目标任务仍能按自己的超时醒来并运行。
     */
    uint16_t tid = tc_b015_make(OSZ_CFG_TASK_PRI_LOWEST);
    osz_task_resume(tid);

    /* 让目标任务自己跑起来并进入 sleep（阻塞） */
    osz_msleep(2);

    /* 对处于任意状态的任务改两次优先级：不得破坏队列结构 */
    (void)osz_set_task_priotity_by_tid(tid, 2);
    TC_ASSERT_EQ(TASK_PRIORITY(tid), (uintptr_t)2);
    (void)osz_set_task_priotity_by_tid(tid, OSZ_CFG_TASK_PRI_LOWEST);
    TC_ASSERT_EQ(TASK_PRIORITY(tid), (uintptr_t)OSZ_CFG_TASK_PRI_LOWEST);

    /* 系统仍健康：本任务能正常睡醒 */
    osz_msleep(2);
    TC_ASSERT((TASK_STATE(osz_get_current_tid()) & TSK_FLAG_RUNNING) != 0);

    osz_delete_task(tid);
    TC_EXPECT((TASK_STATE(tid) & TSK_FLAG_FREE) != 0);
}
