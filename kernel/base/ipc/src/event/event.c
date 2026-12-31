#include "arch_adapter.h"
#include "event.h"
#include "task.h"
#include "inner_task_err.h"
#include "mem.h"

/*
 * event 域（S2.6：句柄化 + 接入对象底座）
 * ======================================
 *
 * 与 sem 同一套结构，但 events 有一个额外的坑：
 *
 *   osz_events_read 在**等不到**事件时会阻塞等唤醒（osz_task_wait），
 *   而这期间事件对象可能被别人删除、槽可能被复用。所以唤醒之后**不能**
 *   继续用解锁前解析出的裸指针去读 field.events —— 那块内存此刻可能已经
 *   属于另一个 events。必须用句柄重新解析一次。
 *
 *   这正是"裸指针不能做长期身份"的具体例证：它的生命周期不由持有者决定，
 *   而由别人 delete 的时间点决定。
 */

struct events_pool_store {
    osz_events_t slots[OSZ_EVENT_STATIC_MAX_CNT];
    sz_slot_t    table[OSZ_EVENT_STATIC_MAX_CNT];
};

static struct events_pool_store g_events_pool;

static uint32_t module_events_init(void_t)
{
    return sz_obj_pool_register(OSZ_POOL_EVT, g_events_pool.slots,
                                sizeof(osz_events_t), OSZ_EVENT_STATIC_MAX_CNT,
                                OSZ_OT_EVT);
}
MODULE_INIT(module_events_init, l1)

/* ------------------------------------------------------------------------- */
/* 内部：句柄 <-> 裸指针                                                     */
/* ------------------------------------------------------------------------- */

STATIC uint32_t inner_events_from_hdl(osz_hdl_t hdl, osz_events_t **out)
{
    sz_obj_t *base = NULL;
    uint32_t ret = sz_obj_resolve_locked(hdl, OSZ_OT_EVT, &base);

    if (out != NULL) {
        *out = NULL;
    }
    if (ret != OS_OK) {
        return ret;
    }
    if (base == NULL) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_CORRUPT);
    }
    osz_events_t *ev = (osz_events_t *)(void *)base;
    if (ev->attr.ipc_type != IPC_EVENTS) {
        return EVENT_READ_NOT_EVENTS_TYPE_ERR;
    }
    if (out != NULL) {
        *out = ev;
    }
    return OS_OK;
}

STATIC uint32_t inner_events_obj_init(osz_events_t *obj, uint8_t *name, uint8_t name_size,
                                      osz_ipc_obj_create_type_t create_type)
{
    obj->attr.ipc_create_type = create_type;
    obj->attr.ipc_obj_used = IPC_USED;
    obj->attr.ipc_type = IPC_EVENTS;
    obj->attr.ipc_mutex_origin_pri = 0;
    obj->attr.ipc_mutex_reentrant_cnt = 0;
    dlink_init(&(obj->pend_list));
    obj->field.events = 0;

    name_size = (name_size <= (uint8_t)OSZ_CFG_OBJ_NAME_MAX_LENS)
                    ? name_size : (uint8_t)OSZ_CFG_OBJ_NAME_MAX_LENS;
    for (uint32_t i = 0; i < OSZ_CFG_OBJ_NAME_MAX_LENS; ++i) {
        obj->name[i] = 0;
    }
    if ((name != NULL) && (name_size != 0)) {
        memcpy(obj->name, name, name_size);
    }
    return OS_OK;
}

