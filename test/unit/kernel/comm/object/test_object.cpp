// object.c 的对象池接口单测（S0.4）
//
// 守三件事：
//   1. get_free_obj 对出参指针本身为 NULL 时**不能解引用**（B013）；
//   2. 对象池耗尽时明确返回 ALL_USED，且不返回野指针；
//   3. object_retire 按「对象来自静态池还是堆」分流：
//      池对象只回挂 free 链表，不交给调用方 osz_free（B012）。

#include <gtest/gtest.h>

extern "C" {
#include "object.h"
#include "dlink.h"
#include "comm.h"
}

// os_init() 在宿主上不会跑，所以 .init.* 段里挂的 module_init 没人调用。
// 这里直接取出那个函数指针并调一次，等价于板上 os_init() 做的事。
extern "C" void *init_module_init;

namespace {

void ObjectPoolInit() {
    ASSERT_NE(init_module_init, nullptr);
    auto fn = reinterpret_cast<uint32_t (*)(void)>(init_module_init);
    ASSERT_EQ(fn(), static_cast<uint32_t>(OS_OK));

    // module_init 内部已经把各模块链表 dlink_init 成自环了；这里再显式做一遍，
    // 是为了让「链表必须是自环」这个前提在用例里可见 —— object_retire 会
    // dlink_insert_tail 到 free_obj_list，若该表是零值，pos->next->pre 就是
    // 往地址 0 写，宿主机直接段错误（板上则进异常，更难定位）。
    for (uint32_t m = 0; m < OSZ_MOD_MAX; ++m) {
        dlink_init(&g_modules[m].used_obj_list);
        dlink_init(&g_modules[m].free_obj_list);
    }
}

// 一块「假装是静态池」的存储：地址不在堆上，object_is_static 应当认得出来
struct FakePool {
    osz_obj_t slots[3];
};

}  // namespace

TEST(ObjectPool, GetFreeObjRejectsNullOutter) {
    ObjectPoolInit();

    // 关键：传 NULL 进来必须直接返回错误。
    // 修复前这一行会解引用空指针（if (*outter_obj != NULL)），
    // 在板子上落进 exception_handler 的 while(1)，连原因都看不到。
    EXPECT_EQ(get_free_obj(OSZ_MOD_SEM, nullptr),
              static_cast<uint32_t>(OBJECT_IS_NULL_ERR));

    // outter_obj 合法但 *outter_obj 非空：调用方给了个已用的槽，必须拒绝
    osz_obj_t dummy{};
    osz_obj_t *in_use = &dummy;
    EXPECT_EQ(get_free_obj(OSZ_MOD_SEM, &in_use),
              static_cast<uint32_t>(OBJECT_FREE_OBJ_OUTTER_NOT_NULL_ERR));
}

TEST(ObjectPool, GetFreeObjRejectsBadModuleId) {
    ObjectPoolInit();

    osz_obj_t *out = nullptr;
    EXPECT_EQ(get_free_obj(static_cast<osz_module_enum_t>(OSZ_MOD_MAX), &out),
              static_cast<uint32_t>(OBJECT_MOD_ID_OVER_ERR));

    EXPECT_EQ(get_free_obj(static_cast<osz_module_enum_t>(OSZ_MOD_MAX + 7), &out),
              static_cast<uint32_t>(OBJECT_MOD_ID_OVER_ERR));

    // 非法 id 不得改动出参
    EXPECT_EQ(out, nullptr);
}

TEST(ObjectPool, GetFreeObjReportsAllUsedOnEmptyPool) {
    ObjectPoolInit();

    // 空池：必须返回 ALL_USED，且把出参置为 NULL。
    // 返回野指针比报错危险得多 —— 调用方会把它当成可用对象继续初始化。
    osz_obj_t *out = nullptr;
    EXPECT_EQ(get_free_obj(OSZ_MOD_SEM, &out),
              static_cast<uint32_t>(OBJECT_FREE_OBJ_ALL_USED_ERR));
    EXPECT_EQ(out, nullptr);
}

TEST(ObjectPool, RetireStaticObjectReturnsSlotWithoutHeapFree) {
    ObjectPoolInit();

    FakePool pool{};
    object_register_pool(OSZ_MOD_SEM, pool.slots,
                         sizeof(FakePool::slots[0]), 3);

    // object_is_static 靠 obj->module 反查登记的池范围，所以每个槽都要先
    // object_init（板上是 module_sem_init 建池时就做了这一步）
    for (auto &slot : pool.slots) {
        ASSERT_EQ(object_init(&slot, OSZ_MOD_SEM), static_cast<uint32_t>(OS_OK));
    }

    // 池里的槽：必须被识别为静态
    EXPECT_TRUE(object_is_static(&pool.slots[1]));

    // 落在槽中间（不是槽起点）：不算池对象。
    // 注意不要拿 &pool + 1 这类**越界**指针来调 object_is_static —— 它要先读
    // obj->module 才能反查池，越界指针会把垃圾当模块指针解引用，直接段错误。
    // 这里只用「合法对象内部的偏移」，既能覆盖「非槽起点」，也不触 UB。
    EXPECT_FALSE(object_is_static(reinterpret_cast<osz_obj_t *>(
        reinterpret_cast<uintptr_t>(&pool.slots[1]) + sizeof(uintptr_t))));

    // 归还静态对象：不应要求调用方释放堆内存，且槽位必须回到 free 链表
    BOOL need_heap_free = TRUE;
    EXPECT_EQ(object_retire(&pool.slots[0], &need_heap_free),
              static_cast<uint32_t>(OS_OK));
    EXPECT_EQ(need_heap_free, FALSE);

    // 槽位真的回到了池里：能被 get_free_obj 取出来（这是 B012 的核心）
    osz_obj_t *recycled = nullptr;
    EXPECT_EQ(get_free_obj(OSZ_MOD_SEM, &recycled), static_cast<uint32_t>(OS_OK));
    EXPECT_EQ(recycled, &pool.slots[0]);
}

TEST(ObjectPool, RetireDynamicObjectLeavesHeapFreeToCaller) {
    ObjectPoolInit();

    // 没登记任何池的模块：任何对象都不算静态，堆内存归调用方释放
    osz_obj_t on_heap{};
    ASSERT_EQ(object_init(&on_heap, OSZ_MOD_MUTEX), static_cast<uint32_t>(OS_OK));
    EXPECT_FALSE(object_is_static(&on_heap));

    BOOL need_heap_free = FALSE;
    EXPECT_EQ(object_retire(&on_heap, &need_heap_free), static_cast<uint32_t>(OS_OK));
    EXPECT_EQ(need_heap_free, TRUE);
}

TEST(ObjectPool, RetireRejectsNull) {
    ObjectPoolInit();

    BOOL need_heap_free = TRUE;
    EXPECT_EQ(object_retire(nullptr, &need_heap_free),
              static_cast<uint32_t>(OBJECT_IS_NULL_ERR));
}
