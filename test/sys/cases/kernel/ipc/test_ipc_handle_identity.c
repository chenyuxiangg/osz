#include "osz_test.h"
#include "sem.h"
#include "event.h"
#include "mutex.h"
#include "sz_obj.h"

/* ============================================================================
 * IPC 域：句柄语义（S2.6）
 *
 * 背景：IPC 原先对外暴露**裸指针**（`osz_sem_t *`），身份就是地址本身。
 * 句柄化之后，同一块池槽会被反复复用，而**旧句柄必须失效** —— 这是裸指针
 * 根本做不到的事：槽复用后，旧指针指向的是一块"完全合法的新对象"，
 * 调用方的迟到操作会静默打到别人的对象上。
 *
 * 本用例守四条不变量：
 *   1. init/create 返回非 0 句柄（首代 gen=1，池0槽0 也不会与 NULL 撞）；
 *   2. delete 之后旧句柄**立即失效**：pend/post 必须返回错误而不是静默成功；
 *   3. 槽复用后新旧句柄不同（gen 不同），旧句柄不会因为"槽又被用了"而复活；
 *   4. 跨类型使用（evt 句柄传给 sem API）必须被明确拒绝 —— 句柄化之后，
 *      "种类"不再由 C 类型系统保证，只能靠显式类型码校验。
 * ========================================================================= */

