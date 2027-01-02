#include "osz_test.h"
#include "sched_view.h"
#include "task.h"
#include "mem.h"
#include "pri_queue.h"

/* ============================================================================
 * schedule 域：L1 调度视图（sched_view）在真实板上的正确性 —— S3.2
 *
 * 为什么要板上再测一遍（宿主已经有 13 条 test_sched_view 用例）：
 *   宿主用例证明的是"访问器的语义"，用的是宿主那份 menuconfig；而视图的
 *   核心风险是**布局假设**——`osz_sched_ref_t` 就是 TCB 指针、`STRUCT_ENTRY`
 *   用 `tsk_list_ready` 做基准、tid 靠指针差算。这些假设是否成立，取决于
 *   板上真实编译出来的 `osz_task_t`（真实配置、真实对齐、真实 sizeof）。
 *   宿主跑绿不能替板上作答。
 *
 * 判据怎么选（避免假绿）：
 *   每一条都以 `task.h` 的宏/全局作为**地面真值**去对照视图的输出。也就是
 *   "同一个事实用两条互不相干的路径读出来，必须一致"。只断言"访问器返回了
 *   某个非零值"没有判别力 —— 布局错位时那种断言同样成立。
 *
 * 为什么每条用例都把"取样"塞进一个关中断区间（这是本文件最容易被改坏的地方）：
 *   视图的读与地面真值的读是**两次**内存访问，中间只要有 tick，就可能在两次
 *   读之间发生切换，于是"视图 ≠ 真值"或"任务已从 READY 变 RUNNING"之类的
 *   断言随机变红 —— 那是用例自己的竞态，不是被测代码的问题。
 *   所以约定：**关中断区间内只做取样（不做 TC_ASSERT）**，出区间再断言。
 *   若在关中断区间里断言，失败会 longjmp 回 runner，而中断处于关闭状态，
 *   后续所有用例都会连带失败 —— 一个失败变成一片失败，根因被淹没。
 *
 * 不做的两件事：
 *   · 不调 osz_sched_set_next() 改交接目标：那会改掉正在使用的切换目标，
 *     随后的 tick 会切到错误任务。只做只读比对。
 *   · 不断言就绪位图的"最低位等于本任务优先级"：套件运行时其它用例可能留下
 *     就绪任务，这种断言依赖执行顺序，会变成间歇性假红。
 * ========================================================================= */

/* ---------------------------------------------------------------------------
 * 1. 视图与 TCB 的地面真值逐项一致（全任务槽遍历）
 *
 * 判别力：把 tsk_priority 的读取误写成 tsk_state，本用例立刻红
 * （两者在同一 TCB 里，且绝大多数槽位取值不同）；把 STRUCT_ENTRY 的基准
 * 成员从 tsk_list_ready 换成不存在的偏移，也会红。
 * ------------------------------------------------------------------------- */
