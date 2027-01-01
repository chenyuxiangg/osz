#include "comm.h"
#include "pri_queue.h"
#include "mem.h"
#include "task.h"
#include "schedule.h"
#include "inner_task_err.h"
#include "timer.h"
#include "barrier.h"

#define MS_PER_SECOND       (1000)

STATIC uint8_t SECTION_KERNEL_INIT_DATA g_idle_task_stack[OSZ_CFG_TASK_STACK_DEFAULT_SIZE];
STATIC uint8_t SECTION_KERNEL_INIT_DATA g_app_task_stack[OSZ_CFG_TASK_STACK_DEFAULT_SIZE];
STATIC osz_list_t SECTION_KERNEL_INIT_DATA g_freelist;
STATIC osz_list_t SECTION_KERNEL_INIT_DATA g_pendlist;
STATIC uint32_t     SECTION_KERNEL_INIT_DATA g_task_sortlink_bitmap;
STATIC osz_sortlink_t  SECTION_KERNEL_INIT_DATA g_task_sortlink;
osz_task_t         *gp_new_task __attribute__((section(".data")));
osz_task_t         *gp_current_task __attribute__((section(".data")));
osz_task_t SECTION_KERNEL_INIT_DATA g_tasks[OSZ_CFG_TASK_LIMIT] = { 0 };

/*
* description:
*   当任务第一次进入时，a0会保存task_id的值，因此会直接调用任务所对应的
*   回调函数；当任务主动调度时，mepc会被置为ra，详见save_current_task
*/
STATIC void_t inner_task_handler(uint16_t task_id)
{
    g_tasks[task_id].tsk_entry(g_tasks[task_id].data);
}

STATIC void_t inner_task_exit()
{
    uint16_t task_id = osz_get_current_tid();
    osz_delete_task(task_id);
}

STATIC void_t idle_task_thread(void_t *data)
{
    while(1) {
        wfi();
    }
}

STATIC SECTION_KERNEL_INIT_TEXT uint32_t inner_task_module_init(void_t)
{
    if (OSZ_CFG_TASK_LIMIT <= 0) {
        return TASK_INIT_TASK_MAX_NUM_INVALID_ERR;
    }

    dlink_init(&g_freelist);
    dlink_init(&g_pendlist);
    sortlink_init(&g_task_sortlink);

    for (uint32_t i = 0; i < OSZ_CFG_TASK_LIMIT; ++i) {
        // init task state
        g_tasks[i].tsk_state = (int8_t)TSK_FLAG_FREE;
        // init task list
        dlink_insert_tail(&g_freelist, (TASK_LIST(i, free)));
    }
    return OS_OK;
}
MODULE_INIT(inner_task_module_init, l1)

STATIC uint32_t inner_task_insert_sortlink(osz_sortlink_t *link)
{
    g_task_sortlink_bitmap |= (1 << osz_get_current_tid());
    return sortlink_insert(&g_task_sortlink, link);
}

STATIC bool_t inner_task_sortlink_is_mounted(uint32_t task_id)
{
    return ((g_task_sortlink_bitmap >> task_id) & 0x1);
}

STATIC bool_t inner_task_pending_is_mounted(uint32_t task_id)
{
    if (task_id >= OSZ_CFG_TASK_LIMIT) {
        return FALSE;
    }
    return ((TASK_STATE(task_id) & TSK_FLAG_PENDING) == TSK_FLAG_PENDING);
}

STATIC uint32_t inner_task_delete_sortlink(osz_sortlink_t *link, uint16_t task_id)
{
    g_task_sortlink_bitmap &= ~(1 << task_id);
    return sortlink_delete(&g_task_sortlink, link);
}

STATIC uint32_t inner_check_params(osz_task_params_t *params)
{
    ASSERT(params);
    if (params->name == NULL) {
        return TASK_CREATE_CHECK_NAME_ERR;
    }
    if (params->stack_base == NULL) {
        return TASK_CREATE_CHECK_STACK_BASE_ERR;
    }
    if (params->stack_size <= 0) {
        return TASK_CREATE_CHECK_STACK_SIZE_ERR;
    }
    if (params->thread == NULL) {
        return TASK_CREATE_CHECK_TASK_ENTRY_ERR;
    }
    return OS_OK;
}

