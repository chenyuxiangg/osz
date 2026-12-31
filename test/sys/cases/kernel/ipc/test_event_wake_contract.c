#include "osz_test.h"
#include "event.h"
#include "task.h"
#include "inner_task_err.h"
#include "mem.h"

/* ============================================================================
 * ipc/event 域：唤醒语义与 CLEAN 契约（S2.7c）
 *
 * 定契约之前，这里有两处"未定义行为"（event.c 原有两处 TODO）：
 *   1. 被唤醒的读方分不清自己是"等到了事件"还是"超时醒的"；
 *   2. CLEAN 谁清、何时清没有约定，写方与读方交错时可能清两次或漏清。
 *
 * 根因很具体：`osz_task_wait` 的返回值**完全由 timeout 参数决定**，与实际
 * 发生了什么无关（WAIT_FOREVER 恒返回 WAKE_UP_ERR，有限超时恒返回 TIMEOUT_ERR）。
 * 所以"看返回值判断是否等到事件"这条路根本走不通。
 *
 * 本文件锁定的契约：
 *   C1. 只有**唤醒后重新确认事件条件成立**才返回 OS_OK，且返回的
 *       `*outter` 就是本次交付的位；
 *   C2. 条件不成立（真超时/伪唤醒）返回 TASK_WAIT_TIMEOUT_ERR，`*outter` 为 0；
 *   C3. CLEAN 只清**本次交付的那些位**，写方永不清位；
 *   C4. 等待期间对象被删除 → 当作超时返回，绝不读已失效的槽。
 *
 * 之前 26 条板上用例里**没有一条**覆盖"有限超时 + 事件提前满足"这条路径
 * （现有用例全用 timeout=0），所以 C1 原先的实现错误一直没被发现。
 * ========================================================================= */

#define TC_EV_WAITER_PRIO   (TASK_PRIORITY_DEFAULT)
#define TC_EV_WRITER_PRIO   (TASK_PRIORITY_DEFAULT - 1)

STATIC osz_hdl_t g_ev2_ecb = OSZ_H_NULL;
STATIC volatile uint32_t g_ev2_write_mask = 0;
STATIC volatile uint32_t g_ev2_writer_done = 0;

/* 辅助任务：稍等一拍再写指定的事件位 */
STATIC void_t tc_ev2_writer_thread(void_t *arg)
{
    (void)arg;
    osz_msleep(2);
    osz_events_write(g_ev2_ecb, g_ev2_write_mask);
    g_ev2_writer_done = 1;
    while (1) {
        osz_msleep(1);
    }
}

STATIC uint16_t tc_ev2_spawn_writer(uint32_t mask)
{
    void_t *stack = osz_malloc(0x400);
    uint16_t tid = 0xFFFF;

    TC_ASSERT(stack != NULL);
    g_ev2_write_mask = mask;
    g_ev2_writer_done = 0;

    osz_task_params_t params = {
        .name = (int8_t *)"tcev2w",
        .stack_attr = STACK_MEM_DYNAMIC,
        .stack_base = (uintptr_t)stack,
        .stack_size = 0x400,
        .priority = TC_EV_WRITER_PRIO,
        .thread = (task_callback_t)tc_ev2_writer_thread,
        .data = NULL,
    };
    TC_ASSERT_EQ(osz_create_task(&tid, &params), (uintptr_t)OS_OK);
    osz_task_resume(tid);
    return tid;
}

/* ---------------------------------------------------------------------------
 * C1 最关键的一条：**有限超时**下被事件唤醒，必须返回 OK 并交付事件位
 *
 * 这正是旧实现坏掉、且从未被任何用例覆盖的路径。
 * ------------------------------------------------------------------------- */
OSZ_TEST(ipc, event_finite_timeout_delivers_event, .tags = TC_TAG_FAST, .cost = 3,
         .timeout_ms = 3000)
{
    uint32_t out = 0;
    uint16_t writer_tid;

    TC_ASSERT_EQ(osz_events_init(NULL, 0, &g_ev2_ecb), (uintptr_t)OS_OK);
    TC_ASSERT(g_ev2_ecb != OSZ_H_NULL);

    writer_tid = tc_ev2_spawn_writer(0x4);

    /*
     * 关键：timeout 是**有限的**（50ms），而事件会在约 2ms 后被写入。
     * 旧实现在这里返回 TASK_WAIT_TIMEOUT_ERR 且 out 为 0 —— 事件明明来了，
     * 调用方却被告知超时。
     */
    uint32_t ret = osz_events_read(g_ev2_ecb, 0x4,
                                   (osz_events_op_t)(EVENT_FLAG_OR | EVENT_FLAG_CLEAN),
                                   50, &out);

    TC_ASSERT_EQ(ret, (uintptr_t)OS_OK);
    TC_EXPECT(g_ev2_writer_done == 1u);
    /* 交付的正是被写入的那一位 */
    TC_ASSERT_EQ(out, (uintptr_t)0x4);

    /* C3：CLEAN 已把该位清掉——再读（非阻塞）应当拿不到 */
    uint32_t out2 = 0xFFFF;
    TC_ASSERT(osz_events_read(g_ev2_ecb, 0x4,
                              (osz_events_op_t)(EVENT_FLAG_OR | EVENT_FLAG_CLEAN),
                              0, &out2) != (uintptr_t)OS_OK);

    osz_delete_task(writer_tid);
    TC_ASSERT_EQ(osz_events_delete(g_ev2_ecb), (uintptr_t)OS_OK);
    g_ev2_ecb = OSZ_H_NULL;
}

