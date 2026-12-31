#include "osz_test.h"
#include "mutex.h"
#include "task.h"
#include "mem.h"

/* ============================================================================
 * ipc/mutex 域：完整优先级继承（S2.8b）
 *
 * 经典优先级反转：低优先级 L 持锁，中优先级 M 就绪并抢占，高优先级 H 等锁
 * —— H 被 M 无限期压住，尽管 H 优先级最高。
 *
 * 解法：L 在持锁期间临时升到等待者的最高优先级（生效优先级），
 * 于是 M 抢不过 L、L 尽快跑完临界区；释放锁后 L 必须**回落到 base**。
 *
 * 四条不变量：
 *   I1. pend 时 holder 的生效优先级升到等待者水平（只升不降）；
 *   I2. 多个等待者时按**最高**那个算；
 *   I3. post（无等待者）后生效优先级回落到 base；
 *   I4. 等待者超时退出后，holder 不得留在高位。
 *
 * 【本轮特别约束：用例必须自带清理】
 * 上一版用例没做清理，导致辅助任务卡在锁上、systest 在后续用例挂死 180s。
 * 因此本文件所有用例遵守三条：
 *   a) 等锁只用**有限超时**，绝不用 WAIT_FOREVER（避免无限期挂住）；
 *   b) 每个辅助任务在退出前必须释放锁并进入 sleep 循环，主用例随后删除它；
 *   c) 关键断言只依赖**字段值**，不依赖"谁先被调度"这种时序判据。
 * ========================================================================= */

STATIC osz_hdl_t g_pi_mtx = OSZ_H_NULL;
STATIC volatile uint16_t g_pi_holder_tid = 0xFFFF;
STATIC volatile uint32_t g_pi_holder_holding = 0;
STATIC volatile uint32_t g_pi_prio_while_held = 0xFFFFFFFFu;
STATIC volatile uint32_t g_pi_prio_after_release = 0xFFFFFFFFu;

/*
 * 持锁者：拿锁 → 等主用例来 pend（触发继承）→ 采样自己的生效优先级 →
 * 释放 → 再采样一次 → 睡死等删除。
 *
 * 采样是 I1/I3 的直接证据：不依赖调度顺序，只读字段。
 */
STATIC void_t tc_pi_holder_thread(void_t *arg)
{
    (void)arg;
    g_pi_holder_tid = osz_get_current_tid();

    if (osz_mutex_pend(g_pi_mtx, 0) != OS_OK) {
        while (1) {
            osz_msleep(1);
        }
    }
    g_pi_holder_holding = 1;

    /* 给主用例留出 pend 的时间（等待者挂上后继承就会生效） */
    osz_msleep(3);

    /* I1 证据：此刻（仍有等待者）生效优先级应当被提升了 */
    g_pi_prio_while_held = TASK_PRIORITY(osz_get_current_tid());

    (void)osz_mutex_post(g_pi_mtx);

    /* I3 证据：释放后必须回落到 base */
    g_pi_prio_after_release = TASK_PRIORITY(osz_get_current_tid());

    while (1) {
        osz_msleep(1);
    }
}