STATIC osz_task_t *inner_get_free_task_cb(void_t)
{
    osz_task_t *next_cb = NULL;
    if (DLINK_EMPTY(&g_freelist)) {
        return next_cb;
    }
    uint32_t intSave = 0;
    TASK_INT_LOCK(&intSave);
    osz_list_t *next_free_node = dlink_del_node(g_freelist.next);
    TASK_INT_UNLOCK(intSave);
    next_cb = STRUCT_ENTRY(osz_task_t, tsk_list_free, next_free_node);
    return next_cb;
}

STATIC void_t inner_new_task_fill_context(uint32_t task_id)
{
    // need to config mepc、mstatus、sp
    osz_task_context_t *context = (osz_task_context_t *)(g_tasks[task_id].tsk_stack_top - sizeof(osz_task_context_t));
    ((uint32_t *)context)[0] = TASK_CONTEXT_INIT_BASE_VALUE;
    for (int i = 1; i < sizeof(osz_task_context_t)/sizeof(uint32_t); ++i) {
        ((uint32_t *)context)[i] = ((uint32_t *)context)[i-1] + TASK_CONTEXT_INIT_STEP;
    }
    context->mepc = (uint32_t)inner_task_handler;
    context->mstatus = MSTATUS_MPP | MSTATUS_MPIE;  // must be set 3 to mpp，otherwith mret will be enter trap
    context->a0 = task_id;
    context->ra = (uint32_t)inner_task_exit;
    g_tasks[task_id].tsk_context_pointer = (uintptr_t)context;
}

STATIC void_t inner_new_task_fill_magic_for_stack(osz_task_params_t *params)
{
    // must be keep stack_size align to 16
    for (uint32_t i = 0; i < params->stack_size/sizeof(uint32_t); ++i) {
        ((uint32_t *)params->stack_base)[i] = TASK_STACK_INIT_MAGIC;
    }
}

STATIC void_t inner_new_task_stack_init(uint16_t task_id, osz_task_params_t *params)
{
    /* osz_create_task has checkd params */
    g_tasks[task_id].tsk_stack_top = params->stack_base + params->stack_size;

    g_tasks[task_id].tsk_stack_size = params->stack_size;
    inner_new_task_fill_magic_for_stack(params);
    inner_new_task_fill_context(task_id);
}

STATIC void_t inner_new_task_init(uint16_t task_id, osz_task_params_t *params)
{
    /* osz_create_task has checkd params */
    TASK_NAME(task_id) = params->name;
    TASK_THREAD(task_id) = params->thread;
    TASK_DATA(task_id) = params->data;
    TASK_STACK_ATTR(task_id) = params->stack_attr;
    TASK_PRIORITY(task_id) = params->priority;
    /* 基础优先级只在创建时写一次；之后 tsk_priority 可能被优先级继承临时改高 */
    TASK_BASE_PRIORITY(task_id) = params->priority;
    TASK_STATUS_CLEAN(task_id, TSK_FLAG_FREE);
    TASK_STATUS_SET(task_id, TSK_FLAG_PENDING);
    dlink_insert_tail(&g_pendlist, TASK_LIST(task_id, pending));
    return inner_new_task_stack_init(task_id, params);
}

STATIC void_t inner_del_task_on_ready(uint16_t task_id)
{
    // need to dequeue
    pri_queue_dequeue(g_tasks[task_id].tsk_priority, (TASK_LIST(task_id, ready)));

    // change task state
    TASK_STATUS_CLEAN(task_id, TSK_FLAG_READY);
    g_need_preemp = FALSE;
}

STATIC void_t inner_del_task_on_running(uint16_t task_id)
{
    TASK_STATUS_CLEAN(task_id, TSK_FLAG_RUNNING);
    g_need_preemp = TRUE;
}

STATIC void_t inner_del_task_on_pending(uint16_t task_id)
{
    TASK_STATUS_CLEAN(task_id, TSK_FLAG_PENDING);
    g_need_preemp = FALSE;
}

