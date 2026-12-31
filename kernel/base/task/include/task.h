#ifndef __TASK_NEW_H__
#define __TASK_NEW_H__
#include "comm.h"
#include "arch_adapter.h"
#include "dlink.h"
#include "sortlink.h"

typedef void_t (*task_callback_t)(void_t *data);

#define TASK_CB_SIZE        (sizeof(osz_task_t))

#define TASK_CONTEXT_INIT_BASE_VALUE        0x00000000
#define TASK_CONTEXT_INIT_STEP              0x01010101
#define TASK_STACK_INIT_MAGIC               0x5A5AA5A5
#define TASK_MSTATUS_M                      (MSTATUS_MPIE | MSTATUS_MIE)
#define TASK_PRIORITY_DEFAULT               OSZ_CFG_TASK_PRI_LOWEST
#define WAIT_FOREVER                        (0xFFFFFFFF)

#define TASK_NAME(task_id)                  (g_tasks[(task_id)].tsk_name)
#define TASK_THREAD(task_id)                (g_tasks[(task_id)].tsk_entry)
#define TASK_STACK_TOP(task_id)             (g_tasks[(task_id)].tsk_stack_top)
#define TASK_STACK_SIZE(task_id)            (g_tasks[(task_id)].tsk_stack_size)
#define TASK_STACK_SP(task_id)              (g_tasks[(task_id)].tsk_context_pointer)
/*
 * 生效优先级（TASK_PRIORITY）与基础优先级（TASK_BASE_PRIORITY）是两个字段。
 *
 * 为什么要拆（S2.8b 完整 PI）：
 *   tsk_priority       —— 调度器真正使用的键，pri_queue 按它入队。优先级继承
 *                         时**临时**改成等待者的最高优先级，好让持锁者尽快
 *                         跑完临界区。
 *   tsk_base_priority  —— 任务创建时指定的、不会因继承而改变的原始优先级。
 *                         释放锁后必须回落到这里，否则持锁者会永远以高优先级
 *                         运行，把同优先级的其它任务饿死。
 *
 * 关键设计：TASK_PRIORITY 保持"生效优先级"的语义不变，因此调度器
 * （preemption.c 里 6 处入队/出队）**一行都不用改**。这个宏的名字如果反过来
 * 表示基础优先级，所有调度代码都会在不报错的情况下按错误的键入队。
 */
#define TASK_PRIORITY(task_id)              (g_tasks[(task_id)].tsk_priority)
#define TASK_BASE_PRIORITY(task_id)         (g_tasks[(task_id)].tsk_base_priority)
#define TASK_STATE(task_id)                 (g_tasks[(task_id)].tsk_state)
#define TASK_DATA(task_id)                  (g_tasks[(task_id)].data)
#define TASK_STACK_ATTR(task_id)            (g_tasks[(task_id)].tsk_stack_attr)
#define TASK_LIST(task_id, list_name)       ((osz_list_t *)&(g_tasks[(task_id)].tsk_list_##list_name))
#define TASK_STATUS_CLEAN(task_id, st)       (g_tasks[(task_id)].tsk_state &= (~(st)))
#define TASK_STATUS_SET(task_id, st)         (g_tasks[(task_id)].tsk_state |= (st))
#define TASK_GET_TASKID_BY_TASKCB(ptask_cb) (((int8_t *)(ptask_cb) - (int8_t *)&(g_tasks[0]))/sizeof(osz_task_t))
#define TASK_EVENT_OP(task_id)              (g_tasks[(task_id)].tsk_event_op)
#define TASK_EVENT_WAIT(task_id)            (g_tasks[(task_id)].tsk_event_wait_set)
#define TASK_EVENT_OCCUR(task_id)           (g_tasks[(task_id)].tsk_event.event_occur)

#define TASK_INT_LOCK(pintSave) do { \
    ARCH_INT_LOCK(*pintSave); \
    (void_t)intSave; \
} while(0)

#define TASK_INT_UNLOCK(intSave) do { \
    ARCH_INT_UNLOCK(intSave); \
} while(0)