OSZ_TEST(schedule, view_matches_tcb_ground_truth, .tags = TC_TAG_FAST,
         .cost = 2, .timeout_ms = 3000)
{
    uint16_t bad_tid = OSZ_SCHED_TID_NONE;
    uint32_t bad_field = 0;      /* 1=句柄 2=tid 3=valid 4=优先级 5=状态 6=就绪节点 */
    uint32_t mismatch_view = 0;
    uint32_t mismatch_truth = 0;
    uint16_t probe_bad = OSZ_SCHED_TID_NONE;   /* union 别名一致性首个反例 */
    uint32_t intSave = 0;

    TASK_INT_LOCK(&intSave);
    for (uint32_t tid = 0; tid < OSZ_CFG_TASK_LIMIT; ++tid) {
        osz_sched_ref_t ref = osz_sched_ref_by_tid((uint16_t)tid);
        uint32_t field = 0, view = 0, truth = 0;

        if (ref == NULL) {
            field = 1;
        } else if (osz_sched_tid_of(ref) != tid) {
            field = 2; view = osz_sched_tid_of(ref); truth = tid;
        } else if (!osz_sched_ref_is_valid(ref)) {
            field = 3;
        } else if (osz_sched_priority_of(ref) != TASK_PRIORITY(tid)) {
            field = 4; view = osz_sched_priority_of(ref); truth = TASK_PRIORITY(tid);
        } else if (osz_sched_state_of(ref) != TASK_STATE(tid)) {
            field = 5; view = osz_sched_state_of(ref); truth = TASK_STATE(tid);
        } else if ((uintptr_t)osz_sched_ready_node(ref) != (uintptr_t)TASK_LIST(tid, ready)) {
            field = 6; view = (uint32_t)(uintptr_t)osz_sched_ready_node(ref);
            truth = (uint32_t)(uintptr_t)TASK_LIST(tid, ready);
        }

        if (field != 0 && bad_tid == OSZ_SCHED_TID_NONE) {
            bad_tid = (uint16_t)tid; bad_field = field;
            mismatch_view = view; mismatch_truth = truth;
        }
    }

    /* 就绪链节点 → 句柄：三个 union 别名地址相同，算出的 tid 必须一致。
     * 这一条直接验证 `STRUCT_ENTRY(osz_task_t, tsk_list_ready, …)` 的基准
     * 成员选对了 —— 选错成员在扁平内存上不会崩，只会静默算错 tid。 */
    uint16_t probe = osz_sched_current_tid();
    if (probe != OSZ_SCHED_TID_NONE) {
        if (osz_sched_tid_of(osz_sched_ref_of_ready_node(TASK_LIST(probe, ready))) != probe ||
            osz_sched_tid_of(osz_sched_ref_of_ready_node(TASK_LIST(probe, free))) != probe ||
            osz_sched_tid_of(osz_sched_ref_of_ready_node(TASK_LIST(probe, pending))) != probe) {
            probe_bad = probe;
        }
    }
    TASK_INT_UNLOCK(intSave);

    if (bad_tid != OSZ_SCHED_TID_NONE) {
        /* 先打定位信息再断言：宿主的 assert_eq_fail 只回显"这条断言的
         * expect/actual"，说不清是哪一槽、哪个字段、视图读数与真值各是多少。
         * 定位一次到位，省得靠二分改代码去猜。 */
        printf("[sched_view] mismatch tid=%u field=%u view=%#x truth=%#x\n",
               (uint32_t)bad_tid, bad_field, mismatch_view, mismatch_truth);
    }
    TC_ASSERT_EQ(bad_tid, OSZ_SCHED_TID_NONE);

    TC_ASSERT(probe != OSZ_SCHED_TID_NONE);
    TC_ASSERT_EQ(probe_bad, OSZ_SCHED_TID_NONE);

    /* 越界 tid 必须安全失败，而不是算出数组外的地址 */
    TC_ASSERT_EQ((uintptr_t)osz_sched_ref_by_tid((uint16_t)OSZ_CFG_TASK_LIMIT),
                 (uintptr_t)NULL);
    TC_ASSERT_EQ((uintptr_t)osz_sched_ref_by_tid(OSZ_SCHED_TID_NONE),
                 (uintptr_t)NULL);
    TC_ASSERT_EQ((uintptr_t)osz_sched_ref_of_ready_node(NULL), (uintptr_t)NULL);
}

/* ---------------------------------------------------------------------------
 * 2. 当前任务的身份与状态位：视图读数必须与运行时真值一致
 * ------------------------------------------------------------------------- */