STATIC uint32_t inner_events_new(uint8_t *name, uint8_t name_size,
                                 osz_ipc_obj_create_type_t create_type,
                                 osz_hdl_t *out_hdl)
{
    osz_events_t *obj = NULL;
    osz_hdl_t token = OSZ_H_NULL;
    uint32_t ret;

    if (create_type == IPC_STATIC_CREATE) {
        ret = sz_obj_reserve(OSZ_POOL_EVT, OSZ_OT_EVT, 0, 0, 0,
                             (sz_obj_t **)&obj, &token, "evt_init");
        if (ret != OS_OK) {
            /* 原样透传：池满与取不到堆是两种故障，见 sem.c 同名注释 */
            return ret;
        }
        inner_events_obj_init(obj, name, name_size, create_type);
        ret = sz_obj_publish(token, OSZ_OT_EVT);
        if (ret != OS_OK) {
            (void)sz_obj_abort(token, OSZ_OT_EVT);
            return ret;
        }
        *out_hdl = token;
        return OS_OK;
    }

    /* 静态分支已在上方 return；走到这里只有动态创建 */
    {
        /*
         * 动态创建的 IPC 对象：**本版明确不支持**，返回 NOSYS。
         *
         * 为什么不"先返回 0 句柄凑合"：OSZ_H_NULL 是"没有对象"的合法表示，
         * 调用方拿到它只会认为创建成功但对象为空，随后所有 pend/post 全部
         * 失败，而真正原因（不支持）被彻底掩盖 —— 这比直接拒绝糟得多。
         *
         * 为什么本来就不该支持：设计文档 §2.1 规定 OSZ_OT_HEAP「无池、
         * 无 pool/slot/gen 句柄」—— 堆块没有固定槽，而句柄的 slot(8 bit)
         * 与 gen(20 bit) 都以"稳定槽位"为前提。硬给堆对象编个槽号，就等于
         * 让槽表与堆两套账各自记账，那正是 B016 的成因。
         *
         * 将来若确实需要，正确做法是从一个 slot_cnt 很小的**专用池**取钩子，
         * 而不是让堆块伪装成池槽。
         */
        return OSZ_OBJ_E(OSZ_OBJ_ERR_NOSYS);
    }
    return OS_OK;
}

/* ------------------------------------------------------------------------- */
/* 对外：创建                                                                */
/* ------------------------------------------------------------------------- */

uint32_t osz_events_init(uint8_t *name, uint8_t name_size, osz_hdl_t *outter)
{
    if (outter == NULL) {
        return EVENT_CREATE_OUTTER_NOT_NULL_ERR;
    }
    *outter = OSZ_H_NULL;

    uint32_t intsave = 0;
    uint32_t ret;
    ARCH_INT_LOCK(intsave);
    ret = inner_events_new(name, name_size, IPC_STATIC_CREATE, outter);
    ARCH_INT_UNLOCK(intsave);
    if (ret != OS_OK) {
        *outter = OSZ_H_NULL;
    }
    return ret;
}

uint32_t osz_events_create(uint8_t *name, uint8_t name_size, osz_hdl_t *outter)
{
    if (outter == NULL) {
        return EVENT_CREATE_OUTTER_NOT_NULL_ERR;
    }
    *outter = OSZ_H_NULL;

    uint32_t intsave = 0;
    uint32_t ret;
    ARCH_INT_LOCK(intsave);
    ret = inner_events_new(name, name_size, IPC_DYNAMIC_CREATE, outter);
    ARCH_INT_UNLOCK(intsave);
    if (ret != OS_OK) {
        *outter = OSZ_H_NULL;
    }
    return ret;
}

/* ------------------------------------------------------------------------- */
/* 对外：read / write                                                        */
/* ------------------------------------------------------------------------- */