/*
 * tsk_state 语义契约（架构点名的既有缺陷，此处先固化语义，重构留到 S2）
 * ---------------------------------------------------------------------------
 * 这个 8 bit 字段同时承担了两件事，而两件事的取值范围并不同构：
 *
 *   ① **对象存活**：FREE 表示 TCB 已回收到 g_freelist，可以被复用。
 *   ② **调度状态**：RUNNING / READY / PENDING / BLOCKING 描述「它在哪个队列上」。
 *
 * 由此产生三条必须遵守的规则，违反任意一条都会出现「状态说 A、实际在 B」：
 *
 *   R1. 它是**位组合**，不是枚举。阻塞等待的常见值是 PENDING|BLOCKING(0x18)。
 *       因此禁止 `switch (TASK_STATE(tid))` 精确匹配 —— 分支会全部落到 default。
 *       判断一律用按位与，例如 (state & TSK_FLAG_BLOCKING) == TSK_FLAG_BLOCKING。
 *   R2. tsk_list_* 是 union：同一时刻只挂在 free / pending / ready 之一，
 *       而 blocking 是独立的 sortlink。所以「摘链」必须先 sortlink 后 union 节点。
 *   R3. FREE 与其它位**互斥**。把 FREE 与调度位同时置位，等于「这块 TCB 已可被
 *       复用」和「它还在某个队列里」同时成立 —— osz_delete_task 的自删除路径
 *       正是这种组合的来源（先把自己标 FREE 并释放栈，再由调度器保存上下文）。
 *
 * 这三条目前靠调用点自觉维持，没有类型层面的保证；S2 拆成
 * `alive:1 + sched_state:3` 两个字段后，R3 将由类型本身排除。
 */
typedef enum __osz_task_flags_t {
    TSK_FLAG_FREE       = 1,
    TSK_FLAG_RUNNING    = 2,
    TSK_FLAG_READY      = 4,
    TSK_FLAG_PENDING    = 8,        // 不支持超时
    TSK_FLAG_BLOCKING   = 16,       // 支持超时唤醒
} osz_task_flags_t;

typedef struct __osz_task_context_t{
    uint32_t  s0;
    uint32_t  s1;
    uint32_t  s2;
    uint32_t  s3;
    uint32_t  s4;
    uint32_t  s5;
    uint32_t  s6;
    uint32_t  s7;
    uint32_t  s8;
    uint32_t  s9;
    uint32_t  s10;
    uint32_t  s11;

    uint32_t  mepc;
    uint32_t  mstatus;
    uint32_t  reserv_1;
    uint32_t  reserv_2;

    uint32_t  t6;
    uint32_t  t5;
    uint32_t  t4;
    uint32_t  t3;
    uint32_t  a7;
    uint32_t  a6;
    uint32_t  a5;
    uint32_t  a4;
    uint32_t  a3;
    uint32_t  a2;
    uint32_t  a1;
    uint32_t  a0;
    uint32_t  t2;
    uint32_t  t1;
    uint32_t  t0;
    uint32_t  ra;
} osz_task_context_t;

typedef enum __osz_task_stack_attr_t{
    STACK_MEM_STATIC = 0,
    STACK_MEM_DYNAMIC = 1
} osz_task_stack_attr_t;

typedef struct __osz_task_t {
    uintptr_t             tsk_context_pointer;        // save context info, must need to be first
    int8_t                *tsk_name;
    uintptr_t             tsk_stack_top;
    task_callback_t       tsk_entry;
    uint32_t              tsk_stack_size : 16;
    uint32_t              tsk_priority : 16;
    void_t                *data;                      // usually, this filed use to tsk_entry params. if task is used param, this field life must be keeping to task end, suggest defined with malloc.
    uint32_t              tsk_state : 8;              // 位域标志组合，见下方“tsk_state 语义契约”
    uint32_t              tsk_stack_attr : 1;         // task stack attrubute, like: static mem or dynamic mem.
    /*
     * 基础优先级（S2.8b）：创建时指定，优先级继承只改 tsk_priority、
     * 从不改这里；释放锁时据此回落。占 8 bit（优先级上限 OSZ_CFG_TASK_PRI_LOWEST=31）。
     * 从原来的 tsk_reserve(23) 里切出，TCB 尺寸不变。
     */
    uint32_t              tsk_base_priority : 8;
    uint32_t              tsk_reserve : 15;           // reserve field, used to keep osz_task_t align to 32bit.
    union {
        osz_list_t        tsk_list_free;              // free task list, because task only one state at same time.
        osz_list_t        tsk_list_pending;           // pending task list
        osz_list_t        tsk_list_ready;             // ready task list
    };
    osz_sortlink_t        tsk_list_blocking;          // specially, block state need to check timeout, so use TASK_SORT_LINK.
    uint32_t              tsk_event_wait_set;
    uint32_t              tsk_event_op;
} osz_task_t;