OSZ_TEST(schedule, view_current_task_is_running, .tags = TC_TAG_FAST,
         .cost = 2, .timeout_ms = 3000)
{
    uint16_t cur = OSZ_SCHED_TID_NONE;
    uint32_t state = 0;
    uint32_t truth_state = 0;
    uint16_t next_tid = OSZ_SCHED_TID_NONE;
    uint32_t intSave = 0;

    TASK_INT_LOCK(&intSave);
    cur = osz_sched_current_tid();
    if (cur != OSZ_SCHED_TID_NONE) {
        osz_sched_ref_t ref = osz_sched_ref_by_tid(cur);
        state = osz_sched_state_of(ref);
        truth_state = TASK_STATE(cur);
    }
    next_tid = osz_sched_tid_of(osz_sched_next_ref());
    TASK_INT_UNLOCK(intSave);

    /* 用例本身跑在 app_main 任务里，所以"当前任务"是确定的 */
    TC_ASSERT(cur != OSZ_SCHED_TID_NONE);
    TC_ASSERT_EQ(cur, osz_get_current_tid());
    TC_ASSERT_EQ(cur, osz_get_task_id_by_task_cb(gp_current_task));

    /* 视图的状态位定义必须与 tsk_state 的标志位同值：位定义一旦漂移，
     * 调度器会用错位去判"就绪/运行"，而编译期不会有任何提示。 */
    TC_ASSERT_EQ((uintptr_t)OSZ_SCHED_STATE_RUNNING, (uintptr_t)TSK_FLAG_RUNNING);
    TC_ASSERT_EQ((uintptr_t)OSZ_SCHED_STATE_READY, (uintptr_t)TSK_FLAG_READY);

    /* 正在跑：视图读数、地面真值、位定义三者必须自洽 */
    TC_ASSERT_EQ(state, truth_state);
    TC_ASSERT((state & OSZ_SCHED_STATE_RUNNING) == OSZ_SCHED_STATE_RUNNING);
    /* 正在跑的任务不应同时挂在就绪队列上（否则会被重复选中） */
    TC_ASSERT((state & OSZ_SCHED_STATE_READY) != OSZ_SCHED_STATE_READY);

    /* 交接目标只读比对：必须是个合法任务槽（这里**不写**它） */
    TC_ASSERT(next_tid < OSZ_CFG_TASK_LIMIT);
}

/* ---------------------------------------------------------------------------
 * 3. 视图给出的"优先级 + 就绪节点"是真的能定位到队列里的那个节点
 * ------------------------------------------------------------------------- */
STATIC volatile uint32_t g_view_probe_ran = 0;

STATIC void_t tc_view_probe_thread(void_t *arg)
{
    (void)arg;
    g_view_probe_ran = 1;
    while (1) {
        osz_msleep(1);
    }
}

OSZ_TEST(schedule, view_ready_node_points_at_real_queue_entry, .tags = TC_TAG_FAST,
         .cost = 3, .timeout_ms = 3000)
{
    const uint32_t prio = 3;

    void_t *stack = osz_malloc(0x400);
    TC_ASSERT(stack != NULL);

    uint16_t tid = OSZ_SCHED_TID_NONE;
    osz_task_params_t params = {
        .name = (int8_t *)"tcview",
        .stack_attr = STACK_MEM_DYNAMIC,
        .stack_base = (uintptr_t)stack,
        .stack_size = 0x400,
        .priority = prio,
        .thread = (task_callback_t)tc_view_probe_thread,
        .data = NULL,
    };
    TC_ASSERT_EQ(osz_create_task(&tid, &params), (uintptr_t)OS_OK);

    osz_sched_ref_t ref = osz_sched_ref_by_tid(tid);
    TC_ASSERT(ref != NULL);

    /*
     * 取样区间：resume 之后**立刻**在同一段关中断里做完所有观察。
     *
     * 为什么必须关中断：新任务优先级是 3，高于 runner（LOWEST），resume 一旦
     * 放开中断，下一个 tick 就会切走它 —— 此时状态变 RUNNING、节点被摘出队列，
     * "就绪节点能被摘到"这条判据整段失效。第一版没关中断，结果同一份代码
     * 两次运行一次绿一次红：绿的那次赢在 tick 还没到。
     * 这跟 B015 里 osz_msleep(1) 导致的假绿是同一类错误 —— 观察窗口里
     * 被测状态被别的东西改掉了。
     */
    uint32_t state_after_resume = 0;
    uint32_t prio_view = 0;
    uint16_t tid_view = OSZ_SCHED_TID_NONE;
    BOOL dequeued = FALSE;
    uint32_t intSave = 0;

    TASK_INT_LOCK(&intSave);
    osz_task_resume(tid);
    state_after_resume = osz_sched_state_of(ref);
    prio_view = osz_sched_priority_of(ref);
    tid_view = osz_sched_tid_of(ref);

    /* 探针：拿视图给出的"优先级 + 就绪节点"去真实队列里摘。
     * 能摘到 ⇒ 视图报的队列归属是真的。摘完按原样插回队首（resume 也是插队首），
     * 不留下任何副作用 —— 否则会把任务从调度视图里弄丢。 */
    DLINK_NODE *got = pri_queue_dequeue((UINT8)prio_view, osz_sched_ready_node(ref));
    if (got != NULL) {
        dequeued = TRUE;
        (void)pri_queue_enqueue((UINT8)prio_view, osz_sched_ready_node(ref), EQ_MODE_HEAD);
    }
    TASK_INT_UNLOCK(intSave);

    TC_ASSERT((state_after_resume & OSZ_SCHED_STATE_READY) == OSZ_SCHED_STATE_READY);
    TC_ASSERT_EQ(prio_view, prio);
    TC_ASSERT_EQ(tid_view, tid);
    TC_ASSERT(dequeued);

    /* 插回之后任务仍在 READY（探测没有把任务弄丢），随后正常删除 */
    osz_delete_task(tid);
    TC_EXPECT((TASK_STATE(tid) & TSK_FLAG_FREE) != 0);
}