OSZ_TEST(ipc, mutex_pi_raise_then_restore, .tags = TC_TAG_FAST, .cost = 3,
         .timeout_ms = 3000)
{
    /*
     * holder 取最低优先级，等待者（本用例任务）必须**比它高**才会触发继承。
     *
     * 注意 TASK_PRIORITY_DEFAULT == OSZ_CFG_TASK_PRI_LOWEST == 31（最低），
     * 所以不能直接把 holder 设成 31 而指望继承发生 —— 本用例任务自己也
     * 是 31，两者同优先级不构成反转。第一版就是因为把 holder 设成 27
     * （比 31 还高）导致"等待者优先级反而更低"、继承根本不触发，
     * 断言看到的是"没被提升"。
     *
     * 正确做法：holder 用最低（31），本用例临时把自己提到 1。
     * 退出前必须调回原值，否则会污染后续用例的调度环境。
     */
    const uint32_t holder_base = OSZ_CFG_TASK_PRI_LOWEST;   /* 最低 */
    const uint32_t self_tid = osz_get_current_tid();
    const uint32_t self_orig_pri = TASK_PRIORITY(self_tid);

    (void)osz_set_task_priotity_by_tid(self_tid, 1u);   /* 成为最高优先级等待者 */

    TC_ASSERT_EQ(osz_mutex_init((uint8_t *)"tcpi", 4, 1, &g_pi_mtx), (uintptr_t)OS_OK);
    TC_ASSERT(g_pi_mtx != OSZ_H_NULL);

    void_t *stack = osz_malloc(0x400);
    TC_ASSERT(stack != NULL);

    uint16_t htid = 0xFFFF;
    g_pi_holder_holding = 0;
    g_pi_prio_while_held = 0xFFFFFFFFu;
    g_pi_prio_after_release = 0xFFFFFFFFu;

    osz_task_params_t params = {
        .name = (int8_t *)"tcpih",
        .stack_attr = STACK_MEM_DYNAMIC,
        .stack_base = (uintptr_t)stack,
        .stack_size = 0x400,
        .priority = holder_base,
        .thread = (task_callback_t)tc_pi_holder_thread,
        .data = NULL,
    };
    TC_ASSERT_EQ(osz_create_task(&htid, &params), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(TASK_BASE_PRIORITY(htid), (uintptr_t)holder_base);

    osz_task_resume(htid);

    /* 等 holder 拿到锁 */
    while (g_pi_holder_holding == 0u) {
        osz_msleep(1);
    }

    /*
     * 主用例（优先级更高）去 pend：锁被占，于是挂进等待队列 → 触发继承。
     * 只用有限超时：若继承实现有问题导致拿不到锁，用例以超时失败，
     * 而不是像上版那样把机器挂死。
     */
    uint32_t ret = osz_mutex_pend(g_pi_mtx, 100);
    TC_ASSERT_EQ(ret, (uintptr_t)OS_OK);   /* holder 释放后把锁交给了我们 */

    /* I1：holder 持锁期间，生效优先级必须比它的 base 更高（数值更小） */
    TC_ASSERT(g_pi_prio_while_held != 0xFFFFFFFFu);
    /* 持锁期间的生效优先级应被提升（数值更小 = 优先级更高） */
    TC_ASSERT(g_pi_prio_while_held < holder_base);

    /* I3：释放后必须精确回落到 base */
    TC_ASSERT_EQ(g_pi_prio_after_release, (uintptr_t)holder_base);
    TC_ASSERT_EQ(TASK_PRIORITY(htid), (uintptr_t)holder_base);
    TC_ASSERT_EQ(TASK_BASE_PRIORITY(htid), (uintptr_t)holder_base);

    TC_ASSERT_EQ(osz_mutex_post(g_pi_mtx), (uintptr_t)OS_OK);

    /* 清理：holder 已释放锁并在 sleep 循环里，可以安全删除 */
    osz_delete_task(htid);
    TC_ASSERT_EQ(osz_mutex_delete(g_pi_mtx), (uintptr_t)OS_OK);
    g_pi_mtx = OSZ_H_NULL;

    /* 必须把自身优先级调回去，否则会污染后续用例的调度环境 */
    (void)osz_set_task_priotity_by_tid(self_tid, self_orig_pri);
    TC_ASSERT_EQ(TASK_PRIORITY(self_tid), (uintptr_t)self_orig_pri);
}

/* ---------------------------------------------------------------------------
 * I4：等待者超时退出后，holder 必须回落到 base
 *
 * 这是 PI 最常见的泄漏点：提升写在 pend 侧，回落只写在 post 侧，
 * 于是"等到超时也没拿到锁"这条路径会把 holder 永久钉在高位。
 * ------------------------------------------------------------------------- */
STATIC osz_hdl_t g_pi4_mtx = OSZ_H_NULL;
STATIC volatile uint32_t g_pi4_holding = 0;

STATIC void_t tc_pi4_holder_thread(void_t *arg)
{
    (void)arg;
    (void)osz_mutex_pend(g_pi4_mtx, 0);
    g_pi4_holding = 1;
    osz_msleep(30);            /* 长期持锁，保证等待者必然超时 */
    (void)osz_mutex_post(g_pi4_mtx);
    while (1) {
        osz_msleep(1);
    }
}

OSZ_TEST(ipc, mutex_pi_timeout_no_priority_leak, .tags = TC_TAG_FAST,
         .cost = 3, .timeout_ms = 3000)
{
    const uint32_t holder_base = OSZ_CFG_TASK_PRI_LOWEST - 3u;

    TC_ASSERT_EQ(osz_mutex_init((uint8_t *)"tcpi4", 5, 1, &g_pi4_mtx), (uintptr_t)OS_OK);

    void_t *stack = osz_malloc(0x400);
    TC_ASSERT(stack != NULL);
    uint16_t htid = 0xFFFF;
    g_pi4_holding = 0;
    osz_task_params_t params = {
        .name = (int8_t *)"tcpi4h",
        .stack_attr = STACK_MEM_DYNAMIC,
        .stack_base = (uintptr_t)stack,
        .stack_size = 0x400,
        .priority = holder_base,
        .thread = (task_callback_t)tc_pi4_holder_thread,
        .data = NULL,
    };
    TC_ASSERT_EQ(osz_create_task(&htid, &params), (uintptr_t)OS_OK);
    osz_task_resume(htid);

    while (g_pi4_holding == 0u) {
        osz_msleep(1);
    }

    /* 极短超时：等不到锁就退出 */
    uint32_t ret = osz_mutex_pend(g_pi4_mtx, 2);
    TC_ASSERT(ret != (uintptr_t)OS_OK);

    /*
     * 关键：我们已放弃等待，holder 必须回到 base。
     * 若停在高位，说明"提升"没有对应的回落路径 —— holder 会一直以高优先级
     * 运行，把同优先级的其它任务饿死，而且没有任何报错。
     */
    TC_ASSERT_EQ(TASK_PRIORITY(htid), (uintptr_t)holder_base);

    osz_delete_task(htid);
    TC_ASSERT_EQ(osz_mutex_delete(g_pi4_mtx), (uintptr_t)OS_OK);
    g_pi4_mtx = OSZ_H_NULL;
}

/* ---------------------------------------------------------------------------
 * 无竞争时不得改变自身优先级（避免"提升"路径误触发）
 * ------------------------------------------------------------------------- */
OSZ_TEST(ipc, mutex_pi_no_contention_keeps_base, .tags = TC_TAG_FAST,
         .cost = 1, .timeout_ms = 2000)
{
    osz_hdl_t mtx = OSZ_H_NULL;
    TC_ASSERT_EQ(osz_mutex_init((uint8_t *)"tcpi5", 5, 1, &mtx), (uintptr_t)OS_OK);

    const uint32_t before = TASK_PRIORITY(osz_get_current_tid());
    const uint32_t base_before = TASK_BASE_PRIORITY(osz_get_current_tid());

    TC_ASSERT_EQ(osz_mutex_pend(mtx, 0), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(TASK_PRIORITY(osz_get_current_tid()), (uintptr_t)before);

    TC_ASSERT_EQ(osz_mutex_post(mtx), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(TASK_PRIORITY(osz_get_current_tid()), (uintptr_t)before);

    /* base 永远不该被继承路径改动 */
    TC_ASSERT_EQ(TASK_BASE_PRIORITY(osz_get_current_tid()), (uintptr_t)base_before);

    TC_ASSERT_EQ(osz_mutex_delete(mtx), (uintptr_t)OS_OK);
}