typedef struct __osz_task_params_t {
    int8_t                  *name;
    uintptr_t               stack_base;
    uint32_t                stack_size;
    osz_task_stack_attr_t   stack_attr;
    task_callback_t         thread;
    uint32_t                priority;
    void_t                  *data;                      // if task has any data for params, this field must be keeping life cycle.
} osz_task_params_t;

/*
* 后续优化task模块会使用下边的数据结构，主要将task模块与其他模块解耦，使用钩子的方式
*/
// typedef enum {
//     TASK_HOOK_SCHEDULE = 0,
//     TASK_HOOK_MEM_ALLOC,
//     TASK_HOOK_MEM_FREE,
//     TASK_HOOK_END,
// } TASK_HOOK;
// typedef void_t (*task_hook_callback_type)(void_t *);

// typedef struct {
//     task_hook_callback_type func;
//     void_t                    *func_param;
// } TASK_HOOK_INFO;

// extern TASK_HOOK_INFO g_ext_task_hook_info[TASK_HOOK_END];

uint32_t    osz_create_task(uint16_t *task_id, osz_task_params_t *params);
void_t      osz_delete_task(uint32_t task_id);
uint32_t    osz_create_idle_task(uint16_t *task_id);
uint32_t    osz_create_app_task(uint16_t *task_id);
uint32_t    osz_get_current_tid(void_t);
osz_task_t  *osz_get_taskcb_by_tid(uint32_t tid);
uint32_t    osz_get_task_priotity_by_tid(uint32_t tid);
uint32_t    osz_set_task_priotity_by_tid(uint32_t tid, uint32_t new_pri);

/*
 * 优先级继承（S2.8b）专用：只动**生效优先级**，不动基础优先级。
 *
 * 为什么必须与 osz_set_task_priotity_by_tid 分开：后者是"调用方显式改优先级"，
 * 基础值也要跟着改；而继承是**临时**的，锁一放就必须能回到原值。
 * 若继承走同一个入口，base 会被继承值覆盖，锁释放后再也回不去 ——
 * 后果是持锁任务永远以高优先级运行，把同优先级的其它任务饿死，且无任何报错。
 *
 * 这两个接口只在关中断区间内被 IPC 子类调用（mutex 的 pend/post 路径），
 * 因为它们需要与"挂等待队列/摘等待队列"构成同一个事务。
 */
void_t      osz_task_set_effective_priority(uint32_t tid, uint32_t pri);
void_t      osz_task_restore_base_priority(uint32_t tid);
uint16_t    osz_get_task_id_by_task_cb(osz_task_t *task);
void_t      osz_udelay(uint64_t usec);
void_t      osz_msleep(uint64_t msec);
void_t      osz_update_task(void_t);
void_t      osz_task_suspend(uint16_t task_id);
void_t      osz_task_resume(uint16_t task_id);
void_t      osz_task_yeild();
uint32_t    osz_task_wait(uint64_t timeout);
uint32_t    osz_task_wake(uint16_t task_id);

extern osz_task_t *gp_new_task;
extern osz_task_t *gp_current_task;
extern osz_task_t g_tasks[OSZ_CFG_TASK_LIMIT];
extern osz_sortlink_t g_task_sortlink;
void app_main(void *);

#endif