OSZ_TEST(ipc, sem_handle_identity, .tags = TC_TAG_FAST, .cost = 2, .timeout_ms = 2000)
{
    osz_hdl_t sem = OSZ_H_NULL;

    /* ① 创建成功且句柄非 0 */
    TC_ASSERT_EQ(osz_sem_init((uint8_t *)"tc_hdl", 6, 1, &sem), (uintptr_t)OS_OK);
    TC_ASSERT(sem != OSZ_H_NULL);

    /* ② 句柄可用：post 一次再 pend 一次应当立即成功 */
    TC_ASSERT_EQ(osz_sem_post(sem), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(osz_sem_pend(sem, 0), (uintptr_t)OS_OK);

    /* ③ delete 之后旧句柄必须失效 */
    TC_ASSERT_EQ(osz_sem_delete(sem), (uintptr_t)OS_OK);

    /*
     * 若这里返回 OK，说明句柄被当成裸指针直接用了 —— 那个槽此刻可能已经
     * 被下一个 sem 拿走，等于 A 的操作打到了 B 身上。
     */
    TC_ASSERT(osz_sem_pend(sem, 0) != (uintptr_t)OS_OK);
    TC_ASSERT(osz_sem_post(sem) != (uintptr_t)OS_OK);
    TC_ASSERT(osz_sem_delete(sem) != (uintptr_t)OS_OK);   /* 重复 delete 也要拒 */

    /* ④ 槽复用：新句柄与原句柄必然不同 */
    osz_hdl_t sem2 = OSZ_H_NULL;
    TC_ASSERT_EQ(osz_sem_init((uint8_t *)"tc_hdl2", 7, 1, &sem2), (uintptr_t)OS_OK);
    TC_ASSERT(sem2 != OSZ_H_NULL);
    TC_ASSERT(sem2 != sem);

    /* 旧句柄不允许因为"槽被复用了"而复活 */
    TC_ASSERT(osz_sem_pend(sem, 0) != (uintptr_t)OS_OK);

    /* 新句柄正常工作 */
    TC_ASSERT_EQ(osz_sem_post(sem2), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(osz_sem_pend(sem2, 0), (uintptr_t)OS_OK);

    TC_ASSERT_EQ(osz_sem_delete(sem2), (uintptr_t)OS_OK);
}

OSZ_TEST(ipc, handle_rejects_wrong_kind, .tags = TC_TAG_FAST, .cost = 1, .timeout_ms = 1000)
{
    /*
     * 句柄化之后，"这是不是我要的那种对象"不再由 C 类型系统保证
     * （以前传错类型是编译错误，现在都是一个 uint32_t），必须靠显式校验。
     * 这条用例就是守那个校验真的存在。
     */
    osz_hdl_t ev  = OSZ_H_NULL;
    osz_hdl_t sem = OSZ_H_NULL;

    TC_ASSERT_EQ(osz_events_init((uint8_t *)"tc_ev", 5, &ev), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(osz_sem_init((uint8_t *)"tc_sem", 6, 1, &sem), (uintptr_t)OS_OK);
    TC_ASSERT(ev != OSZ_H_NULL);
    TC_ASSERT(sem != OSZ_H_NULL);

    /* event 句柄拿去当 sem 用：必须被拒 */
    TC_ASSERT(osz_sem_pend(ev, 0) != (uintptr_t)OS_OK);
    TC_ASSERT(osz_sem_post(ev) != (uintptr_t)OS_OK);

    /* 反之亦然 */
    uint32_t bits = 0;
    TC_ASSERT(osz_events_read(sem, 0x1,
                              (osz_events_op_t)(EVENT_FLAG_OR | EVENT_FLAG_CLEAN),
                              0, &bits) != (uintptr_t)OS_OK);
    TC_ASSERT(osz_events_write(sem, 0x1) != (uintptr_t)OS_OK);

    /* 但各自的句柄仍然好用 */
    TC_ASSERT_EQ(osz_events_write(ev, 0x1), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(osz_sem_post(sem), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(osz_sem_pend(sem, 0), (uintptr_t)OS_OK);

    TC_ASSERT_EQ(osz_sem_delete(sem), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(osz_events_delete(ev), (uintptr_t)OS_OK);
}

OSZ_TEST(ipc, handle_rejects_null_and_garbage, .tags = TC_TAG_FAST, .cost = 1, .timeout_ms = 1000)
{
    /* 空句柄、伪造句柄都必须在数组访问之前被拒，不能崩 */
    TC_ASSERT(osz_sem_pend(OSZ_H_NULL, 0) != (uintptr_t)OS_OK);
    TC_ASSERT(osz_sem_post(OSZ_H_NULL) != (uintptr_t)OS_OK);
    TC_ASSERT(osz_sem_delete(OSZ_H_NULL) != (uintptr_t)OS_OK);

    /* 池号 15 当前未注册；gen=0 也非法 */
    TC_ASSERT(osz_sem_pend(OSZ_H_MAKE(15, 0, 1), 0) != (uintptr_t)OS_OK);
    TC_ASSERT(osz_sem_pend(OSZ_H_MAKE(OSZ_POOL_SEM, 0, 0), 0) != (uintptr_t)OS_OK);

    /* 随机地址值不该被当成合法句柄 */
    TC_ASSERT(osz_sem_post(0xDEADBEEFu) != (uintptr_t)OS_OK);
}

OSZ_TEST(ipc, dynamic_create_is_explicitly_rejected, .tags = TC_TAG_FAST, .cost = 1, .timeout_ms = 1000)
{
    /*
     * 动态创建的 IPC 对象**本版明确不支持**，必须返回 NOSYS。
     *
     * 这条守的是一个曾经的真实缺陷：未迁移时 osz_*_create 会成功返回、
     * 但句柄是 OSZ_H_NULL —— 调用方以为创建成功，随后所有操作都失败，
     * 而失败原因（"这个能力根本没有"）被彻底掩盖。
     *
     * 判据不是"返回非 OK"这么弱，而是必须**恰好**是 NOSYS：
     * NOSYS 说"这个构建/版本没有该能力"，调用方据此去查配置；
     * 若错报成 NOMEM 会让人去扩池，错报成 INVAL 会让人去改参数，
     * 两者都会把排查引向错误方向。
     *
     * 同时必须保证：失败时出参被清零，且没有留下任何对象（不能只是
     * "返回错误但已经分配了内存"——那是泄漏）。
     */
    osz_hdl_t sem = 0xDEADBEEFu;
    osz_hdl_t ev  = 0xDEADBEEFu;
    osz_hdl_t mtx = 0xDEADBEEFu;

    TC_ASSERT_EQ(osz_sem_create((uint8_t *)"tc_dyn", 6, 1, &sem),
                 (uintptr_t)OSZ_OBJ_E(OSZ_OBJ_ERR_NOSYS));
    TC_ASSERT_EQ(sem, (uintptr_t)OSZ_H_NULL);

    TC_ASSERT_EQ(osz_events_create((uint8_t *)"tc_dyn", 6, &ev),
                 (uintptr_t)OSZ_OBJ_E(OSZ_OBJ_ERR_NOSYS));
    TC_ASSERT_EQ(ev, (uintptr_t)OSZ_H_NULL);

    TC_ASSERT_EQ(osz_mutex_create((uint8_t *)"tc_dyn", 6, &mtx),
                 (uintptr_t)OSZ_OBJ_E(OSZ_OBJ_ERR_NOSYS));
    TC_ASSERT_EQ(mtx, (uintptr_t)OSZ_H_NULL);

    /*
     * 拒绝之后静态池必须一点没被动过：动态创建若先占了一个池槽再失败，
     * 那个槽就永久卡在 INIT —— 表现是"静态对象突然少了一个可用槽"，
     * 而且没有任何报错。
     */
    osz_hdl_t probe = OSZ_H_NULL;
    TC_ASSERT_EQ(osz_sem_init((uint8_t *)"tc_st", 5, 1, &probe), (uintptr_t)OS_OK);
    TC_ASSERT(probe != OSZ_H_NULL);
    TC_ASSERT_EQ(osz_sem_delete(probe), (uintptr_t)OS_OK);
}

OSZ_TEST(ipc, mutex_lock_owner_is_separate_from_object_owner, .tags = TC_TAG_FAST,
         .cost = 2, .timeout_ms = 2000)
{
    /*
     * S2.7b：锁 owner（attr.owner_tid）与对象 owner（supper.owner）必须是
     * 两个独立字段（设计文档 §5.2）。
     *
     * 混用的后果是**权限越界**而不是"字段语义不清晰"：删除授权读 supper.owner，
     * 而 pend 取得锁时又把 supper.owner 写成持锁任务 —— 于是任何持锁任务都
     * 摇身变成对象所有者，可以删掉别人创建并拥有的锁。
     *
     * 本用例用同一个任务既创建又持锁，所以"两个字段是否分离"不能靠对比数值
     * 看出来。真正能区分的是**行为**：持锁期间执行 delete，对象归属不应被
     * 持锁这件事改变。因此断言落在三件事上：
     *   ① 刚创建时无人持锁（owner_tid == NONE），而对象 owner 已经确定；
     *   ② 取得锁后 owner_tid 变成当前任务，而 supper.owner 不变；
     *   ③ post 释放后 owner_tid 回到 NONE，supper.owner 仍不变。
     */
    osz_hdl_t mtx = OSZ_H_NULL;
    TC_ASSERT_EQ(osz_mutex_init((uint8_t *)"tc_mtx", 6, 1, &mtx), (uintptr_t)OS_OK);
    TC_ASSERT(mtx != OSZ_H_NULL);

    /* 句柄锁内的裸指针只在本次断言里用一次，取完立即放手 */
    osz_mutex_t *raw = NULL;
    TC_ASSERT_EQ(sz_obj_resolve(mtx, OSZ_OT_MTX, (sz_obj_t **)&raw), (uintptr_t)OS_OK);
    TC_ASSERT(raw != NULL);

    /* ① 初始：无人持锁 */
    TC_ASSERT_EQ(raw->attr_owner_tid, (uintptr_t)OSZ_IPC_OWNER_NONE);
    const uint16_t obj_owner_before = raw->supper.owner;

    /* ② 取得锁：锁 owner 变成当前任务，对象 owner 不变 */
    TC_ASSERT_EQ(osz_mutex_pend(mtx, 0), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(sz_obj_resolve(mtx, OSZ_OT_MTX, (sz_obj_t **)&raw), (uintptr_t)OS_OK);
    TC_ASSERT(raw->attr_owner_tid != OSZ_IPC_OWNER_NONE);
    TC_ASSERT_EQ(raw->supper.owner, (uintptr_t)obj_owner_before);

    /* 释放：锁 owner 回到 NONE，对象 owner 依旧不变 */
    TC_ASSERT_EQ(osz_mutex_post(mtx), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(sz_obj_resolve(mtx, OSZ_OT_MTX, (sz_obj_t **)&raw), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(raw->attr_owner_tid, (uintptr_t)OSZ_IPC_OWNER_NONE);
    TC_ASSERT_EQ(raw->supper.owner, (uintptr_t)obj_owner_before);

    TC_ASSERT_EQ(osz_mutex_delete(mtx), (uintptr_t)OS_OK);
}

OSZ_TEST(ipc, mutex_reentrant_counts_on_lock_owner, .tags = TC_TAG_FAST,
         .cost = 2, .timeout_ms = 2000)
{
    /*
     * 重入判据也必须看**锁 owner**。
     *
     * 原先重入判 `supper.owner == tid`，而 supper.owner 创建后就不再变化；
     * 若把它当成"我持有这把锁"，任何对象所有者都能无限重入 —— 即使锁在
     * 别人手里，只要他是对象的创建者。
     */
    osz_hdl_t mtx = OSZ_H_NULL;
    TC_ASSERT_EQ(osz_mutex_init((uint8_t *)"tc_mtx2", 7, 1, &mtx), (uintptr_t)OS_OK);

    /* 连续两次 pend：第二次走重入路径，两次都应成功 */
    TC_ASSERT_EQ(osz_mutex_pend(mtx, 0), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(osz_mutex_pend(mtx, 0), (uintptr_t)OS_OK);

    osz_mutex_t *raw = NULL;
    TC_ASSERT_EQ(sz_obj_resolve(mtx, OSZ_OT_MTX, (sz_obj_t **)&raw), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(raw->attr.ipc_mutex_reentrant_cnt, (uintptr_t)2);

    /* 两次 post 才真正释放 */
    TC_ASSERT_EQ(osz_mutex_post(mtx), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(sz_obj_resolve(mtx, OSZ_OT_MTX, (sz_obj_t **)&raw), (uintptr_t)OS_OK);
    TC_ASSERT(raw->attr_owner_tid != OSZ_IPC_OWNER_NONE);   /* 仍被持有 */

    TC_ASSERT_EQ(osz_mutex_post(mtx), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(sz_obj_resolve(mtx, OSZ_OT_MTX, (sz_obj_t **)&raw), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(raw->attr_owner_tid, (uintptr_t)OSZ_IPC_OWNER_NONE);

    TC_ASSERT_EQ(osz_mutex_delete(mtx), (uintptr_t)OS_OK);
}
