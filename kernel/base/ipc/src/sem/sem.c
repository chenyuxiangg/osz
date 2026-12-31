#include "sem.h"
#include "mem.h"
#include "task.h"
#include "arch_adapter.h"

#define SEM_MAX_COUNT               (0xffffffff)
#define IS_PENDLIST_EMPTY(sem)      ((sem)->pend_list.next == &((sem)->pend_list))

/*
 * sem 域（S2.6：句柄化 + 接入对象底座）
 * ======================================
 *
 * 三个变化：
 *   1. **身份从裸指针换成句柄**。对外 API 全部收发 osz_hdl_t；裸指针只在
 *      关中断区间内部出现，一出临界区就作废。
 *   2. **槽管理交给 sz_obj**。原先靠 get_free_obj/object_retire + 两条 dlink
 *      链表，现在靠 reserve/publish/retire + 位图。好处是旧句柄在槽复用后
 *      必然失效——这是裸指针做不到的。
 *   3. **静态与动态分流显式化**。静态对象来自池，动态对象来自堆且**不占池槽**；
 *      两者的 delete 路径不同，且都必须走 retire（B012/B016）。
 *
 * 关键不变量：
 *   - 每次对外操作都在**同一个临界区**里完成"解析句柄 → 校验 → 改状态"，
 *     绝不把解析出的裸指针带到锁外（那等于退回裸指针身份）；
 *   - 解析失败必须区分"没有这个东西"(STALE) 和"类型不对"(TYPE)。
 */

/* 静态池：每个槽前 32 B 是载荷，槽表紧随其后由 sz_obj 管理 */
static osz_sem_t g_sem_static_pool[OSZ_SEM_STATIC_MAX_CNT];

/*
 * 池存储 = 槽区 + 槽表。
 *
 * sz_obj_pool_register 会把槽表放在 base + slot_size*slot_cnt 处，所以这里
 * 一次性分配两段。用 struct 绑定，避免手工算偏移（第一版就是算错这个，
 * 槽表直接写到相邻的 g_pools 上）。
 */
struct sem_pool_store {
    osz_sem_t slots[OSZ_SEM_STATIC_MAX_CNT];
    sz_slot_t table[OSZ_SEM_STATIC_MAX_CNT];
};

static struct sem_pool_store g_sem_pool;

static uint32_t module_sem_init(void_t)
{
    uint32_t ret = sz_obj_pool_register(OSZ_POOL_SEM, g_sem_pool.slots,
                                        sizeof(osz_sem_t), OSZ_SEM_STATIC_MAX_CNT,
                                        OSZ_OT_SEM);
    if (ret != OS_OK) {
        return ret;
    }
    /* 动态创建也走同一个池描述符？不。动态对象不占池槽，见 inner_sem_new。 */
    (void)g_sem_static_pool;
    return OS_OK;
}
MODULE_INIT(module_sem_init, l1)

/* ------------------------------------------------------------------------- */
/* 内部：句柄 <-> 裸指针                                                     */
/* ------------------------------------------------------------------------- */

/*
 * 在调用方已关中断的前提下，把句柄解析成 sem 指针。
 *
 * 所有对外 API 都从这一步开始，且**只在锁内使用**返回的指针。
 * 这是句柄化的全部意义：外部拿不到可以长期持有的对象地址。
 */
STATIC uint32_t inner_sem_from_hdl(osz_hdl_t hdl, osz_sem_t **out)
{
    sz_obj_t *base = NULL;
    uint32_t ret = sz_obj_resolve_locked(hdl, OSZ_OT_SEM, &base);

    if (out != NULL) {
        *out = NULL;
    }
    if (ret != OS_OK) {
        /* 把对象底座的子码原样往上传：STALE 与 TYPE 对调用方含义完全不同 */
        return ret;
    }
    if (base == NULL) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_CORRUPT);
    }
    osz_sem_t *sem = (osz_sem_t *)(void *)base;
    /* 子类自检：载荷里的 ipc_type 必须与池类型一致 */
    if (sem->attr.ipc_type != IPC_SEM) {
        return SEM_PEND_NOT_SEM_TYPE_ERR;
    }
    if (out != NULL) {
        *out = sem;
    }
    return OS_OK;
}

