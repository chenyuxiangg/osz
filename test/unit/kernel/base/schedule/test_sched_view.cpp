/*
 * sched_view（L1 调度视图）的宿主用例 —— S3.2
 *
 * 这层最容易出的错不是"访问器写错"，而是**视图与 TCB 悄悄分叉**：
 * 视图说「就绪节点在偏移 X」，而 task.h 的结构体已经漂到 Y；C 语言不会
 * 报任何错，调度器会安静地往别处写状态位。所以下面的用例几乎全部围绕
 * 「视图取到的东西 == 直接读 TCB 的同一字段」展开，而不是复述访问器实现。
 *
 * 覆盖的契约（与 kernel/comm/include/sched_view.h 的注释一一对应）：
 *   1. 状态位常量与 task.h 的 TSK_FLAG_* 数值一致（编译期否决）；
 *   2. 句柄 ↔ tid ↔ 就绪节点 三者可以互推，且节点偏移就是 TCB 里的真实偏移；
 *   3. 非法句柄一律安全失败（返回 NONE / 空操作），不做越界访问；
 *   4. 优先级读写的是**生效优先级**（tsk_priority），不是基础优先级；
 *   5. gp_new_task 的交接经 osz_sched_set_next，符号与类型不变。
 *
 * 这里把 g_tasks / gp_new_task / gp_current_task 定义在测试里（而不是链
 * task.c）：task.c 还依赖 mem / timer / pri_queue，把它整包拖进宿主单测
 * 会把用例变成集成测试。被测对象是 task_sched_view.c 单独这一个 TU，
 * 它见到的仍是**真正的** osz_task_t 布局 —— 一致性判据因此依然有效。
 */

#include <gtest/gtest.h>

#include <cstddef>

extern "C" {
#include "sched_view.h"
#include "task.h"
}

namespace {

/* ---- 视图层必须复用 task.h 的真实布局：先把常量一致性钉死在编译期 ---- */
static_assert(OSZ_SCHED_STATE_RUNNING == TSK_FLAG_RUNNING,
              "视图的 RUNNING 位必须与 TSK_FLAG_RUNNING 一致");
static_assert(OSZ_SCHED_STATE_READY == TSK_FLAG_READY,
              "视图的 READY 位必须与 TSK_FLAG_READY 一致");

/*
 * 被测实现依赖的三个全局：在此提供真实定义。
 *
 * 放在匿名命名空间的 extern "C" 里不合规，因此按 C 链接定义在全局作用域，
 * 用 test_ 前缀避免与其它测试模块的符号撞车。
 */
extern "C" {
osz_task_t g_tasks[OSZ_CFG_TASK_LIMIT];
osz_task_t *gp_new_task = nullptr;
osz_task_t *gp_current_task = nullptr;

/* 创建内置任务的两个转调口：宿主侧只需验证「确实转调且返回原值」。 */
extern "C" uint32_t osz_create_idle_task(uint16_t *tid);
extern "C" uint32_t osz_create_app_task(uint16_t *tid);
}
static int g_idle_calls = 0;
static int g_app_calls = 0;
static const uint32_t kStubRet = 0x1234u;

extern "C" uint32_t osz_create_idle_task(uint16_t *tid)
{
    g_idle_calls++;
    if (tid != nullptr) {
        *tid = 7;
    }
    return kStubRet;
}

extern "C" uint32_t osz_create_app_task(uint16_t *tid)
{
    g_app_calls++;
    if (tid != nullptr) {
        *tid = 8;
    }
    return kStubRet;
}

// 每个用例都从"全清空"开始：g_tasks 是全局数组，残留状态会让
// 句柄换算类断言读到上一个用例写下的值。
class SchedViewTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        memset(g_tasks, 0, sizeof(g_tasks));
        gp_new_task = nullptr;
        gp_current_task = nullptr;
        g_idle_calls = 0;
        g_app_calls = 0;

        // 给每个 TCB 一个可区分的指纹，便于发现"算错 tid"。
        for (uint16_t i = 0; i < OSZ_CFG_TASK_LIMIT; ++i) {
            g_tasks[i].tsk_priority = 100u + i;
            g_tasks[i].tsk_base_priority = 200u + i;
            g_tasks[i].tsk_state = 0;
        }
    }
};

/* ---- 1. 句柄 ↔ tid ---- */

TEST_F(SchedViewTest, ref_by_tid_roundtrips_every_slot)
{
    for (uint16_t tid = 0; tid < OSZ_CFG_TASK_LIMIT; ++tid) {
        osz_sched_ref_t ref = osz_sched_ref_by_tid(tid);
        ASSERT_NE(ref, nullptr) << "tid=" << tid;
        EXPECT_TRUE(osz_sched_ref_is_valid(ref)) << "tid=" << tid;
        EXPECT_EQ(osz_sched_tid_of(ref), tid);
    }
}