/* ---------------------------------------------------------------------------
 * C2：真超时必须返回 TIMEOUT 且 out 为 0（不能把"没等到"报成 OK）
 * ------------------------------------------------------------------------- */
OSZ_TEST(ipc, event_real_timeout_reports_timeout, .tags = TC_TAG_FAST, .cost = 2,
         .timeout_ms = 3000)
{
    uint32_t out = 0xDEADBEEF;

    TC_ASSERT_EQ(osz_events_init(NULL, 0, &g_ev2_ecb), (uintptr_t)OS_OK);

    /* 没有任何写入者，5ms 后必然超时 */
    uint32_t ret = osz_events_read(g_ev2_ecb, 0x1,
                                   (osz_events_op_t)(EVENT_FLAG_OR | EVENT_FLAG_CLEAN),
                                   5, &out);

    TC_ASSERT_EQ(ret, (uintptr_t)TASK_WAIT_TIMEOUT_ERR);
    /* 超时时必须把出参清零，绝不能留一个看起来像"读到了"的旧值 */
    TC_ASSERT_EQ(out, (uintptr_t)0);

    /* 超时之后任务仍可正常调度（不能在半路丢任务） */
    osz_msleep(1);
    TC_ASSERT((TASK_STATE(osz_get_current_tid()) & TSK_FLAG_RUNNING) != 0);

    TC_ASSERT_EQ(osz_events_delete(g_ev2_ecb), (uintptr_t)OS_OK);
    g_ev2_ecb = OSZ_H_NULL;
}

/* ---------------------------------------------------------------------------
 * C3：CLEAN 只清交付的位，别的位必须保留
 *
 * 如果 CLEAN 实现成"清 event_set 全部"或"清整个 field.events"，
 * 并发写入的其它位会被误清 —— 那是不可恢复的事件丢失。
 * ------------------------------------------------------------------------- */
OSZ_TEST(ipc, event_clean_only_clears_delivered_bits, .tags = TC_TAG_FAST, .cost = 1,
         .timeout_ms = 2000)
{
    uint32_t out = 0;

    TC_ASSERT_EQ(osz_events_init(NULL, 0, &g_ev2_ecb), (uintptr_t)OS_OK);

    /* 先写两位：0x1 与 0x8 */
    TC_ASSERT_EQ(osz_events_write(g_ev2_ecb, 0x1), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(osz_events_write(g_ev2_ecb, 0x8), (uintptr_t)OS_OK);

    /* 只读 0x1 并 CLEAN：交付 0x1，且只清 0x1 */
    TC_ASSERT_EQ(osz_events_read(g_ev2_ecb, 0x1,
                                 (osz_events_op_t)(EVENT_FLAG_OR | EVENT_FLAG_CLEAN),
                                 0, &out), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(out, (uintptr_t)0x1);

    /* 0x8 必须还在 */
    uint32_t out2 = 0;
    TC_ASSERT_EQ(osz_events_read(g_ev2_ecb, 0x8,
                                 (osz_events_op_t)(EVENT_FLAG_OR | EVENT_FLAG_CLEAN),
                                 0, &out2), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(out2, (uintptr_t)0x8);

    /* 两位都已被各自取走，现在应当都读不到 */
    uint32_t out3 = 0xFFFF;
    TC_ASSERT(osz_events_read(g_ev2_ecb, 0x9,
                              (osz_events_op_t)(EVENT_FLAG_OR), 0, &out3) != (uintptr_t)OS_OK);

    TC_ASSERT_EQ(osz_events_delete(g_ev2_ecb), (uintptr_t)OS_OK);
    g_ev2_ecb = OSZ_H_NULL;
}

/* ---------------------------------------------------------------------------
 * AND 语义：必须**全部**位到齐才算满足，且超时时不交付部分位
 * ------------------------------------------------------------------------- */
OSZ_TEST(ipc, event_and_waits_for_all_bits, .tags = TC_TAG_FAST, .cost = 1,
         .timeout_ms = 2000)
{
    uint32_t out = 0xDEADBEEF;

    TC_ASSERT_EQ(osz_events_init(NULL, 0, &g_ev2_ecb), (uintptr_t)OS_OK);

    /* 只写 0x1，但要求 AND 0x1|0x2 */
    TC_ASSERT_EQ(osz_events_write(g_ev2_ecb, 0x1), (uintptr_t)OS_OK);

    TC_ASSERT_EQ(osz_events_read(g_ev2_ecb, 0x3,
                                 (osz_events_op_t)(EVENT_FLAG_AND | EVENT_FLAG_CLEAN),
                                 0, &out), (uintptr_t)EVENT_READ_NO_WAIT_ERR);
    /* AND 不满足时不得交付部分位，也不得清位 */
    TC_ASSERT_EQ(out, (uintptr_t)0);

    /* 补齐 0x2 后 AND 满足 */
    TC_ASSERT_EQ(osz_events_write(g_ev2_ecb, 0x2), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(osz_events_read(g_ev2_ecb, 0x3,
                                 (osz_events_op_t)(EVENT_FLAG_AND | EVENT_FLAG_CLEAN),
                                 0, &out), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(out, (uintptr_t)0x3);

    TC_ASSERT_EQ(osz_events_delete(g_ev2_ecb), (uintptr_t)OS_OK);
    g_ev2_ecb = OSZ_H_NULL;
}
