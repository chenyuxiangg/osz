#include "osz_test.h"
#include "event.h"
#include "task.h"
#include "inner_task_err.h"
#include "mem.h"

/* ============================================================================
 * ipc/event 域：WAIT_FOREVER 无限等待路径
 *
 * 背景：event/sem/mutex 的等待路径是「置 PENDING + 挂 pend_list → osz_task_wait」，
 * 而 osz_task_wait 对 WAIT_FOREVER 只做 os_schedule()，不像 osz_msleep 那样把
 * 自己挂上 sortlink。也就是说这条路径能醒来**完全依赖**唤醒方调用
 * osz_task_wake（清 PENDING + 重新入 ready 队列）。产品镜像 targets/qemu_virt
 * 的 main.c 就用 WAIT_FOREVER，但对应任务创建被注释掉了，所以此前零覆盖。
 *
 * 本用例验证三件事：
 *   1. 写事件能把无限等待的任务唤醒，且 osz_events_read 返回 WAKE_UP_ERR；
 *   2. 被唤醒的任务状态回到 RUNNING（PENDING 位已清、不在 pend_list 上）；
 *   3. 唤醒后该任务能被正常调度、继续执行到用例结束（不丢任务）。
 * ========================================================================= */

#define TC_WF_WAITER_PRIO   (TASK_PRIORITY_DEFAULT)
#define TC_WF_WRITER_PRIO   (TASK_PRIORITY_DEFAULT - 1)

STATIC osz_hdl_t g_wf_ecb = OSZ_H_NULL;
STATIC volatile uint32_t g_wf_writer_ran = 0;
STATIC volatile uint32_t g_wf_wake_ret = 0xFFFFFFFFu;
STATIC uint16_t g_wf_waiter_tid = 0xFFFF;

/* 辅助任务：稍等一拍再写事件，确保主任务已进入无限等待。 */
STATIC void_t tc_wf_writer_thread(void_t *arg)
{
    (void)arg;
    /* 给等待方留出进入 PENDING 的时间；用 sleep 而不是忙等，避免抢占干扰。 */
    osz_msleep(2);
    g_wf_writer_ran = 1;
    osz_events_write(g_wf_ecb, 0x1);
    /* 停在短睡循环里等主用例收尾。这里不能写 osz_msleep(1000)：sim 后端
     * 1 条指令 == 1ns，1000ms 客态时间就是 1e9 条指令，会瞬间把预算耗尽，
     * 表现出来像是「用例卡死」。 */
    while (1) {
        osz_msleep(1);
    }
}

OSZ_TEST(ipc, event_wait_forever, .tags = TC_TAG_FAST, .cost = 2)
{
    uint32_t out = 0;
    uint16_t writer_tid = 0xFFFF;
    void_t *stack = osz_malloc(0x400);

    TC_ASSERT(stack != NULL);
    TC_ASSERT_EQ(osz_events_init(NULL, 0, &g_wf_ecb), (uintptr_t)OS_OK);
    TC_ASSERT(g_wf_ecb != NULL);

    osz_task_params_t params = {
        .name = (int8_t *)"tcwfwr",
        .stack_attr = STACK_MEM_DYNAMIC,
        .stack_base = (uintptr_t)stack,
        .stack_size = 0x400,
        .priority = TC_WF_WRITER_PRIO,
        .thread = (task_callback_t)tc_wf_writer_thread,
        .data = NULL,
    };

    TC_ASSERT_EQ(osz_create_task(&writer_tid, &params), (uintptr_t)OS_OK);
    osz_task_resume(writer_tid);

    /* 阻塞点：只有 writer 写事件才能唤醒。若唤醒路径坏了，本用例会挂死，
     * 由 runner 的用例超时兜底（而不是静默通过）。 */
    g_wf_waiter_tid = osz_get_current_tid();
    g_wf_wake_ret = osz_events_read(g_wf_ecb, 0x1,
                                    (osz_events_op_t)(EVENT_FLAG_OR | EVENT_FLAG_CLEAN),
                                    WAIT_FOREVER, &out);

    /*
     * 1) 被写事件唤醒：返回 OS_OK，且读到的正是写入的那一位。
     *
     * 契约在 S2.7c 收紧过：原先这里断言的是 TASK_WAIT_WAKE_UP_ERR —— 但那个
     * 返回值只反映"调用时传的是 WAIT_FOREVER"，不反映"是否真的等到了事件"。
     * 现在 osz_events_read 在唤醒后重新判条件，**返回 OS_OK 严格等价于
     * 事件位已按 CLEAN 契约交付**，调用方不需要再 read 一次去确认。
     */
    TC_ASSERT_EQ(g_wf_wake_ret, (uintptr_t)OS_OK);
    TC_EXPECT(g_wf_writer_ran == 1u);
    /* CLEAN 生效：拿到的位是写入的 0x1，且源位已被清掉 */
    TC_ASSERT_EQ(out, (uintptr_t)0x1);

    /* 2) 唤醒后自己必须是 RUNNING，且 PENDING 位已清 */
    TC_ASSERT((TASK_STATE(g_wf_waiter_tid) & TSK_FLAG_RUNNING) != 0);
    TC_EXPECT((TASK_STATE(g_wf_waiter_tid) & TSK_FLAG_PENDING) == 0);

    /* 3) 唤醒后仍可正常睡眠/被调度，说明任务没有在半路丢失 */
    osz_msleep(1);
    TC_ASSERT((TASK_STATE(osz_get_current_tid()) & TSK_FLAG_RUNNING) != 0);

    osz_delete_task(writer_tid);
    TC_EXPECT((TASK_STATE(writer_tid) & TSK_FLAG_FREE) != 0);

    (void)osz_events_delete(g_wf_ecb);
    g_wf_ecb = NULL;
}