TEST_F(SchedViewTest, ref_by_tid_rejects_out_of_range)
{
    /*
     * 越界是这层最必须拦住的一类输入：原实现（调度器侧直接 &g_tasks[tid]）
     * 会算出数组外的地址，在扁平内存上不崩、静默读写别人。
     */
    EXPECT_EQ(osz_sched_ref_by_tid(OSZ_CFG_TASK_LIMIT), nullptr);
    EXPECT_EQ(osz_sched_ref_by_tid(OSZ_CFG_TASK_LIMIT + 100), nullptr);
    EXPECT_EQ(osz_sched_ref_by_tid(OSZ_SCHED_TID_NONE), nullptr);
}

/* ---- 2. 就绪节点 ↔ 句柄：这是"视图与 TCB 分叉"最容易失守的地方 ---- */

TEST_F(SchedViewTest, ready_node_is_the_real_tcb_member)
{
    for (uint16_t tid = 0; tid < OSZ_CFG_TASK_LIMIT; ++tid) {
        osz_sched_ref_t ref = osz_sched_ref_by_tid(tid);
        osz_list_t *node = osz_sched_ready_node(ref);
        ASSERT_NE(node, nullptr);

        // 判据：视图给出的节点地址 == TCB 内 tsk_list_ready 的真实地址。
        // 若视图改用了别的 union 成员或算错偏移，这里立刻红。
        EXPECT_EQ(static_cast<void *>(node),
                  static_cast<void *>(&g_tasks[tid].tsk_list_ready))
            << "tid=" << tid;
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(node) -
                      reinterpret_cast<std::uintptr_t>(&g_tasks[tid]),
                  offsetof(osz_task_t, tsk_list_ready))
            << "tid=" << tid;
    }
}

TEST_F(SchedViewTest, ref_of_ready_node_recovers_owner)
{
    for (uint16_t tid = 0; tid < OSZ_CFG_TASK_LIMIT; ++tid) {
        // 三个 union 成员地址相同（task.h R2 规则）—— 用哪一个都必须还原出
        // 同一个宿主任务，否则调度器从队列摘节点再取 tid 会串到别人身上。
        osz_sched_ref_t via_ready = osz_sched_ref_of_ready_node(&g_tasks[tid].tsk_list_ready);
        osz_sched_ref_t via_free = osz_sched_ref_of_ready_node(&g_tasks[tid].tsk_list_free);
        osz_sched_ref_t via_pending = osz_sched_ref_of_ready_node(&g_tasks[tid].tsk_list_pending);

        ASSERT_NE(via_ready, nullptr);
        EXPECT_EQ(osz_sched_tid_of(via_ready), tid);
        EXPECT_EQ(osz_sched_tid_of(via_free), tid);
        EXPECT_EQ(osz_sched_tid_of(via_pending), tid);
    }
}

TEST_F(SchedViewTest, ref_of_ready_node_rejects_null)
{
    EXPECT_EQ(osz_sched_ref_of_ready_node(nullptr), nullptr);
}

/* ---- 3. 非法句柄：安全失败，不越界、不 assert ---- */

TEST_F(SchedViewTest, null_ref_fails_safely)
{
    EXPECT_FALSE(osz_sched_ref_is_valid(nullptr));
    EXPECT_EQ(osz_sched_tid_of(nullptr), OSZ_SCHED_TID_NONE);
    EXPECT_EQ(osz_sched_priority_of(nullptr), 0u);
    EXPECT_EQ(osz_sched_state_of(nullptr), 0u);
    EXPECT_EQ(osz_sched_ready_node(nullptr), nullptr);

    // 写操作必须是空操作：gp_new_task 不能被清成 nullptr 或别的值。
    gp_new_task = &g_tasks[0];
    osz_sched_set_next(nullptr);
    EXPECT_EQ(gp_new_task, &g_tasks[0]);
    osz_sched_state_set(nullptr, OSZ_SCHED_STATE_READY);
    osz_sched_state_clr(nullptr, OSZ_SCHED_STATE_READY);
    SUCCEED();
}

TEST_F(SchedViewTest, misaligned_pointer_is_not_a_valid_handle)
{
    /*
     * 指到 TCB 中间的指针不是合法句柄。截断成 tid 会让调度器去操作
     * 一个"看起来合法"的任务 —— 宁可报 NONE。
     * sizeof(osz_task_t) 对齐到 4，+1 必定错位。
     */
    auto *misaligned = reinterpret_cast<osz_sched_ref_t>(
        reinterpret_cast<std::uint8_t *>(&g_tasks[1]) + 1);
    EXPECT_EQ(osz_sched_tid_of(misaligned), OSZ_SCHED_TID_NONE);
    EXPECT_FALSE(osz_sched_ref_is_valid(misaligned));
}

