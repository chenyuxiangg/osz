#include "osz_test.h"
#include "sz_obj.h"

/* ============================================================================
 * object 域：对象底座在**板上**真的工作
 *
 * 为什么这条用例必须在板上跑：S2.1~S2.5 全部只在宿主上验证过（gtest）。
 * 宿主证明不了这四件事，而它们恰好只有板上才会错：
 *
 *   1. **sz_obj.c 有没有真的进链接**。此前它没有任何调用方，--gc-sections
 *      会把整个 .o 丢掉（实测产品镜像 nm 里确实看不到 sz_obj_* 符号）。
 *      这种"代码写好了、编译过了、但根本没进镜像"的失败不会报任何错。
 *   2. **临界区宏在板上是真关中断**。宿主把 SZ_INT_LOCK 退化成了空操作，
 *      所以宿主要用用例根本没碰过 arch 的关中断原语。
 *   3. **sz_pool_t / sz_slot_t 的尺寸在 RV32 上是 16 B / 12 B**。宿主是
 *      64 bit，指针 8 B，两边的结构体本来就不一样大。
 *   4. 位图与槽表确实落在 .bss，没被别的段覆盖、也没被链接脚本排错位置。
 *
 * 所以断言全部落在"板上可观测的事实"上：尺寸、句柄数值、状态迁移，
 * 不依赖任何宿主 stub 的行为。
 * ========================================================================= */

/* 本用例自建一个小池，不去碰 IPC 的静态池（那属于 S2.6） */
#define TC_POOL          7u          /* 用 SLAB 池号占位，避免与 IPC 池冲突 */
#define TC_SLOTS         4u
#define TC_SLOT_SIZE     16u

STATIC UINT8 g_pool_slots[TC_SLOT_SIZE * TC_SLOTS] __attribute__((aligned(8)));
STATIC sz_slot_t g_pool_table[TC_SLOTS] __attribute__((aligned(8)));

OSZ_TEST(object, sz_obj_on_target, .tags = TC_TAG_FAST, .cost = 2, .timeout_ms = 2000)
{
    /* ---- ① 布局：板上的尺寸必须与设计文档一致 ---------------------------- */
    TC_ASSERT_EQ(sizeof(osz_obj_t), (uintptr_t)8);
    TC_ASSERT_EQ(sizeof(sz_pool_t), (uintptr_t)16);
#if OSZ_CFG_MEM_DEBUG
    TC_ASSERT_EQ(sizeof(sz_slot_t), (uintptr_t)16);
#else
    TC_ASSERT_EQ(sizeof(sz_slot_t), (uintptr_t)12);
#endif

    /* ---- ② 池注册与首代 ------------------------------------------------ */
    TC_ASSERT_EQ(sz_obj_module_init(), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(sz_obj_pool_register(TC_POOL, g_pool_slots, TC_SLOT_SIZE,
                                      TC_SLOTS, OSZ_OT_SLAB), (uintptr_t)OS_OK);

    sz_obj_pool_stat_t st;
    TC_ASSERT_EQ(sz_obj_pool_stat(TC_POOL, &st), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(st.slot_cnt, (uintptr_t)TC_SLOTS);
    TC_ASSERT_EQ(st.used, (uintptr_t)0);

    /* 每个槽必须是 FREE + 池型 + gen=1 + 位图 0。
     * 只清 .bss 会得到 gen=0，而那与"空槽"长得一样，正是要防的。 */
    for (UINT32 i = 0; i < TC_SLOTS; ++i) {
        sz_obj_slot_view_t v;
        TC_ASSERT_EQ(sz_obj_slot_peek(TC_POOL, i, &v), (uintptr_t)OS_OK);
        TC_ASSERT_EQ(v.state, (uintptr_t)SZ_ST_FREE);
        TC_ASSERT_EQ(v.type, (uintptr_t)OSZ_OT_SLAB);
        TC_ASSERT_EQ(v.gen, (uintptr_t)OSZ_GEN_FIRST);
        TC_ASSERT(!v.bitmap_used);
    }

    /* ---- ③ 首代句柄：池7槽0 必须非 0 ------------------------------------ */
    osz_obj_t *mem = NULL;
    UINT32 token = 0;

    TC_ASSERT_EQ(sz_obj_reserve(TC_POOL, OSZ_OT_SLAB, 1, 1, 0, &mem, &token, "tc"),
                 (uintptr_t)OS_OK);
    TC_ASSERT(mem != NULL);
    TC_ASSERT(token != OSZ_H_NULL);
    TC_ASSERT_EQ(OSZ_H_POOL(token), (uintptr_t)TC_POOL);
    TC_ASSERT_EQ(OSZ_H_GEN(token), (uintptr_t)OSZ_GEN_FIRST);

    /* INIT 对普通解析不可见 —— 半初始化对象绝不能对外可见 */
    osz_obj_t *got = NULL;
    TC_ASSERT_EQ(sz_obj_resolve(token, OSZ_OT_SLAB, &got),
                 (uintptr_t)OSZ_OBJ_E(OSZ_OBJ_ERR_STATE));
    TC_ASSERT(got == NULL);

    /* ---- ④ publish 后可见，retire 后立刻失效 --------------------------- */
    TC_ASSERT_EQ(sz_obj_publish(token, OSZ_OT_SLAB), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(sz_obj_resolve(token, OSZ_OT_SLAB, &got), (uintptr_t)OS_OK);
    TC_ASSERT(got == mem);

    TC_ASSERT_EQ(sz_obj_retire(token, OSZ_OT_SLAB), (uintptr_t)OS_OK);

    got = (osz_obj_t *)0x1;
    TC_ASSERT_EQ(sz_obj_resolve(token, OSZ_OT_SLAB, &got),
                 (uintptr_t)OSZ_OBJ_E(OSZ_OBJ_ERR_STALE));
    TC_ASSERT(got == NULL);

    /* 重复 retire：STALE，且不二次 used-- */
    TC_ASSERT_EQ(sz_obj_retire(token, OSZ_OT_SLAB),
                 (uintptr_t)OSZ_OBJ_E(OSZ_OBJ_ERR_STALE));
    TC_ASSERT_EQ(sz_obj_pool_stat(TC_POOL, &st), (uintptr_t)OS_OK);
    TC_ASSERT_EQ(st.used, (uintptr_t)0);

    /* ---- ⑤ 账本恒等式：位图占位数 == used (+ quar) ---------------------- */
    UINT32 bitmap_used = 0;
    for (UINT32 i = 0; i < TC_SLOTS; ++i) {
        sz_obj_slot_view_t v;
        TC_ASSERT_EQ(sz_obj_slot_peek(TC_POOL, i, &v), (uintptr_t)OS_OK);
        if (v.bitmap_used) {
            bitmap_used++;
        }
    }
#if OSZ_CFG_MEM_DEBUG
    TC_ASSERT_EQ(bitmap_used, st.used + st.quar_cnt);
#else
    TC_ASSERT_EQ(bitmap_used, st.used);
#endif

    /* ---- ⑥ 收尾：把池还回原状，避免影响后续用例 ------------------------ */
    TC_ASSERT_EQ(sz_obj_module_init(), (uintptr_t)OS_OK);
}