STATIC void_t inner_del_task_on_blocking(uint16_t task_id)
{
    /* 必须在清标志之前把任务从超时链上摘掉：sortlink 的拆除是按「该任务是否
     * 已挂载」判断的，若先清 BLOCKING 再摘，任务已被移出队列但 bitmap 位还在，
     * 定时器到期后 inner_task_check_timeout 仍会把它当成有效任务处理（此时它的
     * 动态栈可能已被 osz_free）。 */
    if (inner_task_sortlink_is_mounted(task_id)) {
        osz_sortlink_t *sl = STRUCT_ENTRY(osz_sortlink_t, list, TASK_LIST(task_id, blocking));
        inner_task_delete_sortlink(sl, task_id);
    }
    TASK_STATUS_CLEAN(task_id, TSK_FLAG_BLOCKING);
    g_need_preemp = FALSE;
}

STATIC void_t inner_task_ready2pend(uint16_t task_id)
{
    TASK_STATUS_CLEAN(task_id, TSK_FLAG_READY);
    pri_queue_dequeue(TASK_PRIORITY(task_id), TASK_LIST(task_id, ready));
}

STATIC void_t inner_task_run2pend(uint16_t task_id)
{
    TASK_STATUS_CLEAN(task_id, TSK_FLAG_RUNNING);
}

STATIC void_t inner_task_block2pend(uint16_t task_id)
{
    TASK_STATUS_CLEAN(task_id, TSK_FLAG_BLOCKING);
    osz_sortlink_t *sl = STRUCT_ENTRY(osz_sortlink_t, list, TASK_LIST(task_id, blocking));
    inner_task_delete_sortlink(sl, task_id);
}

STATIC void_t inner_task_check_timeout(void_t)
{
    uint32_t intSave = 0;
    TASK_INT_LOCK(&intSave);
    osz_sortlink_t *sl = STRUCT_ENTRY(osz_sortlink_t, list, SORTLINK_LIST(g_task_sortlink).next);
    if (PSORTLINK_TIMEOUT(sl) != 0) {
        PSORTLINK_TIMEOUT(sl) -= 1;
    } else {
        do {
            osz_task_t *task = STRUCT_ENTRY(osz_task_t, tsk_list_blocking, sl);
            uint16_t task_id = osz_get_task_id_by_task_cb(task);
            TASK_STATUS_CLEAN(task_id, TSK_FLAG_BLOCKING);
            TASK_STATUS_SET(task_id, TSK_FLAG_READY);
            inner_task_delete_sortlink(sl, task_id);
            if (inner_task_pending_is_mounted(task_id)) {
                TASK_STATUS_CLEAN(task_id, TSK_FLAG_PENDING);
                dlink_del_node(TASK_LIST(task_id, pending));
            }
            pri_queue_enqueue(TASK_PRIORITY(task_id), TASK_LIST(task_id, ready), EQ_MODE_TAIL);
            sl = STRUCT_ENTRY(osz_sortlink_t, list, SORTLINK_LIST(g_task_sortlink).next);
        } while((sl != NULL) && (PSORTLINK_TIMEOUT(sl) == 0));
        g_need_preemp = TRUE;
    }
    TASK_INT_UNLOCK(intSave);
}

STATIC void_t inner_task_check_preemp(void_t)
{
    uint32_t intSave = 0;
    TASK_INT_LOCK(&intSave);
    g_need_preemp = (pri_queue_get_bitmap_low_bit() != OS_NOK) ? TRUE : FALSE;
    TASK_INT_UNLOCK(intSave);
}

/* ======== external interface ======== */

uint32_t osz_create_task(uint16_t *task_id, osz_task_params_t *params)
{
    uint32_t check_ret = OS_OK;
    check_ret = inner_check_params(params);
    if (check_ret != OS_OK) {
        return check_ret;
    }

    osz_task_t *free_task_cb = inner_get_free_task_cb();
    if (free_task_cb == NULL) {
        return TASK_CREATE_TASK_OVER_LIMIT_ERR;
    }

    *task_id = TASK_GET_TASKID_BY_TASKCB(free_task_cb);
    inner_new_task_init(*task_id, params);
    return OS_OK;
}

