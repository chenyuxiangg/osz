#include "osz_test.h"
#include "task.h"
#include "mem.h"
#include "inner_task_err.h"

/* ============================================================================
 * task 域：[S0.3 欠账] 任务删除自己（delete_running_self）
 *
 * 缺陷（待取证）：osz_delete_task(tid) 对「正在运行的任务自己」不设防：
 *   · inner_del_task_on_running 只清 RUNNING 并置 g_need_preemp = TRUE；
 *   · 接着 osz_free() 把该任务自己的动态栈还给了堆（MEM_NODE_CLR_USED 后又
 *     参与前后合并，堆块头被改写、span 被折叠）；
 *   · 然后 os_schedule() 才做上下文保存 —— 而 save 用的是 **sp**，此刻 sp
 *     正指向刚被释放、甚至已被合并掉的栈内存。
 * 也就是说：上下文被写进一个已归还（可能已并入邻居空闲块）的区域，等它再次
 * 被 malloc 出去就是活生生踩踏。而且任务已被标 FREE、挂到 freelist，却又被
 * 保存了上下文 —— 对象存活状态与调度状态自相矛盾（这正是架构点名的
 * `tsk_state` 语义缺陷在该路径上的具体形态）。
 *
 * 本用例的做法：让一个子任务删掉自己，然后
 *   1) 断言该 tid 已经彻底 FREE 且不再被调度（回归检查）；
 *   2) 反复 malloc/free 同一尺寸，检查堆是否被"僵尸上下文"踩坏。
 * 修复前预期红；修复后（自删除改成「先切栈、后释放」或直接拒绝）预期绿。
 * ========================================================================= */

STATIC volatile uint32_t g_self_del_runs;
STATIC volatile uint32_t g_self_del_done;
STATIC uint16_t         g_self_del_tid;

STATIC void_t tc_self_delete_entry(void_t *arg)
{
    (void)arg;
    g_self_del_runs++;
    g_self_del_tid = osz_get_current_tid();

    /* 删自己：这里之后如果实现正确，本任务永远不该再被调度 */
    osz_delete_task(g_self_del_tid);

    /* 修复后 osz_delete_task 对自删除应当不再返回（切走且不再回来），
     * 走到这一行说明实现仍允许"删完自己继续跑"。 */
    g_self_del_done = 1;
    while (1) {
        osz_msleep(1000);
    }
}

OSZ_TEST(task, delete_running_self, .tags = TC_TAG_FAST, .cost = 4, .timeout_ms = 3000)
{
    void_t *stack = osz_malloc(0x600);
    TC_ASSERT(stack != NULL);

    g_self_del_runs = 0;
    g_self_del_done = 0;
    g_self_del_tid  = 0xFFFF;

    uint16_t tid = 0xFFFF;
    osz_task_params_t params = {
        .name        = (int8_t *)"tself",
        .stack_attr  = STACK_MEM_DYNAMIC,
        .stack_base  = (uintptr_t)stack,
        .stack_size  = 0x600,
        .priority    = TASK_PRIORITY_DEFAULT,
        .thread      = (task_callback_t)tc_self_delete_entry,
        .data        = NULL,
    };
    TC_ASSERT_EQ(osz_create_task(&tid, &params), (uintptr_t)OS_OK);
    osz_task_resume(tid);

    /* 让它跑到自删除那一步 */
    osz_msleep(5);

    /* ① 它确实进过函数体（说明真的执行了自删除路径） */
    TC_ASSERT_EQ(g_self_del_runs, (uintptr_t)1);

    /* ② 该 tid 必须已彻底回收：FREE 且不在任何可调度队列里 */
    TC_ASSERT((TASK_STATE(tid) & TSK_FLAG_FREE) == TSK_FLAG_FREE);

    /* ③ 它绝不能被再次调度：自删除后若继续跑，done 会变 1。
     *    修复前这一步就会红 —— 因为上下文被保存在已释放的栈上，
     *    调度器切回来时等于回到了一个"已死"的任务。 */
    osz_msleep(5);
    TC_ASSERT_EQ(g_self_del_done, (uintptr_t)0);
    TC_ASSERT_EQ(g_self_del_runs, (uintptr_t)1);

    /* ④ 堆完整性：反复申请/释放同尺寸块，若僵尸上下文写进了空闲块，
     *    这里会读到被踩坏的内容（槽位错乱 / 头节点异常）。 */
    for (uint32_t round = 0; round < 8; ++round) {
        uint8_t *p = (uint8_t *)osz_malloc(0x600);
        TC_ASSERT(p != NULL);
        /* 写满再校验，确保真的能安全使用这块内存 */
        for (uint32_t i = 0; i < 0x600; ++i) {
            p[i] = (uint8_t)(i ^ round);
        }
        for (uint32_t i = 0; i < 0x600; ++i) {
            TC_ASSERT_EQ(p[i], (uintptr_t)(uint8_t)(i ^ round));
        }
        osz_free(p);
    }
}