uint32_t osz_events_read(osz_hdl_t hdl, uint32_t event_set, osz_events_op_t op_flag,
                         uint32_t timeout, uint32_t *outter_events)
{
    if (outter_events == NULL) {
        return EVENT_READ_EVENTS_NULL_ERR;
    }
    *outter_events = 0;

    if ((op_flag & (EVENT_FLAG_AND | EVENT_FLAG_OR)) == (EVENT_FLAG_AND | EVENT_FLAG_OR)) {
        return EVENT_READ_OP_CONFLICT_ERR;
    }
    if ((op_flag & (EVENT_FLAG_AND | EVENT_FLAG_OR)) == 0) {
        return EVENT_READ_OP_NOT_EXSIT_ERR;
    }

    uint32_t intsave = 0;
    uint32_t status;
    osz_events_t *ev = NULL;

    ARCH_INT_LOCK(intsave);

    status = inner_events_from_hdl(hdl, &ev);
    if (status != OS_OK) {
        ARCH_INT_UNLOCK(intsave);
        return status;
    }

    uint32_t got = 0;
    if ((op_flag & EVENT_FLAG_AND) == EVENT_FLAG_AND) {
        got = ev->field.events & event_set;
        if (got == event_set) {
            status = OS_OK;
        } else {
            status = OS_NOK;
        }
    } else {
        got = ev->field.events & event_set;
        if (got != 0) {
            status = OS_OK;
        } else {
            status = OS_NOK;
        }
    }

    if (status == OS_OK) {
        if ((op_flag & EVENT_FLAG_CLEAN) == EVENT_FLAG_CLEAN) {
            ev->field.events &= ~got;
        }
        *outter_events = got;
        ARCH_INT_UNLOCK(intsave);
        return OS_OK;
    }

    if (timeout == 0) {
        ARCH_INT_UNLOCK(intsave);
        return EVENT_READ_NO_WAIT_ERR;
    }

    uint16_t tid = osz_get_current_tid();
    TASK_EVENT_WAIT(tid) = event_set;
    TASK_EVENT_OP(tid) = op_flag;
    TASK_STATUS_CLEAN(tid, TSK_FLAG_RUNNING);
    TASK_STATUS_SET(tid, TSK_FLAG_PENDING);
    dlink_insert_tail(&(ev->pend_list), TASK_LIST(tid, pending));
    /* 不能在调用 osz_task_wait 之前解锁：此时任务已是「PENDING 但不在 sortlink
     * 上」的中间态，若 tick 恰好落在这个窗口里，os_preemp_schedule_with_pm 会
     * 因当前任务没有 RUNNING 位而不把它放回 ready 队列，任务就此永久丢失
     * （现场：mepc 停在解锁那条指令之后、tsk_state=0x08、idle 在 wfi 空转）。 */
    status = osz_task_wait(timeout);
    ARCH_INT_UNLOCK(intsave);

    /*
     * 唤醒之后**重新判一次条件**，而不是相信 osz_task_wait 的返回值。
     *
     * 这是本函数最要紧的一处契约（S2.7c）。原因是 osz_task_wait 的返回值
     * 完全由 **timeout 参数**决定，与实际发生了什么无关：
     *     timeout == WAIT_FOREVER  → 恒返回 TASK_WAIT_WAKE_UP_ERR
     *     有限 timeout             → 恒返回 TASK_WAIT_TIMEOUT_ERR
     * 两者都不携带"我是被事件唤醒的，还是超时醒的"这一信息。
     *
     * 原先的写法是 `if (status == TASK_WAIT_WAKE_UP_ERR) { 重算事件位 }`，
     * 于是**有限超时的等待者即使被事件满足也永远读不到事件位**：
     * 它必须自己再调一次 read 才能知道，而那时 CLEAN 语义已经错位。
     * 现有用例全部使用 timeout=0（非阻塞），恰好绕过了这条路径，
     * 所以这个缺陷一直没被暴露。
     *
     * 现在的判据只看**事实**：醒来后事件条件是否真的成立。
     *   - 成立：按本次 op_flag/CLEAN 取走事件位，返回 OS_OK；
     *   - 不成立：这是真超时（或伪唤醒），返回 TASK_WAIT_TIMEOUT_ERR。
     * 这样"返回 OK"严格等价于"拿到的事件位已按契约交付"，调用方无需二次确认。
     *
     * CLEAN 的时机也在这里定死：**只在成功取走时清一次**，且清的正是
     * 本次返回给调用方的那些位（got）。写入方永不清位 —— 它只负责唤醒
     * 条件已满足的等待者。两侧都清会导致同一批位被清两次（第二次清的是
     * 别人刚写入的），谁都不清则事件位无限累积。
     */
    intsave = 0;
    ARCH_INT_LOCK(intsave);

    osz_events_t *ev2 = NULL;
    if (inner_events_from_hdl(hdl, &ev2) != OS_OK) {
        /*
         * 等待期间对象已被删除/槽已复用：把这次唤醒当作超时上报。
         * 等待的对象都不在了，"读到了什么"本身没有意义；此时绝不能沿用
         * 上面那个 ev —— 那块内存可能已经属于另一个 events。
         */
        *outter_events = 0;
        ARCH_INT_UNLOCK(intsave);
        return TASK_WAIT_TIMEOUT_ERR;
    }

    uint32_t got2 = 0;
    int satisfied = 0;
    if ((op_flag & EVENT_FLAG_AND) == EVENT_FLAG_AND) {
        got2 = ev2->field.events & event_set;
        satisfied = (got2 == event_set);
    } else {
        got2 = ev2->field.events & event_set;
        satisfied = (got2 != 0);
    }

    if (!satisfied) {
        *outter_events = 0;
        ARCH_INT_UNLOCK(intsave);
        return TASK_WAIT_TIMEOUT_ERR;
    }

    if ((op_flag & EVENT_FLAG_CLEAN) == EVENT_FLAG_CLEAN) {
        ev2->field.events &= ~got2;
    }
    *outter_events = got2;
    ARCH_INT_UNLOCK(intsave);
    return OS_OK;
}

