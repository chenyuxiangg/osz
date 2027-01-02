#include "preemption.h"
#include "err.h"
#include "schedule.h"
#include "pri_queue.h"
#include "sched_view.h"

/*
 * 抢占式调度器（S3.2：不再 include "task.h"）
 *
 * 这段代码原先直接读写 TCB 字段（`g_tasks[tid].tsk_priority` / `.tsk_state` /
 * `.tsk_list_ready`），并通过 `gp_new_task` 这个 `osz_task_t *` 全局交接下一个
 * 要跑的任务。那是架构文档 §4.1 点名的反向依赖：L2 的调度器依赖 L2 的任务
 * 模块的私有布局，任何对 TCB 的改动都会波及调度策略。
 *
 * 现在全部改走 L1 视图 `sched_view.h`：调度器只持有不透明句柄，
 * 只问三件事 —— 优先级、状态位、就绪链节点；切换目标也只经
 * osz_sched_set_next() 交接。TCB 字段名在本文件里**一次都不出现**，
 * 由 construct/script/check_layer_rules.py 在门禁里守着。
 *
 * 行为等价性：本文件改的只有「怎么拿到字段」，入队/出队顺序、关中断区间、
 * 状态置位顺序、g_keep_a0 的特殊处理全部逐行保持原样。调度是体系结构强相关
 * 路径，任何"顺手优化"都应在单独切片里做，并带上切换耗时基线。
 */

BOOL g_need_preemp = FALSE;
BOOL g_int_active = FALSE;
BOOL g_is_positive_schechule = FALSE;

/*
* WARNING: DONT MODIFY THIS VARIANT.
*   this variant used to keep a0 when use os_preemp_reschedule
*   becuase a0 will submit to inner_task_handler.
*/
STATIC UINT32 g_keep_a0 = 0xffffffff;

VOID SECTION_KERNEL_INIT_TEXT os_preemp_sched_init(VOID)
{
    UINT16 idle_task_id = OSZ_SCHED_TID_NONE;
    UINT32 ret = osz_sched_create_idle_task(&idle_task_id);
    if (ret != OS_OK) {
        /* 初始化失败是最该留证据的一类：后面所有调度都会因为没有 idle 任务而失真，
         * 但现场只剩「系统能用但行为怪」这一个模糊现象。 */
        (void)OSZ_ERR_RAISE(ret);
        return;
    }
    UINT16 app_task_id = OSZ_SCHED_TID_NONE;
    ret = osz_sched_create_app_task(&app_task_id);
    if (ret != OS_OK) {
        (void)OSZ_ERR_RAISE(ret);
        return;
    }

    /*
     * 启动态收敛：idle 任务创建时已被 resume（置 READY 并入就绪队列），
     * 但内核启动阶段还没有「当前任务」，因此直接把它标成 RUNNING 并从就绪
     * 队列摘下，再交给 switch_to 当作首切目标。
     *
     * 这里刻意保留「先 CLEAN READY 再 SET RUNNING」的两步写法，没有合并成
     * 「一次写状态 = RUNNING」：状态位曾是位组合（R1 规则），外部观察者
     * （dfx / shell）可能在两步之间读，语义上是「先摘 READY 再挂 RUNNING」。
     * 这个切片只换访问方式，不改语义。
     */
    osz_sched_ref_t idle = osz_sched_ref_by_tid(idle_task_id);
    osz_sched_state_clr(idle, OSZ_SCHED_STATE_READY);
    osz_sched_state_set(idle, OSZ_SCHED_STATE_RUNNING);
    (void)pri_queue_dequeue((UINT8)osz_sched_priority_of(idle), osz_sched_ready_node(idle));
    osz_sched_set_next(idle);
}
MODULE_INIT(os_preemp_sched_init, l2)

UINT32 os_preemp_keep_a0(VOID)
{
    return g_keep_a0;
}

BOOL is_need_preemp(VOID)
{
    UINT32 intSave = 0;
    SCHEDULE_LOCK(&intSave);
    if (!g_need_preemp) {
        SCHEDULE_UNLOCK(intSave);
        return g_need_preemp;
    }
    UINT16 cur_task_id = osz_sched_current_tid();
    DLINK_NODE *dn = pri_queue_top(pri_queue_get_bitmap_low_bit());
    if (dn == NULL) {
        SCHEDULE_UNLOCK(intSave);
        g_need_preemp = FALSE;
        return g_need_preemp;
    }
    osz_sched_ref_t top = osz_sched_ref_of_ready_node(dn);
    UINT16 tmp_id = osz_sched_tid_of(top);
    /*
     * 判定规则（保持原样，不得"顺手优化"）：
     *   队首是当前任务 或 队首优先级高于（数值更小）当前任务 —— 不切。
     * 注意这里**不改 g_need_preemp**：原实现只在两个分支里把它置 FALSE，
     * 走到 else 时依旧保持 TRUE，随后由切换路径消费掉。改动它会让 tick
     * 上的抢占决策与前缀不一致。
     */
    if (tmp_id == cur_task_id ||
        osz_sched_priority_of(top) > osz_sched_priority_of(osz_sched_ref_by_tid(cur_task_id))) {
        g_need_preemp = FALSE;
    } else {
        osz_sched_set_next(top);
    }
    SCHEDULE_UNLOCK(intSave);
    return g_need_preemp;
}

VOID os_preemp_set_int_active()
{
    g_int_active = TRUE;
}

VOID os_preemp_clr_int_active()
{
    g_int_active = FALSE;
}

VOID os_preemp_schedule_with_pm(VOID)
{
    UINT32 intSave = 0;
    SCHEDULE_LOCK(&intSave);
    g_is_positive_schechule = FALSE;
    osz_sched_ref_t next = osz_sched_next_ref();
    UINT16 new_task_id = osz_sched_tid_of(next);
    osz_sched_ref_t cur = osz_sched_ref_by_tid(osz_sched_current_tid());

    if ((osz_sched_state_of(cur) & OSZ_SCHED_STATE_RUNNING) == OSZ_SCHED_STATE_RUNNING) {
        osz_sched_state_clr(cur, OSZ_SCHED_STATE_RUNNING);
        osz_sched_state_set(cur, OSZ_SCHED_STATE_READY);
        pri_queue_enqueue((UINT8)osz_sched_priority_of(cur), osz_sched_ready_node(cur), EQ_MODE_TAIL);
    }

    osz_sched_state_clr(next, OSZ_SCHED_STATE_READY);
    osz_sched_state_set(next, OSZ_SCHED_STATE_RUNNING);
    (void)pri_queue_dequeue((UINT8)osz_sched_priority_of(next), osz_sched_ready_node(next));
    SCHEDULE_UNLOCK(intSave);
}

VOID os_preemp_reschedule(VOID)
{
    UINT32 intSave = 0;
    SCHEDULE_LOCK(&intSave);
    g_is_positive_schechule = TRUE;
    DLINK_NODE *dn = pri_queue_top(pri_queue_get_bitmap_low_bit());
    osz_sched_ref_t next = osz_sched_ref_of_ready_node(dn);
    osz_sched_set_next(next);
    UINT16 new_task_id = osz_sched_tid_of(next);
    osz_sched_state_clr(next, OSZ_SCHED_STATE_READY);
    osz_sched_state_set(next, OSZ_SCHED_STATE_RUNNING);
    (void)pri_queue_dequeue((UINT8)osz_sched_priority_of(next), osz_sched_ready_node(next));
    schedule();
    SCHEDULE_UNLOCK(intSave);
}