/* ---------------------------------------------------------------------------
 * 4. 非法句柄在板上同样安全失败（不崩、不误读邻居）
 * ------------------------------------------------------------------------- */
OSZ_TEST(schedule, view_invalid_handle_is_safe, .tags = TC_TAG_FAST,
         .cost = 2, .timeout_ms = 3000)
{
    uint16_t cur = OSZ_SCHED_TID_NONE;
    uint32_t state_before = 0;
    uint32_t prio_before = 0;
    uint32_t state_after = 0;
    uint32_t prio_after = 0;
    uint16_t misaligned_tid = 0;
    uint16_t out_of_range_tid = 0;
    BOOL misaligned_valid = TRUE;
    uint32_t intSave = 0;

    TASK_INT_LOCK(&intSave);
    cur = osz_sched_current_tid();
    state_before = TASK_STATE(cur);
    prio_before = TASK_PRIORITY(cur);

    /* NULL 句柄：读全给安全默认值，写全为 no-op */
    BOOL null_valid = osz_sched_ref_is_valid(NULL);
    uint16_t null_tid = osz_sched_tid_of(NULL);
    uint32_t null_prio = osz_sched_priority_of(NULL);
    uint32_t null_state = osz_sched_state_of(NULL);
    DLINK_NODE *null_node = osz_sched_ready_node(NULL);
    osz_sched_state_set(NULL, OSZ_SCHED_STATE_READY);
    osz_sched_state_clr(NULL, OSZ_SCHED_STATE_READY);

    /* 指到 TCB 中间 / 数组外的指针：必须报 NONE，不能截断成某个"看似合理"的 tid */
    osz_sched_ref_t misaligned = (osz_sched_ref_t)(void_t *)((uint8_t *)&g_tasks[cur] + 1);
    misaligned_tid = osz_sched_tid_of(misaligned);
    misaligned_valid = osz_sched_ref_is_valid(misaligned);
    out_of_range_tid = osz_sched_tid_of((osz_sched_ref_t)(void_t *)&g_tasks[OSZ_CFG_TASK_LIMIT]);

    /* 上面那一串非法调用不得污染真实任务的状态 —— 这也是"安全失败"的定义 */
    state_after = TASK_STATE(cur);
    prio_after = TASK_PRIORITY(cur);
    TASK_INT_UNLOCK(intSave);

    TC_ASSERT(cur != OSZ_SCHED_TID_NONE);
    TC_ASSERT(!null_valid);
    TC_ASSERT_EQ(null_tid, OSZ_SCHED_TID_NONE);
    TC_ASSERT_EQ(null_prio, 0);
    TC_ASSERT_EQ(null_state, 0);
    TC_ASSERT_EQ((uintptr_t)null_node, (uintptr_t)NULL);

    TC_ASSERT_EQ(misaligned_tid, OSZ_SCHED_TID_NONE);
    TC_ASSERT(!misaligned_valid);
    TC_ASSERT_EQ(out_of_range_tid, OSZ_SCHED_TID_NONE);

    TC_ASSERT_EQ(state_after, state_before);
    TC_ASSERT_EQ(prio_after, prio_before);

    /* 系统仍健康：本任务能正常睡醒，且还是同一个任务 */
    osz_msleep(2);
    TC_ASSERT_EQ(osz_sched_current_tid(), cur);
}
