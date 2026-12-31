#include "osz_test.h"
#include "sem.h"
#include "object.h"
#include "task.h"

/* ============================================================================
 * ipc 域：[B012] 静态创建的 IPC 对象被删除后必须归还池槽
 *
 * 缺陷：osz_sem_init 返回的是 g_static_sem_grp[i]（.bss 里的池槽），而
 * osz_sem_delete 无条件 osz_free(obj)。osz_free 内部 inner_validate_ptr 判越界
 * 后返回 MEM_BOUNDARY_OVERFLOW_ERR，但 osz_free 返回 VOID、错误被吞掉；
 * 同时 obj_list 没有回挂 free_obj_list。结果是：删除"成功"（返回 OS_OK），
 * 堆也没被破坏，可槽位永久泄漏 —— 连删 OSZ_SEM_STATIC_MAX_CNT 次后，
 * osz_sem_init 全部返回 ALL_USED，系统再也创建不出信号量，且没有任何报错。
 *
 * 本用例把「删空 → 再建满」走完整一轮，直接断言池槽可用性。
 * 期望：绿（S0.4 已修）。修复前本用例红在最后一轮 init 返回 ALL_USED。
 * ========================================================================= */

OSZ_TEST(ipc, delete_static_no_free, .tags = TC_TAG_FAST, .cost = 3, .timeout_ms = 2000)
{
    /* S2.6 句柄化：对象身份是句柄，OSZ_H_NULL 表示「没有对象」 */
    osz_hdl_t objs[OSZ_SEM_STATIC_MAX_CNT];
    for (uint32_t i = 0; i < OSZ_SEM_STATIC_MAX_CNT; ++i) {
        objs[i] = OSZ_H_NULL;
    }

    /*
     * 前置自检：进用例前池子必须是空的。
     * 否则说明上一个用例把静态池漏了（B012 的症状之一），此时本用例的失败
     * 会指向错误的原因 —— 断言会红在「第一轮就建不满」，看起来像 B012 复现，
     * 其实是别的用例污染。宁可 SKIP 也不给出误导性的红/绿。
     */
    {
        osz_hdl_t probe = OSZ_H_NULL;
        uint32_t ret = osz_sem_init((uint8_t *)"tcb012", 6, 1, &probe);
        if (ret != OS_OK) {
            TC_SKIP("静态信号量池进入用例前非空，结果不可信");
        }
        TC_ASSERT_EQ(osz_sem_delete(probe), (uintptr_t)OS_OK);
    }

    /*
     * 第一轮：把池子占满，再全部删除 —— 这一步在修复前后都应该成立
     * （删的时候 osz_free 只是静默失败，堆不会被破坏）。
     * 两条断言都用 TC_EXPECT 而不是 TC_ASSERT：即使红，也把一整轮走完，
     * 让池子回到「全空」状态，不给后面的用例留污染。
     */
    for (uint32_t i = 0; i < OSZ_SEM_STATIC_MAX_CNT; ++i) {
        TC_EXPECT_EQ(osz_sem_init((uint8_t *)"tcb012", 6, 1, &objs[i]), (uintptr_t)OS_OK);
    }

    /* 池已耗尽：再 init 必须明确报 ALL_USED，而不是静默返回一个已用槽 */
    {
        osz_hdl_t extra = 0xDEADBEEF;
        /*
         * 句柄化之后，「池耗尽」由对象底座统一表达为 OBJECT/NOMEM。
         * 原先的 OBJECT_FREE_OBJ_ALL_USED_ERR 属于旧的链表池实现，
         * 那套 get_free_obj 已经不在这条路径上了。
         */
        TC_EXPECT_EQ(osz_sem_init((uint8_t *)"tcb012", 6, 1, &extra),
                     (uintptr_t)OSZ_OBJ_E(OSZ_OBJ_ERR_NOMEM));
        /* 失败必须把出参清零，绝不能留一个看起来可用的旧值 */
        TC_EXPECT(extra == OSZ_H_NULL);
    }

    /* 全部删除。这一步「返回 OS_OK」在修复前也成立 —— 缺陷正是它太成功了。 */
    for (uint32_t i = 0; i < OSZ_SEM_STATIC_MAX_CNT; ++i) {
        if (objs[i] != OSZ_H_NULL) {
            TC_EXPECT_EQ(osz_sem_delete(objs[i]), (uintptr_t)OS_OK);
            objs[i] = OSZ_H_NULL;
        }
    }

    /*
     * 关键断言：槽位回来了，能重新建满一轮。
     * 修复前：这里每一条都返回 OBJECT_FREE_OBJ_ALL_USED_ERR（B012 的
     * 「删了但槽位丢了」），且系统此后永久建不出信号量、无任何报错。
     * 用 TC_ASSERT 收口：这是本用例真正要守住的不变量。
     */
    for (uint32_t i = 0; i < OSZ_SEM_STATIC_MAX_CNT; ++i) {
        TC_ASSERT_EQ(osz_sem_init((uint8_t *)"tcb012", 6, 1, &objs[i]), (uintptr_t)OS_OK);
        TC_ASSERT(objs[i] != OSZ_H_NULL);
    }

    /* 收尾：还回去。走到这里说明全绿，循环一定能删干净。 */
    for (uint32_t i = 0; i < OSZ_SEM_STATIC_MAX_CNT; ++i) {
        TC_ASSERT_EQ(osz_sem_delete(objs[i]), (uintptr_t)OS_OK);
        objs[i] = OSZ_H_NULL;
    }
}
