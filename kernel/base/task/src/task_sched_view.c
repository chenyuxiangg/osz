#include "sched_view.h"
#include "task.h"

/*
 * sched_view 的实现侧（S3.2）。
 *
 * 文件位置的取舍：接口在 L1（`kernel/comm/include/sched_view.h`），实现放在
 * task 模块里，因为只有 task 模块知道 TCB 长什么样。依赖方向因此恒为
 *
 *     schedule/ ──include──> sched_view.h <──include── task/
 *
 * 调度器编译时看不到 `osz_task_t`，也就没有任何办法绕过访问器去读写字段。
 * 反过来，本文件允许 include task.h —— 这是「实现向上知道自己的布局」，
 * 不属于反向依赖。
 *
 * 句柄即 TCB 指针（强转）。为什么不做一层包装结构：
 *   · 调度切换路径上每多一次间接跳转都是实打实的热点开销；
 *   · 包一层 `{ osz_task_t *tcb; }` 只是把指针换个说法，不增加任何保证，
 *     却要在调度器里多传一个结构体指针。
 * 真正的保证来自「头文件里 __osz_sched_view_t 是不完整类型」：调用方拿不到
 * 任何字段，只能调本文件里的访问器。
 */

/*
 * 把句柄还原成 TCB 指针。
 *
 * 注意这里**不做存活校验**：句柄来自调度器自己的就绪队列，来自队列的指针
 * 本来就意味着「当时还活着」。加校验只会把一次 O(1) 的字段访问变成一次
 * 跨模块状态检查，且在真出错时也救不回来（该访问的是已回收的 TCB）。
 */
STATIC osz_task_t *inner_ref_to_tcb(osz_sched_ref_t ref)
{
    return (osz_task_t *)(void_t *)ref;
}

/*
 * tid 合法性判断。
 *
 * 原实现（调度器侧）直接 `&g_tasks[tid]`，越界 tid 会算出数组外的地址 ——
 * 在扁平内存上不会立刻崩，而是静默读写别人，是最难查的一类问题。
 * 这里把边界收敛到一处。
 */
STATIC BOOL inner_tid_is_valid(uint16_t tid)
{
    return (tid < OSZ_CFG_TASK_LIMIT) ? TRUE : FALSE;
}

osz_sched_ref_t osz_sched_ref_by_tid(uint16_t tid)
{
    if (!inner_tid_is_valid(tid)) {
        return NULL;
    }
    return (osz_sched_ref_t)(void_t *)&g_tasks[tid];
}

/*
 * 就绪链节点 → 任务句柄。
 *
 * `tsk_list_free` / `tsk_list_pending` / `tsk_list_ready` 是同一个 union 的三个
 * 名字（见 task.h R2 规则），三者地址相同。这里固定用 `tsk_list_ready` 做
 * STRUCT_ENTRY 的基准成员：只要偏移取的是 union 成员，无论任务当时挂在哪个
 * 队列上，算出来的 TCB 地址都正确。选 ready 是为了让「读这段代码的人」一眼
 * 看出它服务于就绪队列，而不是某个通用链表。
 */
osz_sched_ref_t osz_sched_ref_of_ready_node(osz_list_t *ready_node)
{
    if (ready_node == NULL) {
        return NULL;
    }
    return (osz_sched_ref_t)(void_t *)STRUCT_ENTRY(osz_task_t, tsk_list_ready, ready_node);
}

/*
 * `gp_new_task` 的只读视图。
 *
 * 这个全局被 schedule.S 直接寻址（`la gp_new_task` + `lw`），符号名、类型、
 * 位置都不能动。调度器只经本函数**读**，写走 osz_sched_set_next。
 */
osz_sched_ref_t osz_sched_next_ref(VOID)
{
    return (osz_sched_ref_t)(void_t *)gp_new_task;
}

/*
 * 当前任务号。
 *
 * 直接读 `gp_current_task` 而不是调 osz_get_current_tid()：后者要在内部关一次
 * 中断，而本层全部调用点已经在 SCHEDULE_LOCK 区间内 —— 嵌套关中断虽然正确，
 * 但会在 `is_need_preemp` 这种每个 tick 都跑的路径上多做两次 CSR 读写。
 * 语义等价（同一对符号、同一次指针差换算）。
 */
