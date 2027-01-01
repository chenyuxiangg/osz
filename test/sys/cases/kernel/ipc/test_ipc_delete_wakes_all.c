#include "osz_test.h"
#include "sem.h"
#include "object.h"
#include "task.h"
#include "mem.h"
#include "inner_task_err.h"

/* ============================================================================
 * ipc 域：[B017] 删除带多个等待者的 IPC 时，必须唤醒**全部**等待者
 *
 * 缺陷：osz_sem_delete / osz_events_delete / osz_mutex_delete 都用
 * `DLINK_FOREACH(pos, &pend_list)` 遍历，而循环体里的 osz_task_wake 会把当前
 * 节点从同一链表摘下，dlink_del_node 随即把 pos->next 置 NULL；DLINK_FOREACH
 * 的条件立刻读到 NULL，循环结束。于是只有**第一个**等待者被唤醒，第二个及
 * 之后永久停在 PENDING —— 既不被唤醒，也因为 WAIT_FOREVER 没有超时兜底。
 *
 * 危害：删除信号量后，等待者永久消失且不报错，属于典型的静默失败（S1）。
 * 另外这条也是「改 dlink 语义的连带风险」取证：现阶段是靠 dlink_del_node 置
 * NULL 这个偶然行为「恰好」退出循环；若按 struct v2.0.1 把摘链改成自环而不改
 * 遍历方式，同一段代码会变成死循环（持有中断锁）。本用例对两种形态都成立。
 *
 * 期望：绿（S0.4 已改成「先取 next 再摘链」）。修复前本用例红在 waiter_count。
 * ========================================================================= */

#define TC_B017_WAITERS     2

/* 两个等待者，各自记录「自己有没有被唤醒并跑过」 */
STATIC volatile uint32_t g_b017_ran[TC_B017_WAITERS];
/* 用例主体创建、等待者线程引用，所以放全局 */
STATIC osz_hdl_t g_b017_sem = OSZ_H_NULL;

STATIC void_t tc_b017_waiter(void_t *arg)
{
    uint32_t idx = (uint32_t)(uintptr_t)arg;
    g_b017_ran[idx] = 1;   /* 证明它真的被调度到过 */

    /* sem 初始计数 0 ⇒ 必然进入 pend 并阻塞。WAIT_FOREVER 表示不设超时，
     * 这正是缺陷最致命的场景：没人唤醒就永远醒不来。 */
    (void)osz_sem_pend(g_b017_sem, WAIT_FOREVER);

    g_b017_ran[idx] = 2;   /* 2 == 被唤醒过 */
}

OSZ_TEST(ipc, delete_wakes_all, .tags = TC_TAG_FAST, .cost = 3, .timeout_ms = 3000)
{
    uint16_t tids[TC_B017_WAITERS] = { 0xFFFF, 0xFFFF };
    void_t  *stacks[TC_B017_WAITERS] = { NULL, NULL };

    g_b017_sem = NULL;
    /*
     * 前置自检：信号量池与任务池都还有余量才继续。
     * 静态池被上一个用例漏光时 osz_sem_init 会返回 ALL_USED，若直接
     * TC_ASSERT 就会报成「B017 复现」，但那是假红 —— 真正的原因是池子被污染。
     * 这类环境不满足一律 SKIP，宁可没覆盖，也不要给出指向错误原因的结论。
     */
    {
        uint32_t ret = osz_sem_init((uint8_t *)"tcb017", 6, 0, &g_b017_sem);
        if (ret != OS_OK) {
            TC_SKIP("静态信号量池不可用，无法验证 B017");
        }
        TC_ASSERT(g_b017_sem != NULL);
    }

    for (uint32_t i = 0; i < TC_B017_WAITERS; ++i) {
        g_b017_ran[i] = 0;
        stacks[i] = osz_malloc(0x400);
        TC_ASSERT(stacks[i] != NULL);

        osz_task_params_t params = {
            .name = (int8_t *)"tcb017w",
            .stack_attr = STACK_MEM_DYNAMIC,
            .stack_base = (uintptr_t)stacks[i],
            .stack_size = 0x400,
            /* 优先级低于当前用例任务，保证它们只在当前任务阻塞后被调度 */
            .priority = TASK_PRIORITY_DEFAULT,
            .thread = (task_callback_t)tc_b017_waiter,
            .data = (void_t *)(uintptr_t)i,
        };
        uint32_t cret = osz_create_task(&tids[i], &params);
        if (cret == (uintptr_t)TASK_CREATE_TASK_OVER_LIMIT_ERR) {
            /* 任务池被别的用例占满：同样不是 B017 的证据，SKIP 而不是报红 */
            (void)osz_sem_delete(g_b017_sem);
            g_b017_sem = NULL;
            for (uint32_t k = 0; k < i; ++k) {
                osz_delete_task(tids[k]);
            }
            TC_SKIP("任务池无余量，无法验证 B017");
        }
        TC_ASSERT_EQ(cret, (uintptr_t)OS_OK);
        osz_task_resume(tids[i]);
    }

    /* 让两个等待者都跑到 pend 上。它们优先级不高于当前任务，
     * 需要主动让出 CPU。 */
    for (uint32_t i = 0; i < TC_B017_WAITERS; ++i) {
        osz_msleep(2);
    }

    /* 两个都必须已经进过函数（ran>=1），且都阻塞住了（ran==1） */
    for (uint32_t i = 0; i < TC_B017_WAITERS; ++i) {
        TC_ASSERT(g_b017_ran[i] >= 1);
        TC_ASSERT_EQ(g_b017_ran[i], (uintptr_t)1);
    }

    /* 删除信号量：必须把两个等待者全部唤醒 */
    TC_ASSERT_EQ(osz_sem_delete(g_b017_sem), (uintptr_t)OS_OK);
    g_b017_sem = NULL;

    /* 给被唤醒的等待者一点时间跑完 pend 之后的代码 */
    osz_msleep(4);

    for (uint32_t i = 0; i < TC_B017_WAITERS; ++i) {
        /* 关键断言：修前第 2 个（以及之后所有）永远是 1 */
        TC_ASSERT_EQ(g_b017_ran[i], (uintptr_t)2);
        osz_delete_task(tids[i]);
    }
}