uint32_t osz_events_write(osz_hdl_t hdl, uint32_t event_set)
{
    uint32_t intsave = 0;
    uint32_t status;
    osz_events_t *ev = NULL;

    ARCH_INT_LOCK(intsave);

    status = inner_events_from_hdl(hdl, &ev);
    if (status != OS_OK) {
        ARCH_INT_UNLOCK(intsave);
        return status;
    }

    ev->field.events |= event_set;

    osz_list_t *pos = ev->pend_list.next;
    while ((pos != NULL) && (pos != &(ev->pend_list))) {
        osz_list_t *next = pos->next;
        osz_task_t *task = STRUCT_ENTRY(osz_task_t, tsk_list_pending, pos);
        if (task == NULL) {
            ARCH_INT_UNLOCK(intsave);
            return EVENT_WRITE_WAIT_TASK_ERR;
        }
        uint16_t tid = osz_get_task_id_by_task_cb(task);
        /*
         * 写方只负责「条件满足就唤醒」，不记录接收到的位：被唤醒的读方在
         * osz_events_read 里用 field.events & event_set 自己重算。
         * 「区分超时唤醒与事件唤醒」以及 CLEAN 的生效时机仍是未定义行为，
         * 统一放到 S2 IPC 改造里定契约（见 event.c 顶部 TODO）。
         */
        if ((TASK_EVENT_OP(tid) & EVENT_FLAG_AND) == EVENT_FLAG_AND) {
            if ((TASK_EVENT_WAIT(tid) & ev->field.events) == TASK_EVENT_WAIT(tid)) {
                osz_task_wake(tid);
            }
        } else if ((TASK_EVENT_OP(tid) & EVENT_FLAG_OR) == EVENT_FLAG_OR) {
            if ((TASK_EVENT_WAIT(tid) & ev->field.events) != 0) {
                osz_task_wake(tid);
            }
        }
        pos = next;
    }

    ARCH_INT_UNLOCK(intsave);
    return OS_OK;
}

/* ------------------------------------------------------------------------- */
/* 对外：delete / detach                                                      */
/* ------------------------------------------------------------------------- */

uint32_t osz_events_delete(osz_hdl_t hdl)
{
    uint32_t intsave = 0;
    uint32_t status;
    osz_events_t *ev = NULL;

    ARCH_INT_LOCK(intsave);

    status = inner_events_from_hdl(hdl, &ev);
    if (status != OS_OK) {
        ARCH_INT_UNLOCK(intsave);
        return status;
    }

    /* 先取 next 再摘链：osz_task_wake 会把当前节点从 pend_list 摘掉，而
     * dlink_del_node 会把 pos->next 置 NULL，DLINK_FOREACH 随即读到 NULL 结束 ——
     * 只有第一个等待者被唤醒，其余永久停在 PENDING（B017）。 */
    osz_list_t *pos = ev->pend_list.next;
    while ((pos != NULL) && (pos != &(ev->pend_list))) {
        osz_list_t *next = pos->next;
        osz_task_t *task = STRUCT_ENTRY(osz_task_t, tsk_list_pending, pos);
        uint16_t tid = osz_get_task_id_by_task_cb(task);
        osz_task_wake(tid);
        pos = next;
    }

    const osz_ipc_obj_create_type_t create_type = ev->attr.ipc_create_type;

    status = sz_obj_retire_locked(hdl, OSZ_OT_EVT);
    ARCH_INT_UNLOCK(intsave);

    if (status != OS_OK) {
        return status;
    }
    if (create_type == IPC_DYNAMIC_CREATE) {
        osz_free(ev);
    }
    return OS_OK;
}

uint32_t osz_events_detach(osz_hdl_t hdl)
{
    uint32_t intsave = 0;
    uint32_t status;
    osz_events_t *ev = NULL;

    ARCH_INT_LOCK(intsave);

    status = inner_events_from_hdl(hdl, &ev);
    if (status != OS_OK) {
        ARCH_INT_UNLOCK(intsave);
        return status;
    }

    osz_list_t *pos = ev->pend_list.next;
    while ((pos != NULL) && (pos != &(ev->pend_list))) {
        osz_list_t *next = pos->next;
        osz_task_t *task = STRUCT_ENTRY(osz_task_t, tsk_list_pending, pos);
        uint16_t tid = osz_get_task_id_by_task_cb(task);
        osz_task_wake(tid);
        pos = next;
    }

    ev->attr.ipc_obj_used = IPC_NOT_USED;
    ev->field.events = 0;

    status = sz_obj_retire_locked(hdl, OSZ_OT_EVT);
    ARCH_INT_UNLOCK(intsave);
    return status;
}