void_t osz_delete_task(uint32_t task_id)
{
    uint32_t intSave = 0;
    TASK_INT_LOCK(&intSave);
    if (task_id >= OSZ_CFG_TASK_LIMIT) {
        /* 提前返回也必须解锁：ARCH_INT_UNLOCK 是把保存的 mstatus 写回去，
         * 漏掉它等于把 MIE 永久清零，系统从此再也不响应 tick。
         * 注意 raise 要放在解锁**之后**：它内部有自己的临界区，
         * 嵌套关中断虽然能工作，但会让"谁负责解锁"这件事变得难读。 */
        TASK_INT_UNLOCK(intSave);
        (void)OSZ_ERR_RAISE(TASK_WAKE_TASK_ID_NOT_EXIST);
        return;
    }
    if (TASK_STATE(task_id) == TSK_FLAG_FREE) {
        TASK_INT_UNLOCK(intSave);
        (void)OSZ_ERR_RAISE(TASK_WAKE_TASK_ID_NOT_EXIST);
        return;
    }
    /* 用位判断而不是 switch(TASK_STATE) 精确匹配：任务状态是标志位组合，
     * 阻塞等待的常见状态是 PENDING|BLOCKING(0x18)，精确匹配会全部落到 default，
     * 结果 pend_list 与 sortlink 双残留。这里按位逐个清理，且顺序固定为
     * 「先从 sortlink 摘下 → 再从 pend/ready 队列摘下」。
     * tsk_list_* 是 union，同一时刻任务只会挂在其中一个队列上，因此彼此互斥。 */
    uint32_t state = TASK_STATE(task_id);
    if ((state & TSK_FLAG_BLOCKING) == TSK_FLAG_BLOCKING) {
        inner_del_task_on_blocking(task_id);
    }
    if ((state & TSK_FLAG_PENDING) == TSK_FLAG_PENDING) {
        inner_del_task_on_pending(task_id);
        /* dlink_del_node 假定节点已挂链（pre/next 非空），先确认再摘 */
        if (TASK_LIST(task_id, pending)->next != NULL) {
            dlink_del_node(TASK_LIST(task_id, pending));
        }
    }
    if ((state & TSK_FLAG_READY) == TSK_FLAG_READY) {
        inner_del_task_on_ready(task_id);
    }
    if ((state & TSK_FLAG_RUNNING) == TSK_FLAG_RUNNING) {
        inner_del_task_on_running(task_id);
    }
    // free stack mem
    if (TASK_STACK_ATTR(task_id) == STACK_MEM_DYNAMIC) {
        osz_free((void *)(g_tasks[task_id].tsk_stack_top - g_tasks[task_id].tsk_stack_size));
    }
    // mount task_id to free list
    TASK_STATE(task_id) |= TSK_FLAG_FREE;
    dlink_insert_tail(&g_freelist, (TASK_LIST(task_id, free)));

    if (g_need_preemp == TRUE) {
        os_schedule();
    }
    TASK_INT_UNLOCK(intSave);
}

uint32_t osz_create_idle_task(uint16_t *task_id)
{
    osz_task_params_t params = {
        .name = "idle",
        .stack_attr = STACK_MEM_STATIC,
        .stack_base = (uintptr_t)&g_idle_task_stack,
        .stack_size = OSZ_CFG_TASK_STACK_DEFAULT_SIZE,
        .priority = TASK_PRIORITY_DEFAULT,
        .thread = (task_callback_t)idle_task_thread,
        .data = NULL
    };
    uint32_t ret = OS_OK;
    ret = osz_create_task(task_id, &params);
    if (ret != OS_OK) {
        return ret;
    }
    osz_task_resume(*task_id);
    return ret;
}