uint16_t osz_sched_current_tid(VOID)
{
    if (gp_current_task == NULL) {
        return OSZ_SCHED_TID_NONE;
    }
    uint32_t offset = (uint32_t)((uint8_t *)gp_current_task - (uint8_t *)&g_tasks[0]);
    if (offset >= sizeof(osz_task_t) * OSZ_CFG_TASK_LIMIT ||
        (offset % sizeof(osz_task_t)) != 0) {
        return OSZ_SCHED_TID_NONE;
    }
    return (uint16_t)(offset / sizeof(osz_task_t));
}

/*
 * 内置任务创建：一层直通转调。
 *
 * 存在的理由是类型隔离而非行为差异 —— 见 sched_view.h 的注释：调度器不该
 * 看到 osz_task_params_t。这里刻意不加任何额外校验，避免「调度器以为的创建
 * 语义」与「任务模块的创建语义」悄悄分叉。
 */
uint32_t osz_sched_create_idle_task(uint16_t *tid)
{
    return osz_create_idle_task(tid);
}

uint32_t osz_sched_create_app_task(uint16_t *tid)
{
    return osz_create_app_task(tid);
}

BOOL osz_sched_ref_is_valid(osz_sched_ref_t ref)
{
    if (ref == NULL) {
        return FALSE;
    }
    uint16_t tid = osz_sched_tid_of(ref);
    return inner_tid_is_valid(tid);
}

uint16_t osz_sched_tid_of(osz_sched_ref_t ref)
{
    if (ref == NULL) {
        return OSZ_SCHED_TID_NONE;
    }
    /*
     * 直接用指针差算 tid，不复用 osz_get_task_id_by_task_cb：后者会对 NULL
     * assert，而本层的契约是「非法输入安全失败」。两者语义不同，不能合并。
     */
    osz_task_t *tcb = inner_ref_to_tcb(ref);
    if ((uint8_t *)tcb < (uint8_t *)&g_tasks[0] ||
        (uint8_t *)tcb >= (uint8_t *)&g_tasks[OSZ_CFG_TASK_LIMIT]) {
        return OSZ_SCHED_TID_NONE;
    }
    uint32_t offset = (uint32_t)((uint8_t *)tcb - (uint8_t *)&g_tasks[0]);
    if ((offset % sizeof(osz_task_t)) != 0) {
        /* 指到 TCB 中间的指针不是合法任务句柄，宁可报 NONE 也不截断成 tid。 */
        return OSZ_SCHED_TID_NONE;
    }
    return (uint16_t)(offset / sizeof(osz_task_t));
}

uint32_t osz_sched_priority_of(osz_sched_ref_t ref)
{
    if (ref == NULL) {
        return 0;
    }
    return inner_ref_to_tcb(ref)->tsk_priority;
}

uint32_t osz_sched_state_of(osz_sched_ref_t ref)
{
    if (ref == NULL) {
        return 0;
    }
    return inner_ref_to_tcb(ref)->tsk_state;
}

osz_list_t *osz_sched_ready_node(osz_sched_ref_t ref)
{
    if (ref == NULL) {
        return NULL;
    }
    return (osz_list_t *)&inner_ref_to_tcb(ref)->tsk_list_ready;
}

VOID osz_sched_state_set(osz_sched_ref_t ref, uint32_t bits)
{
    if (ref == NULL) {
        return;
    }
    inner_ref_to_tcb(ref)->tsk_state |= bits;
}

VOID osz_sched_state_clr(osz_sched_ref_t ref, uint32_t bits)
{
    if (ref == NULL) {
        return;
    }
    inner_ref_to_tcb(ref)->tsk_state &= ~bits;
}

VOID osz_sched_set_next(osz_sched_ref_t ref)
{
    if (ref == NULL) {
        return;
    }
    gp_new_task = inner_ref_to_tcb(ref);
}