/* ---- 4. 字段语义：优先级是"生效优先级" ---- */

TEST_F(SchedViewTest, priority_reads_effective_not_base)
{
    /*
     * 这是 S2.8b 的核心区分：优先级继承期间 tsk_priority != tsk_base_priority。
     * 调度器入队用的键必须是前者；若视图读成后者，继承会"看着有值、实际不生效"。
     * SetUp 里故意把两者写成不同的值，就是为了让读错字段必然失败。
     */
    for (uint16_t tid = 0; tid < OSZ_CFG_TASK_LIMIT; ++tid) {
        osz_sched_ref_t ref = osz_sched_ref_by_tid(tid);
        EXPECT_EQ(osz_sched_priority_of(ref), g_tasks[tid].tsk_priority);
        EXPECT_NE(osz_sched_priority_of(ref), g_tasks[tid].tsk_base_priority);
    }
}

TEST_F(SchedViewTest, state_set_and_clr_are_bitwise)
{
    osz_sched_ref_t ref = osz_sched_ref_by_tid(3);

    osz_sched_state_set(ref, OSZ_SCHED_STATE_READY);
    EXPECT_EQ(osz_sched_state_of(ref), static_cast<uint32_t>(TSK_FLAG_READY));

    osz_sched_state_set(ref, OSZ_SCHED_STATE_RUNNING);
    // 位组合语义（task.h R1）：置位不清掉别的位。
    EXPECT_EQ(osz_sched_state_of(ref),
              static_cast<uint32_t>(TSK_FLAG_READY | TSK_FLAG_RUNNING));

    osz_sched_state_clr(ref, OSZ_SCHED_STATE_READY);
    EXPECT_EQ(osz_sched_state_of(ref), static_cast<uint32_t>(TSK_FLAG_RUNNING));

    // 清一个本来没置的位不得影响其它位。
    osz_sched_state_clr(ref, TSK_FLAG_PENDING);
    EXPECT_EQ(osz_sched_state_of(ref), static_cast<uint32_t>(TSK_FLAG_RUNNING));

    // 清操作只动本任务，不串到邻居。
    EXPECT_EQ(g_tasks[2].tsk_state, 0u);
    EXPECT_EQ(g_tasks[4].tsk_state, 0u);
}

/* ---- 5. 切换目标交接 ---- */

TEST_F(SchedViewTest, set_next_writes_the_global_schedule_dot_S_reads)
{
    /*
     * schedule.S 对 gp_new_task 做 `la` + `lw`，所以"下一个任务"必须是这个
     * 全量符号里的 osz_task_t*，不能是别的间接结构。
     */
    osz_sched_ref_t ref = osz_sched_ref_by_tid(5);
    osz_sched_set_next(ref);
    EXPECT_EQ(gp_new_task, &g_tasks[5]);

    EXPECT_EQ(osz_sched_next_ref(), ref);
    EXPECT_EQ(osz_sched_tid_of(osz_sched_next_ref()), 5);
}

TEST_F(SchedViewTest, next_ref_is_null_before_first_set)
{
    EXPECT_EQ(osz_sched_next_ref(), nullptr);
    EXPECT_EQ(osz_sched_tid_of(osz_sched_next_ref()), OSZ_SCHED_TID_NONE);
}

/* ---- 6. 当前任务号 ---- */

TEST_F(SchedViewTest, current_tid_matches_gp_current_task)
{
    EXPECT_EQ(osz_sched_current_tid(), OSZ_SCHED_TID_NONE);

    for (uint16_t tid = 0; tid < OSZ_CFG_TASK_LIMIT; ++tid) {
        gp_current_task = &g_tasks[tid];
        EXPECT_EQ(osz_sched_current_tid(), tid);
    }

    // 野指针（不在任务数组内）必须报 NONE，而不是算出一个巨大 tid。
    osz_task_t outside{};
    gp_current_task = &outside;
    EXPECT_EQ(osz_sched_current_tid(), OSZ_SCHED_TID_NONE);
}

/* ---- 7. 内置任务创建：只转调，不改变语义 ---- */

TEST_F(SchedViewTest, create_builtin_tasks_delegate_and_forward_tid)
{
    uint16_t tid = 0xFFFF;

    EXPECT_EQ(osz_sched_create_idle_task(&tid), kStubRet);
    EXPECT_EQ(tid, 7);
    EXPECT_EQ(g_idle_calls, 1);

    tid = 0xFFFF;
    EXPECT_EQ(osz_sched_create_app_task(&tid), kStubRet);
    EXPECT_EQ(tid, 8);
    EXPECT_EQ(g_app_calls, 1);

    // 返回值必须原样透传：调度器靠它区分 OS_OK 与失败并 OSZ_ERR_RAISE。
    EXPECT_EQ(g_app_calls + g_idle_calls, 2);
}

}  // namespace