uint32_t osz_create_app_task(uint16_t *task_id)
{
    osz_task_params_t params = {
        .name = "app_main",
        .stack_attr = STACK_MEM_STATIC,
        .stack_base = (uintptr_t)&g_app_task_stack,
        .stack_size = OSZ_CFG_TASK_STACK_DEFAULT_SIZE,
        .priority = TASK_PRIORITY_DEFAULT,
        .thread = (task_callback_t)app_main,
        .data = NULL
    };
    uint32_t ret = OS_OK;
    ret = osz_create_task(task_id, &params);
    if (ret != OS_OK) {
        return ret;
    }
    osz_task_resume(*task_id);
    return ret;
}

uint32_t osz_get_current_tid()
{
    uint32_t intsave = 0;
    ARCH_INT_LOCK(intsave);
    uint32_t id = osz_get_task_id_by_task_cb(gp_current_task);
    ARCH_INT_UNLOCK(intsave);
    return id;
}

osz_task_t *osz_get_taskcb_by_tid(uint32_t tid)
{
    if (tid < 0 || tid >= OSZ_CFG_TASK_LIMIT) {
        return NULL;
    }
    return &g_tasks[tid];
}

uint32_t osz_get_task_priotity_by_tid(uint32_t tid)
{
    return g_tasks[tid].tsk_priority;
}

uint32_t osz_set_task_priotity_by_tid(uint32_t tid, uint32_t new_pri)
{
    uint32_t intSave = 0;
    uint32_t old_pri;

    if (tid >= OSZ_CFG_TASK_LIMIT) {
        (void)OSZ_ERR_RAISE(TASK_WAKE_TASK_ID_NOT_EXIST);
        return OS_NOK;
    }

    TASK_INT_LOCK(&intSave);

    old_pri = g_tasks[tid].tsk_priority;

    if (old_pri == new_pri) {
        TASK_INT_UNLOCK(intSave);
        return old_pri;
    }

    /*
     * 这是**显式改优先级**（调用方主动要求），因此基础优先级也跟着改。
     * 与优先级继承不同：继承只动 tsk_priority，回落时用 tsk_base_priority。
     * 如果把继承也写成改 base，锁释放后就再也回不到原来的优先级了。
     */
    TASK_BASE_PRIORITY(tid) = new_pri;

    /*
     * 关键：字段与**队列**必须一起改（B015）。
     *
     * 调度器按 pri_queue 选下一个任务，不看 tsk_priority。所以只改字段等于
     * "优先级显示已变、实际调度顺序没变"—— 而完整优先级继承（PI）的全部
     * 效果恰恰依赖"提高优先级能真的让它更早被调度"。只改字段的 PI 是一次
     * 纯状态写入，看着有值、一点用不顶。
     *
     * 只在任务确实处于 READY 时才动队列：
     *   RUNNING / BLOCKING / PENDING / FREE 的任务都不在 ready 队列上，
     *   硬摘一个不在其中的节点会破坏 pri_queue 的位图与链表一致性 ——
     *   那种损坏要等到后面某次调度才表现为"任务凭空消失"，极难定位。
     */
    if ((TASK_STATE(tid) & TSK_FLAG_READY) == TSK_FLAG_READY) {
        /* 先摘旧队列，再改字段，最后按新优先级入队：顺序固定，
         * 避免"字段已改、节点还在旧队列"这个中间态被 tick 观察到 */
        (void)pri_queue_dequeue((UINT8)old_pri, TASK_LIST(tid, ready));
        g_tasks[tid].tsk_priority = new_pri;
        (void)pri_queue_enqueue((UINT8)new_pri, TASK_LIST(tid, ready), EQ_MODE_TAIL);
    } else {
        g_tasks[tid].tsk_priority = new_pri;
    }

    /*
     * 如果被改的是"就绪队列里最高优先级的那个"，抢占条件可能刚刚成立。
     * 这里只置标志，不直接调度：本函数会被 mutex 的 PI 路径在临界区内调用，
     * 在临界区里切换上下文会让锁的持有关系整体错位。
     */
    if (pri_queue_get_bitmap_low_bit() != OS_NOK) {
        g_need_preemp = TRUE;
    }

    TASK_INT_UNLOCK(intSave);
    return old_pri;
}

