#include "osz_test.h"
#include "sem.h"
#include "event.h"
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
