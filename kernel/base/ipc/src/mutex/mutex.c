#include "arch_adapter.h"
#include "mutex.h"
#include "task.h"
#include "mem.h"

/*
 * mutex 域（S2.6：句柄化 + 接入对象底座）
 * ======================================
 *
 * 与 sem/event 同一套结构。mutex 特有的两处：
 *
 *   1. **锁 owner 与对象 owner 是两个字段**（S2.7b，设计文档 §5.2）。
 *        supper.owner    —— 对象归谁（销毁责任主体），由 sz_obj 维护，创建后不变；
 *        attr.owner_tid  —— 这把锁现在被谁持有，随 pend/post 变化。
 *      混成一字段的后果是权限越界：删除校验读 supper.owner，而 pend 又把它
 *      改成持锁任务 —— 于是任何持锁任务都成了对象所有者，能删别人的锁。
 *   2. **优先级继承依赖任务 API**，与句柄无关，逻辑原样保留。
 */

struct mutex_pool_store {
    osz_mutex_t slots[OSZ_MUTEX_STATIC_MAX_CNT];
    sz_slot_t   table[OSZ_MUTEX_STATIC_MAX_CNT];
};

static struct mutex_pool_store g_mutex_pool;

static uint32_t module_mutex_init(void_t)
{
    return sz_obj_pool_register(OSZ_POOL_MTX, g_mutex_pool.slots,
                                sizeof(osz_mutex_t), OSZ_MUTEX_STATIC_MAX_CNT,
                                OSZ_OT_MTX);
}
MODULE_INIT(module_mutex_init, l1)

STATIC uint32_t inner_mutex_from_hdl(osz_hdl_t hdl, osz_mutex_t **out)
{
    sz_obj_t *base = NULL;
    uint32_t ret = sz_obj_resolve_locked(hdl, OSZ_OT_MTX, &base);

    if (out != NULL) {
        *out = NULL;
    }
    if (ret != OS_OK) {
        return ret;
    }
    if (base == NULL) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_CORRUPT);
    }
    osz_mutex_t *mtx = (osz_mutex_t *)(void *)base;
    if (mtx->attr.ipc_type != IPC_MUTEX) {
        return MUTEX_CHECK_NOT_MUTEX_TYPE_ERR;
    }
    if (out != NULL) {
        *out = mtx;
    }
    return OS_OK;
}

