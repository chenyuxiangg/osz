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

/*
 * 求出当前等待队列里**最高**的优先级（数值最小者）。
 *
 * 为什么遍历而不是维护一个 multiset：MTX 的等待队列本来就只是无序 dlink，
 * pending 数受 OSZ_CFG_TASK_LIMIT（16）约束，遍历是常数级开销；
 * 而维护第二套有序结构要保证"每次 pend/post/超时都同步"，一处漏同步就会
 * 让 holder 的优先级悄悄停在错误值上 —— 那种错比多扫 16 个节点贵得多。
 *
 * 返回 0xFF 表示"没有等待者"。用 0xFF 而不是 0：0 是合法优先级（最高），
 * 拿 0 当哨兵会让"有一个最高优先级等待者"与"没有等待者"无法区分。
 */
#define MTX_NO_WAITER_PRI   0xFFu

STATIC uint32_t inner_mtx_top_waiter_pri(osz_mutex_t *mtx)
{
    uint32_t top = MTX_NO_WAITER_PRI;
    osz_list_t *pos = mtx->pend_list.next;

    while ((pos != NULL) && (pos != &(mtx->pend_list))) {
        osz_task_t *task = STRUCT_ENTRY(osz_task_t, tsk_list_pending, pos);
        if (task == NULL) {
            break;
        }
        uint16_t wtid = osz_get_task_id_by_task_cb(task);
        uint32_t wpri = osz_get_task_priotity_by_tid(wtid);
        if (wpri < top) {
            top = wpri;
        }
        pos = pos->next;
    }
    return top;
}

/*
 * 重算并应用 holder 的继承优先级。
 *
 * 规则：holder 的生效优先级 = min(它自己的 base, 所有等待者的最高优先级)。
 * 没有等待者时必须**回落到 base** —— 这一步是优先级继承唯一的退场路径，
 * 漏一次就够毁掉系统：持锁者停在继承来的高优先级上长期霸占 CPU，
 * 现场只表现为"某个低优先级任务莫名跑得飞快、别的任务很卡"，无任何错误码。
 */