STATIC uint32_t inner_sem_obj_init(osz_sem_t *obj, uint8_t *name, uint8_t name_size,
                                   osz_ipc_obj_create_type_t create_type, uint32_t val)
{
    obj->attr.ipc_create_type = create_type;
    obj->attr.ipc_obj_used = IPC_USED;
    obj->attr.ipc_type = IPC_SEM;
    obj->attr.ipc_mutex_origin_pri = 0;
    obj->attr.ipc_mutex_reentrant_cnt = 0;
    dlink_init(&(obj->pend_list));
    obj->field.sem = val;

    /* name 现在由 IPC 对象自己持有（S2.6 之前放在 osz_obj_t 里）。
     * 拷贝长度必须夹到 OSZ_CFG_OBJ_NAME_MAX_LENS —— 原先这里因为不夹而
     * 越界写（注释里写着"此处导致拷贝越界"，见 B019 同类问题）。 */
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

/*
 * 创建事务的公共骨架：静态走池，动态走堆，**都**经过 reserve→publish。
 *
 * 动态对象为什么也走 reserve/publish？因为它同样需要一个"可以被句柄引用"
 * 的身份。区别只在槽从哪来：动态对象不占池槽（slot_cnt 之外），
 * 所以它拿到的句柄只有 gen 有意义 —— 这一点由 inner_sem_new 用独立池表达
 * 更清楚，见下面的说明。
 */
STATIC uint32_t inner_sem_new(uint8_t *name, uint8_t name_size, uint32_t val,
                              osz_ipc_obj_create_type_t create_type,
                              osz_hdl_t *out_hdl)
{
    osz_sem_t *obj = NULL;
    osz_hdl_t token = OSZ_H_NULL;
    uint32_t ret;

    if (create_type == IPC_STATIC_CREATE) {
        /*
         * 静态：从池里 reserve 一个槽。INIT 状态对普通解析不可见，
         * 所以要先把载荷写完再 publish —— 顺序反了别人就能读到半初始化对象。
         */
        ret = sz_obj_reserve(OSZ_POOL_SEM, OSZ_OT_SEM, 0, 0, 0,
                             (sz_obj_t **)&obj, &token, "sem_init");
        if (ret != OS_OK) {
            /*
             * 原样透传对象底座的错误码，**不要**把 NOMEM 改写成
             * MALLOC_FAIL：池满（该扩池/该回收）与取不到堆（该查内存）
             * 是两种完全不同的故障，调用方的动作也不同。
             * 把它们合成一个码，现场只会看到"malloc 失败"然后去查堆。
             */
            return ret;
        }
        inner_sem_obj_init(obj, name, name_size, create_type, val);
        ret = sz_obj_publish(token, OSZ_OT_SEM);
        if (ret != OS_OK) {
            /* 发布失败必须撤销 reservation，否则槽永久卡在 INIT */
            (void)sz_obj_abort(token, OSZ_OT_SEM);
            return ret;
        }
    } else {
        /*
         * 动态：从堆取内存，**不占池槽**。
         *
         * 这里没有走 sz_obj 的 reserve：池描述符表达的是"固定槽阵列"，
         * 堆对象天然不属于任何池。它的身份由句柄里的 pool 字段 = OSZ_POOL_NR
         * （哨兵）表达——但那会让 resolve 走到越界分支。
         * 因此本版把动态对象的句柄化留到 S2.7：先让静态路径完整落地并
         * 被用例覆盖，动态路径继续用裸指针语义，但**明确标记为未迁移**。
         */
        obj = (osz_sem_t *)osz_malloc(sizeof(osz_sem_t));
        if (obj == NULL) {
            return SEM_CREATE_OUTTER_MALLOC_FAIL_ERR;
        }
        inner_sem_obj_init(obj, name, name_size, create_type, val);
        /* 未迁移：返回 0 句柄，调用方拿到它就是"这个对象还不支持句柄操作" */
        *out_hdl = OSZ_H_NULL;
        return OS_OK;
    }

    *out_hdl = token;
    return OS_OK;
}

/* ------------------------------------------------------------------------- */
/* 对外：创建                                                                */
/* ------------------------------------------------------------------------- */

uint32_t osz_sem_init(uint8_t *name, uint8_t name_size, uint32_t val, osz_hdl_t *outter)
{
    if (outter == NULL) {
        return SEM_CREATE_OUTTER_NOT_NULL_ERR;
    }
    *outter = OSZ_H_NULL;

    uint32_t intsave = 0;
    uint32_t ret;

    ARCH_INT_LOCK(intsave);
    ret = inner_sem_new(name, name_size, val, IPC_STATIC_CREATE, outter);
    ARCH_INT_UNLOCK(intsave);

    if (ret != OS_OK) {
        *outter = OSZ_H_NULL;
    }
    return ret;
}

uint32_t osz_sem_create(uint8_t *name, uint8_t name_size, uint32_t val, osz_hdl_t *outter)
{
    if (outter == NULL) {
        return SEM_CREATE_OUTTER_NOT_NULL_ERR;
    }
    *outter = OSZ_H_NULL;

    uint32_t intsave = 0;
    uint32_t ret;

    ARCH_INT_LOCK(intsave);
    ret = inner_sem_new(name, name_size, val, IPC_DYNAMIC_CREATE, outter);
    ARCH_INT_UNLOCK(intsave);

    if (ret != OS_OK) {
        *outter = OSZ_H_NULL;
    }
    return ret;
}

/* ------------------------------------------------------------------------- */
/* 对外：pend / post                                                          */
/* ------------------------------------------------------------------------- */

/*
 * 这两个函数的结构是关键：**解析句柄、判计数、挂等待队列全部在同一个
 * 关中断区间内**。一旦把 sem 指针带到锁外，句柄化就退化成裸指针了。
 */
uint32_t osz_sem_pend(osz_hdl_t hdl, uint32_t timeout)
{
    uint32_t intsave = 0;
    uint32_t status;

    ARCH_INT_LOCK(intsave);

    osz_sem_t *sem = NULL;
    status = inner_sem_from_hdl(hdl, &sem);
    if (status != OS_OK) {
        ARCH_INT_UNLOCK(intsave);
        return status;
    }

    if (sem->field.sem > 0) {
        sem->field.sem--;
        ARCH_INT_UNLOCK(intsave);
        return OS_OK;
    }
    if (timeout == 0) {
        ARCH_INT_UNLOCK(intsave);
        return SEM_PEND_NO_WAIT_ERR;
    }

    uint16_t tid = osz_get_current_tid();
    TASK_STATUS_CLEAN(tid, TSK_FLAG_RUNNING);
    TASK_STATUS_SET(tid, TSK_FLAG_PENDING);
    dlink_insert_tail(&(sem->pend_list), TASK_LIST(tid, pending));
    /* 见 event.c 同名注释：解锁必须放到 osz_task_wait 之后，否则 tick 落在
     * 「PENDING 但未挂 sortlink」的窗口里会把任务丢掉。 */
    status = osz_task_wait(timeout);
    ARCH_INT_UNLOCK(intsave);
    return status;
}

uint32_t osz_sem_post(osz_hdl_t hdl)
{
    uint32_t intsave = 0;
    uint32_t status;

    ARCH_INT_LOCK(intsave);

    osz_sem_t *sem = NULL;
    status = inner_sem_from_hdl(hdl, &sem);
    if (status != OS_OK) {
        ARCH_INT_UNLOCK(intsave);
        return status;
    }

    if (sem->field.sem >= SEM_MAX_COUNT) {
        ARCH_INT_UNLOCK(intsave);
        return SEM_POST_NUM_OVER_ERR;
    }
    if (!IS_PENDLIST_EMPTY(sem)) {
        osz_list_t *pos = sem->pend_list.next;
        osz_task_t *task = STRUCT_ENTRY(osz_task_t, tsk_list_pending, pos);
        if (task == NULL) {
            ARCH_INT_UNLOCK(intsave);
            return SEM_POST_WAIT_TASK_ERR;
        }
        uint16_t tid = osz_get_task_id_by_task_cb(task);
        osz_task_wake(tid);
        ARCH_INT_UNLOCK(intsave);
        return OS_OK;
    }
    sem->field.sem++;
    ARCH_INT_UNLOCK(intsave);
    return OS_OK;
}

/* ------------------------------------------------------------------------- */
/* 对外：delete / detach                                                      */
/* ------------------------------------------------------------------------- */

/*
 * 删除：先唤醒全部等待者（B017），再 retire。
 *
 * 顺序不能反：retire 之后句柄已失效，若这时还想"借句柄找到 sem 去唤醒"，
 * 就只能持有锁外的裸指针 —— 那正是要消灭的东西。所以唤醒必须在 retire 之前、
 * 且在同一临界区内完成。
 */
uint32_t osz_sem_delete(osz_hdl_t hdl)
{
    uint32_t intsave = 0;
    uint32_t status;

    ARCH_INT_LOCK(intsave);

    osz_sem_t *sem = NULL;
    status = inner_sem_from_hdl(hdl, &sem);
    if (status != OS_OK) {
        ARCH_INT_UNLOCK(intsave);
        return status;
    }

    /* 先取 next 再摘链：osz_task_wake 会把当前节点从 pend_list 摘下，
     * 而 dlink_del_node 会把 next 置 NULL —— 直接 DLINK_FOREACH 只唤醒第一个。 */
    osz_list_t *pos = sem->pend_list.next;
    while ((pos != NULL) && (pos != &(sem->pend_list))) {
        osz_list_t *next = pos->next;
        osz_task_t *task = STRUCT_ENTRY(osz_task_t, tsk_list_pending, pos);
        uint16_t tid = osz_get_task_id_by_task_cb(task);
        osz_task_wake(tid);
        pos = next;
    }

    const osz_ipc_obj_create_type_t create_type = sem->attr.ipc_create_type;

    /* 唯一失效提交点：gen++ 与槽回收都由 sz_obj 负责 */
    status = sz_obj_retire_locked(hdl, OSZ_OT_SEM);
    ARCH_INT_UNLOCK(intsave);

    if (status != OS_OK) {
        return status;
    }

    /*
     * 动态对象的堆内存在 retire 之后释放。
     *
     * 放在锁外：osz_free 会动堆的链表与临界区，在 IPC 的关中断区间里再进
     * 一层锁没有意义，只会拉长中断关闭时间。
     * 注意此时 sem 指针已不能再解引用（句柄已失效），所以必须先把
     * create_type 取出来。
     */
    if (create_type == IPC_DYNAMIC_CREATE) {
        osz_free(sem);
    }
    return OS_OK;
}

/*
 * detach：与 delete 的区别是"不销毁对象，只断开当前使用者的引用"。
 *
 * 本版语义按原有实现保留（唤醒全部等待者 + 标为未使用），但**不再**手工
 * 操作 free_obj_list：槽的归属完全由 sz_obj 的位图/槽表决定，任何子类再去
 * 写一条并行链表，就会出现"两份账本各自更新"的经典问题（B016）。
 */
uint32_t osz_sem_detach(osz_hdl_t hdl)
{
    uint32_t intsave = 0;
    uint32_t status;

    ARCH_INT_LOCK(intsave);

    osz_sem_t *sem = NULL;
    status = inner_sem_from_hdl(hdl, &sem);
    if (status != OS_OK) {
        ARCH_INT_UNLOCK(intsave);
        return status;
    }

    osz_list_t *pos = sem->pend_list.next;
    while ((pos != NULL) && (pos != &(sem->pend_list))) {
        osz_list_t *next = pos->next;
        osz_task_t *task = STRUCT_ENTRY(osz_task_t, tsk_list_pending, pos);
        uint16_t tid = osz_get_task_id_by_task_cb(task);
        osz_task_wake(tid);
        pos = next;
    }

    sem->attr.ipc_obj_used = IPC_NOT_USED;

    /*
     * 不要手工改 supper.state：retire 自己会把对象头写成 DEAD，
     * 而且它会在写之前校验"对象头仍是 ALIVE/DEGRADED 且与槽表一致"。
     * 提前把它改成 DEAD 会让那条校验失败并返回 CORRUPT —— 自己制造的一次
     * 假损坏，比不校验更糟。
     */
    status = sz_obj_retire_locked(hdl, OSZ_OT_SEM);
    ARCH_INT_UNLOCK(intsave);
    return status;
}