STATIC uint32_t inner_mutex_obj_init(osz_mutex_t *obj, uint8_t *name, uint8_t name_size,
                                     osz_ipc_obj_create_type_t create_type, uint32_t val)
{
    obj->attr.ipc_create_type = create_type;
    obj->attr.ipc_obj_used = IPC_USED;
    obj->attr.ipc_type = IPC_MUTEX;
    obj->attr.ipc_mutex_origin_pri = 0xff;
    obj->attr.ipc_mutex_reentrant_cnt = 0;
    obj->attr_owner_tid = OSZ_IPC_OWNER_NONE;   /* 初始无人持锁 */
    obj->attr_owner_reserv = 0;
    dlink_init(&(obj->pend_list));
    obj->field.mutex = val;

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

STATIC uint32_t inner_mutex_new(uint8_t *name, uint8_t name_size, uint32_t val,
                                osz_ipc_obj_create_type_t create_type,
                                osz_hdl_t *out_hdl)
{
    osz_mutex_t *obj = NULL;
    osz_hdl_t token = OSZ_H_NULL;
    uint32_t ret;

    if (create_type == IPC_STATIC_CREATE) {
        ret = sz_obj_reserve(OSZ_POOL_MTX, OSZ_OT_MTX, 0, 0, 0,
                             (sz_obj_t **)&obj, &token, "mtx_init");
        if (ret != OS_OK) {
            /* 原样透传：池满与取不到堆是两种故障，见 sem.c 同名注释 */
            return ret;
        }
        inner_mutex_obj_init(obj, name, name_size, create_type, val);
        ret = sz_obj_publish(token, OSZ_OT_MTX);
        if (ret != OS_OK) {
            (void)sz_obj_abort(token, OSZ_OT_MTX);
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

uint32_t osz_mutex_init(uint8_t *name, uint8_t name_size, uint32_t val, osz_hdl_t *outter)
{
    if (outter == NULL) {
        return MUTEX_CREATE_OUTTER_NOT_NULL_ERR;
    }
    *outter = OSZ_H_NULL;

    uint32_t intsave = 0;
    uint32_t ret;
    ARCH_INT_LOCK(intsave);
    ret = inner_mutex_new(name, name_size, val, IPC_STATIC_CREATE, outter);
    ARCH_INT_UNLOCK(intsave);
    if (ret != OS_OK) {
        *outter = OSZ_H_NULL;
    }
    return ret;
}

uint32_t osz_mutex_create(uint8_t *name, uint8_t name_size, osz_hdl_t *outter)
{
    if (outter == NULL) {
        return MUTEX_CREATE_OUTTER_NOT_NULL_ERR;
    }
    *outter = OSZ_H_NULL;

    uint32_t intsave = 0;
    uint32_t ret;
    ARCH_INT_LOCK(intsave);
    ret = inner_mutex_new(name, name_size, 1, IPC_DYNAMIC_CREATE, outter);
    ARCH_INT_UNLOCK(intsave);
    if (ret != OS_OK) {
        *outter = OSZ_H_NULL;
    }
    return ret;
}

uint32_t osz_mutex_pend(osz_hdl_t hdl, uint32_t timeout)
{
    uint32_t intsave = 0;
    uint32_t status;
    osz_mutex_t *mtx = NULL;

    ARCH_INT_LOCK(intsave);

    status = inner_mutex_from_hdl(hdl, &mtx);
    if (status != OS_OK) {
        ARCH_INT_UNLOCK(intsave);
        return status;
    }

    uint16_t tid = osz_get_current_tid();
    uint32_t cur_task_pri = osz_get_task_priotity_by_tid(tid);

    if (mtx->field.mutex > 0) {
        mtx->field.mutex = 0;
        mtx->attr.ipc_mutex_reentrant_cnt++;
        /* 只写锁 owner，绝不动 supper.owner —— 后者是销毁授权依据 */
        mtx->attr_owner_tid = tid;
        mtx->attr.ipc_mutex_origin_pri = cur_task_pri;
        ARCH_INT_UNLOCK(intsave);
        return OS_OK;
    }

    if (mtx->field.mutex == 0) {
        if (mtx->attr.ipc_mutex_origin_pri < cur_task_pri) {
            /*
             * 要提升的是**锁的持有者**，不是对象所有者。
             * 原先这里读 supper.owner，而 supper.owner 从不随持锁变化，
             * 于是优先级被提升到一个根本不在临界区里的任务上 ——
             * 既没解决反转，还白白改了别人的优先级。
             */
            if (mtx->attr_owner_tid != OSZ_IPC_OWNER_NONE) {
                osz_set_task_priotity_by_tid(mtx->attr_owner_tid, cur_task_pri);
            }
            ARCH_INT_UNLOCK(intsave);
            return OS_OK;
        }
    }

    /* mutex 支持重入：判据是"我是否已持有这把锁"，即锁 owner */
    if (mtx->attr_owner_tid == tid) {
        mtx->attr.ipc_mutex_reentrant_cnt++;
        ARCH_INT_UNLOCK(intsave);
        return OS_OK;
    }
    if (timeout == 0) {
        ARCH_INT_UNLOCK(intsave);
        return MUTEX_PEND_NO_WAIT_ERR;
    }

    TASK_STATUS_CLEAN(tid, TSK_FLAG_RUNNING);
    TASK_STATUS_SET(tid, TSK_FLAG_PENDING);
    dlink_insert_tail(&(mtx->pend_list), TASK_LIST(tid, pending));
    /* 见 event.c 同名注释：解锁必须放到 osz_task_wait 之后，否则 tick 落在
     * 「PENDING 但未挂 sortlink」的窗口里会把任务丢掉。 */
    status = osz_task_wait(timeout);
    ARCH_INT_UNLOCK(intsave);
    return status;
}

uint32_t osz_mutex_post(osz_hdl_t hdl)
{
    uint32_t intsave = 0;
    uint32_t status;
    osz_mutex_t *mtx = NULL;

    ARCH_INT_LOCK(intsave);

    status = inner_mutex_from_hdl(hdl, &mtx);
    if (status != OS_OK) {
        ARCH_INT_UNLOCK(intsave);
        return status;
    }

    uint16_t tid = osz_get_current_tid();
    uint16_t cur_task_pri = osz_get_task_priotity_by_tid(tid);

    if (mtx->field.mutex >= 1) {
        ARCH_INT_UNLOCK(intsave);
        return MUTEX_POST_NUM_OVER_ERR;
    }
    if (mtx->attr.ipc_mutex_reentrant_cnt > 0) {
        mtx->attr.ipc_mutex_reentrant_cnt--;
    }

    /*
     * 还有重入层没退完：锁仍被持有，**锁 owner 不能清**。
     * 否则下一层重入判定会认为"我没持有这把锁"，转而走阻塞分支自锁。
     */
    if (mtx->attr.ipc_mutex_reentrant_cnt > 0) {
        ARCH_INT_UNLOCK(intsave);
        return OS_OK;
    }

    /* 最后一层：恢复被继承者的优先级，然后真正释放 */
    if (mtx->attr.ipc_mutex_origin_pri < cur_task_pri) {
        osz_set_task_priotity_by_tid(tid, mtx->attr.ipc_mutex_origin_pri);
    }

    /*
     * 释放必须同时把锁 owner 清回 NONE。
     *
     * 这一步原先缺失，后果不是"字段脏了"而是**副作用落到无关任务**：
     * owner_tid 停在上一任持有者身上，下一轮优先级继承会去改
     * 一个早就不在临界区里的任务的优先级 —— 既没解决反转，又平白
     * 改了别人的调度属性，而且没有任何错误码提示。
     */
    mtx->attr_owner_tid = OSZ_IPC_OWNER_NONE;
    mtx->attr.ipc_mutex_origin_pri = 0xff;

    /* 有等待者：直接交接，锁保持"已被持有"状态（mutex=0） */
    if ((mtx->pend_list.next != NULL) && (mtx->pend_list.next != &(mtx->pend_list))) {
        osz_list_t *pos = mtx->pend_list.next;
        osz_task_t *task = STRUCT_ENTRY(osz_task_t, tsk_list_pending, pos);
        if (task == NULL) {
            ARCH_INT_UNLOCK(intsave);
            return MUTEX_POST_WAIT_TASK_ERR;
        }
        uint16_t wtid = osz_get_task_id_by_task_cb(task);
        osz_task_wake(wtid);
        ARCH_INT_UNLOCK(intsave);
        return OS_OK;
    }

    mtx->field.mutex = 1;
    ARCH_INT_UNLOCK(intsave);
    return OS_OK;
}

uint32_t osz_mutex_delete(osz_hdl_t hdl)
{
    uint32_t intsave = 0;
    uint32_t status;
    osz_mutex_t *mtx = NULL;

    ARCH_INT_LOCK(intsave);

    status = inner_mutex_from_hdl(hdl, &mtx);
    if (status != OS_OK) {
        ARCH_INT_UNLOCK(intsave);
        return status;
    }

    osz_list_t *pos = mtx->pend_list.next;
    while ((pos != NULL) && (pos != &(mtx->pend_list))) {
        osz_list_t *next = pos->next;
        osz_task_t *task = STRUCT_ENTRY(osz_task_t, tsk_list_pending, pos);
        uint16_t tid = osz_get_task_id_by_task_cb(task);
        osz_task_wake(tid);
        pos = next;
    }

    const osz_ipc_obj_create_type_t create_type = mtx->attr.ipc_create_type;

    status = sz_obj_retire_locked(hdl, OSZ_OT_MTX);
    ARCH_INT_UNLOCK(intsave);

    if (status != OS_OK) {
        return status;
    }
    if (create_type == IPC_DYNAMIC_CREATE) {
        osz_free(mtx);
    }
    return OS_OK;
}

uint32_t osz_mutex_detach(osz_hdl_t hdl)
{
    uint32_t intsave = 0;
    uint32_t status;
    osz_mutex_t *mtx = NULL;

    ARCH_INT_LOCK(intsave);

    status = inner_mutex_from_hdl(hdl, &mtx);
    if (status != OS_OK) {
        ARCH_INT_UNLOCK(intsave);
        return status;
    }

    osz_list_t *pos = mtx->pend_list.next;
    while ((pos != NULL) && (pos != &(mtx->pend_list))) {
        osz_list_t *next = pos->next;
        osz_task_t *task = STRUCT_ENTRY(osz_task_t, tsk_list_pending, pos);
        uint16_t tid = osz_get_task_id_by_task_cb(task);
        osz_task_wake(tid);
        pos = next;
    }

    mtx->attr.ipc_obj_used = IPC_NOT_USED;
    mtx->attr.ipc_mutex_reentrant_cnt = 0;
    /* 只清锁 owner；supper.owner 是对象归属，不因 detach 而改变 */
    mtx->attr_owner_tid = OSZ_IPC_OWNER_NONE;
    mtx->field.mutex = 1;

    status = sz_obj_retire_locked(hdl, OSZ_OT_MTX);
    ARCH_INT_UNLOCK(intsave);
    return status;
}