/*
 * 优先级继承：只改生效优先级，队列键随之变化（调度器按 tsk_priority 入队）。
 *
 * 调用约束：必须在关中断区间内调用，且调用方（mutex）已确认 tid 有效。
 * 这里的重排逻辑与 osz_set_task_priotity_by_tid 一致 —— 只改字段不重排队列
 * 会让"优先级变了"与"实际调度顺序"脱节（B015）。
 */
void_t osz_task_set_effective_priority(uint32_t tid, uint32_t pri)
{
    if (tid >= OSZ_CFG_TASK_LIMIT) {
        return;
    }
    uint32_t intSave = 0;
    TASK_INT_LOCK(&intSave);

    uint32_t old_pri = g_tasks[tid].tsk_priority;
    if (old_pri != pri) {
        if ((TASK_STATE(tid) & TSK_FLAG_READY) == TSK_FLAG_READY) {
            (void)pri_queue_dequeue((UINT8)old_pri, TASK_LIST(tid, ready));
            g_tasks[tid].tsk_priority = pri;
            (void)pri_queue_enqueue((UINT8)pri, TASK_LIST(tid, ready), EQ_MODE_TAIL);
        } else {
            g_tasks[tid].tsk_priority = pri;
        }
        if (pri_queue_get_bitmap_low_bit() != OS_NOK) {
            g_need_preemp = TRUE;
        }
    }

    TASK_INT_UNLOCK(intSave);
}

/*
 * 回落到基础优先级。**这是优先级继承唯一的退场路径**。
 *
 * 泄漏一次就够毁掉整个系统：持有者停在继承来的高优先级上，会长期霸占 CPU，
 * 而现场只会表现为"某个低优先级任务莫名其妙跑得飞快、别的任务很卡"，
 * 没有任何错误码。
 */
void_t osz_task_restore_base_priority(uint32_t tid)
{
    if (tid >= OSZ_CFG_TASK_LIMIT) {
        return;
    }
    osz_task_set_effective_priority(tid, g_tasks[tid].tsk_base_priority);
}

uint16_t osz_get_task_id_by_task_cb(osz_task_t *tcb)
{
    ASSERT(tcb);
    return (((uint8_t *)tcb - (uint8_t *)&g_tasks[0]) / sizeof(osz_task_t));
}

/*
* This function dont release CPU.
*/
void_t osz_udelay(uint64_t usec)
{
    uint64_t tick = usec / OSZ_CFG_TASK_TICK_PER_US;
    uint64_t pre_time_stamp = 0;
    uint64_t cur_time_stamp = 0;
    drv_timer_get_time_stamp(&pre_time_stamp);
    do {
        drv_timer_get_time_stamp(&cur_time_stamp);
    } while(tick > (cur_time_stamp - pre_time_stamp));
}

/*
* This function will release CPU.
*/
void_t osz_msleep(uint64_t msec)
{
    uint32_t intSave = 0;
    uint64_t tick = (msec * SYSTEM_BASE_FREQ / MS_PER_SECOND) / CYCLES_PER_TICK;
    uint16_t task_id = osz_get_current_tid();
    TASK_INT_LOCK(&intSave);
    TASK_STATUS_CLEAN(task_id, TSK_FLAG_RUNNING);
    TASK_STATUS_SET(task_id, TSK_FLAG_BLOCKING);
    osz_sortlink_t *sl = STRUCT_ENTRY(osz_sortlink_t, list, TASK_LIST(task_id, blocking));
    if (inner_task_sortlink_is_mounted(task_id)) {
        inner_task_delete_sortlink(sl, task_id);
    }
    PSORTLINK_TIMEOUT(sl) = tick;
    inner_task_insert_sortlink(sl);
    os_schedule();
    TASK_INT_UNLOCK(intSave);
}

void_t osz_update_task(void_t)
{
    if (!DLINK_EMPTY(&SORTLINK_LIST(g_task_sortlink))) {
        inner_task_check_timeout();
    }
    inner_task_check_preemp();
}