STATIC void_t inner_mtx_update_inherit(osz_mutex_t *mtx)
{
    uint16_t owner = mtx->attr_owner_tid;
    if (owner == OSZ_IPC_OWNER_NONE) {
        return;
    }

    uint32_t base = TASK_BASE_PRIORITY(owner);
    uint32_t top  = inner_mtx_top_waiter_pri(mtx);
    uint32_t want = (top == MTX_NO_WAITER_PRI) ? base
                   : ((top < base) ? top : base);

    osz_task_set_effective_priority(owner, want);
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

    /*
     * 锁已被别人持有：这里**绝不能**直接返回 OS_OK。
     *
     * 原先这里有一个从 B014 沿袭下来的分支：判 `origin_pri < cur_task_pri`
     * 成立就把 owner 的优先级改掉然后 `return OS_OK` —— 但那个条件成立的
     * 含义是"owner 本来优先级更高"，此时调用者**并没有拿到锁**，
     * 却被报告成功并进入了临界区。这是最坏的一类错误：不仅没消除反转，
     * 还放了一个没持锁的任务去改共享数据。
     *
     * 现在把优先级调整统一交给 inner_mtx_update_inherit（在挂上等待队列后
     * 调用），本分支只负责"我是否已持有"与"要不要阻塞"两件事。
     */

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

    /*
     * 挂上队列之后立刻重算 holder 的继承优先级 —— 这是 PI 的**提升点**。
     * 必须在同一个临界区内完成：先挂队列、让 tick 插进来，holder 就可能
     * 在本该被提升的时刻仍以低优先级运行。
     */
    inner_mtx_update_inherit(mtx);

    /* 见 event.c 同名注释：解锁必须放到 osz_task_wait 之后，否则 tick 落在
     * 「PENDING 但未挂 sortlink」的窗口里会把任务丢掉。 */
    status = osz_task_wait(timeout);
    ARCH_INT_UNLOCK(intsave);

    /*
     * 醒来后必须重算一次（**回落路径之一**）。
     *
     * 两种醒来方式都会走到这里：
     *   ① 被 post 唤醒并拿到锁 —— 此时 post 已把它从队列摘下，重算算的是
     *      "剩下的等待者"，holder（可能就是自己）会被正确调整；
     *   ② 超时醒来 —— 它仍在等待队列上吗？不一定：osz_task_wait 超时会把
     *      任务从 sortlink 摘掉、置 READY，但**不会**摘 pend_list。
     *      所以这里要主动摘除，否则它会永远留在队列里，让 holder 的优先级
     *      被一个早已放弃等待的任务永久钉在高位。
     */
    ARCH_INT_LOCK(intsave);

    osz_mutex_t *mtx2 = NULL;
    if (inner_mutex_from_hdl(hdl, &mtx2) == OS_OK) {
        if ((TASK_STATE(tid) & TSK_FLAG_PENDING) == 0) {
            /* 已不在 PENDING：说明是超时/被唤醒后自己退出等待，摘链 */
            if (TASK_LIST(tid, pending)->next != NULL) {
                dlink_del_node(TASK_LIST(tid, pending));
            }
        }
        inner_mtx_update_inherit(mtx2);
    }

    /*
     * 返回码必须按**事实**判定，不能信 osz_task_wait 的返回值。
     *
     * 与 event.c（S2.7c）同一个根因：osz_task_wait 的返回值完全由 timeout
     * 参数决定 —— 有限超时恒返回 TASK_WAIT_TIMEOUT_ERR，即使实际是被唤醒的。
     * 所以"带超时地等到锁"会拿到 TIMEOUT 而实际上已经持锁，调用方据此
     * 放弃临界区，锁就永久泄漏了（没人 post）。
     *
     * 正确判据：醒来后看**自己是否已经持锁**（owner == 我 且 mutex == 0）。
     */
    if (status != OS_OK) {
        if ((mtx2 != NULL) && (mtx2->attr_owner_tid == tid) && (mtx2->field.mutex == 0)) {
            status = OS_OK;     /* 等到了，只是 osz_task_wait 报的是超时 */
        }
    }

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

    /*
     * 最后一层：**回落到基础优先级**（PI 的退场路径）。
     *
     * 原先这里用 osz_set_task_priotity_by_tid 把优先级写成 origin_pri ——
     * 那个函数是"显式改优先级"入口，会连带改掉 tsk_base_priority，
     * 于是继承值一旦写进去就被固化成新的 base，之后再也不会回落。
     * 必须用 restore_base_priority：它只改生效优先级。
     */
    osz_task_restore_base_priority(tid);
    (void)cur_task_pri;    /* 回落不再依赖它，保留变量仅为可读性 */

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

    /*
     * 有等待者：**直接交接**（handoff），锁保持"已被持有"状态（mutex=0）。
     *
     * 交接必须在这里完成所有权转移，而不是只唤醒对方让它重新竞争。
     * 只唤醒的话有两个问题：
     *   ① 被唤醒者醒来时看到 owner != 自己，按新契约会认为"没拿到锁"而
     *      返回超时 —— 而锁其实已经空出来了，于是它白等一场；
     *   ② 即使它重新 pend，也可能被更高优先级的第三者抢走（barging），
     *      优先级继承就白做了。
     *
     * 顺带把 origin_pri 记成被唤醒者的当前优先级：它现在是持有者，
     * 释放时要回落到**自己的** base，而不是上一任持有者的值。
     */
    if ((mtx->pend_list.next != NULL) && (mtx->pend_list.next != &(mtx->pend_list))) {
        osz_list_t *pos = mtx->pend_list.next;
        osz_task_t *task = STRUCT_ENTRY(osz_task_t, tsk_list_pending, pos);
        if (task == NULL) {
            ARCH_INT_UNLOCK(intsave);
            return MUTEX_POST_WAIT_TASK_ERR;
        }
        uint16_t wtid = osz_get_task_id_by_task_cb(task);

        /*
         * 注意：**不要**在这里手动 dlink_del_node。
         * osz_task_wake 内部已经会摘 pend_list 上的节点，手动再摘一次就是
         * 二次摘链 —— dlink_del_node 会把 next/pre 置 NULL，第二次会解引用
         * NULL（实测 mcause=0x7 store fault, mtval=0x4，即 NULL+4 的
         * node->next->pre）。这个坑在 S2.7b 的 post 改写时就埋下过。
         *
         * 下面先把 owner 换掉，再调 wake：wake 摘链 + 置 READY + 入就绪队列，
         * 顺序上"先给所有权、再唤醒"是安全的，因为整个过程都在同一个
         * 关中断区间内，被唤醒者不会被调度器抢在前面跑。
         */

        /* 所有权转移：锁保持被占用（mutex=0），owner 换成被唤醒者 */
        mtx->attr_owner_tid = wtid;
        mtx->attr.ipc_mutex_reentrant_cnt = 1;   /* 它自己算持有一次 */
        /* 仓库没有 MIN 宏，这里直接写判据：origin_pri 是 8 bit，
         * 而优先级上限 OSZ_CFG_TASK_PRI_LOWEST=31，不会溢出 */
        mtx->attr.ipc_mutex_origin_pri = (uint8_t)TASK_BASE_PRIORITY(wtid);
        mtx->field.mutex = 0;

        /*
         * 交接之后再重算一次继承：新的持有者可能还要因为剩余等待者
         * 而继续被提升（如果它自己优先级仍低于某个等待者）。
         */
        inner_mtx_update_inherit(mtx);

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