void_t osz_task_suspend(uint16_t task_id)
{
    uint32_t intSave = 0;
    TASK_INT_LOCK(&intSave);
    if (TASK_STATE(task_id) == TSK_FLAG_PENDING || TASK_STATE(task_id) == TSK_FLAG_FREE) {
        TASK_INT_UNLOCK(intSave);
        (void)OSZ_ERR_RAISE(TASK_WAKE_TASK_ID_NOT_EXIST);
        return;
    }
    osz_task_flags_t status = TASK_STATE(task_id);
    switch(status) {
        case TSK_FLAG_READY:
            inner_task_ready2pend(task_id);
            break;
        case TSK_FLAG_RUNNING:
            inner_task_run2pend(task_id);
            break;
        case TSK_FLAG_BLOCKING:
            inner_task_block2pend(task_id);
            break;
        default:
            break;
    }
    TASK_STATUS_SET(task_id, TSK_FLAG_PENDING);
    dlink_insert_tail(&g_pendlist, TASK_LIST(task_id, pending));
    TASK_INT_UNLOCK(intSave);
    if (status == TSK_FLAG_RUNNING) {
        os_schedule();
    }
}

void_t osz_task_resume(uint16_t task_id)
{
    uint32_t intSave = 0;
    TASK_INT_LOCK(&intSave);
    TASK_STATUS_CLEAN(task_id, TSK_FLAG_PENDING);
    TASK_STATUS_SET(task_id, TSK_FLAG_READY);
    dlink_del_node(TASK_LIST(task_id, pending));
    pri_queue_enqueue(TASK_PRIORITY(task_id), TASK_LIST(task_id, ready), EQ_MODE_HEAD);
    TASK_INT_UNLOCK(intSave);
}

void_t osz_task_yeild()
{
    uint32_t intSave = 0;
    uint16_t task_id = osz_get_current_tid();
    if (TASK_STATE(task_id) != TSK_FLAG_RUNNING) {
        (void)OSZ_ERR_RAISE(TASK_WAKE_TASK_ID_NOT_EXIST);
        return;
    }
    TASK_INT_LOCK(&intSave);
    TASK_STATUS_CLEAN(task_id, TSK_FLAG_RUNNING);
    TASK_STATUS_SET(task_id, TSK_FLAG_READY);
    pri_queue_enqueue(TASK_PRIORITY(task_id), TASK_LIST(task_id, ready), EQ_MODE_TAIL);
    TASK_INT_UNLOCK(intSave);
}

uint32_t osz_task_wait(uint64_t timeout)
{
    if (timeout == 0) {
        return TASK_NO_WAIT_ERR;
    }
    if (timeout == WAIT_FOREVER) {
        os_schedule();
        return TASK_WAIT_WAKE_UP_ERR;
    }
    osz_msleep(timeout);
    return TASK_WAIT_TIMEOUT_ERR;
}

uint32_t osz_task_wake(uint16_t task_id)
{
    if (task_id < 0 || task_id >= OSZ_CFG_TASK_LIMIT) {
        return TASK_WAKE_TASK_ID_NOT_EXIST;
    }
    
    uint32_t intSave = 0;
    TASK_INT_LOCK(&intSave);
    if ((TASK_STATE(task_id) & TSK_FLAG_BLOCKING) == TSK_FLAG_BLOCKING) {
        TASK_STATUS_CLEAN(task_id, TSK_FLAG_BLOCKING);
        osz_sortlink_t *sl = STRUCT_ENTRY(osz_sortlink_t, list, TASK_LIST(task_id, blocking));
        inner_task_delete_sortlink(sl, task_id);
    }
    if ((TASK_STATE(task_id) & TSK_FLAG_PENDING) == TSK_FLAG_PENDING) {
        TASK_STATUS_CLEAN(task_id, TSK_FLAG_PENDING);
        dlink_del_node(TASK_LIST(task_id, pending));
    }
    TASK_STATUS_SET(task_id, TSK_FLAG_READY);
    pri_queue_enqueue(TASK_PRIORITY(task_id), TASK_LIST(task_id, ready), EQ_MODE_TAIL);
    TASK_INT_UNLOCK(intSave);
    return OS_OK;
}

void_t switch_hook(void_t)
{
    return;
}