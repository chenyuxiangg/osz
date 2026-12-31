// S2.1 / S2.2：池描述符、槽表记录与 32 bit 句柄
//
// 这两片是纯数据布局 + 编解码，不碰任何运行时状态机，所以全部能在宿主上
// 用编译期断言与算术验证。守的不变量（《对象管理模块详细设计》§2.1~§2.4）：
//
//   1. 尺寸：obj=8 / pool=16 / slot=12(release) 或 16(debug)，
//      且子类 obj 必须在偏移 0（这是"用基类指针拿子类"的前提）；
//   2. 句柄布局 pool[31:28] | slot[27:20] | gen[19:0]，编解码互逆；
//   3. 首代 gen=1 —— gen=0 永不签发，否则 pool0/slot0 的合法首代句柄会是 0，
//      与空句柄 OSZ_H_NULL 撞成同一个值；
//   4. gen 回绕 0xFFFFF → 1，跳过 0；
//   5. slot 只能到 254：第 255 位留给位图哨兵；
//   6. 池号 15 当前保留，越界池号必须在索引 g_pools[] 之前被拒。
//
// 为什么不把这些写进板上用例：sizeof/offsetof 是编译期事实，宿主与目标在
// ILP32 下一致；板上重复验证只会增加出问题时的排查面，不会增加保障。

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <set>

extern "C" {
#include "sz_obj.h"
}

namespace {

// 句柄位段边界样本：每个字段的最小/最大/越界值
struct HandleCase {
    uint32_t pool;
    uint32_t slot;
    uint32_t gen;
    uint32_t expect_pool;
    uint32_t expect_slot;
    uint32_t expect_gen;
};

}  // namespace

// ---------------------------------------------------------------------------
// S2.1 数据结构尺寸
// ---------------------------------------------------------------------------

TEST(SzObjLayout, ObjectHeaderIsEightBytes) {
    // 8 B 对象头是槽内偏移 0 的固定前缀；变大会挤压所有子类载荷
    EXPECT_EQ(sizeof(osz_obj_t), 8u);
    EXPECT_EQ(alignof(osz_obj_t), 4u);
}

TEST(SzObjLayout, PoolDescriptorIsSixteenBytes) {
    /*
     * 16 B 是 **RV32 ILP32** 的事实：描述符里有 base 与 slots 两个指针。
     * 宿主是 64 bit，指针 8 B，同一个结构体自然更大 —— 那不是缺陷，是两台
     * 机器。所以宿主上断言"字段布局对"，RV32 尺寸交给 sz_obj.h 里
     * __SIZEOF_POINTER__ == 4 的静态断言在交叉编译时把关（两边各守一段）。
     */
    if (sizeof(void *) == 4) {
        EXPECT_EQ(sizeof(sz_pool_t), 16u);
    }

    /* 字段顺序与成员构成：base 在偏移 0，且没有意外多出来的成员 */
    EXPECT_EQ(__builtin_offsetof(sz_pool_t, base), 0u);
    EXPECT_EQ(sizeof(sz_pool_t),
              sizeof(void *) +        // base
              sizeof(sz_slot_t *) +   // slots
              sizeof(uint16_t) +      // slot_size
              sizeof(uint8_t) * 6u);  // slot_cnt/id/type/used/hwm/exhaust_cnt
}

TEST(SzObjLayout, SlotIsTwelveOrSixteenBytes) {
    // release 12 B / debug 16 B。107 条内核槽 → 1284 / 1712 B
#if defined(OSZ_DEBUG) && OSZ_DEBUG
    EXPECT_EQ(sizeof(sz_slot_t), 16u);
#else
    EXPECT_EQ(sizeof(sz_slot_t), 12u);
#endif
}

TEST(SzObjLayout, PoolArrayHoldsSixteenEntries) {
    // pool 字段 4 bit，数组必须正好 16 —— 少了会越界，多了浪费且掩盖编码错位
    EXPECT_EQ(OSZ_POOL_NR, 16u);
    // 4 bit 恰好能索引 0..15：多一个都没地方放
    EXPECT_EQ((1u << 4), OSZ_POOL_NR);
}

TEST(SzObjLayout, SlotCountStopsAtSentinel) {
    // 位图用第 255 位做哨兵，所以有效槽号是 0..254
    EXPECT_EQ(OSZ_SLOT_MAX, 254u);
    EXPECT_EQ(OSZ_SLOT_SENTINEL, 255u);
}

// ---------------------------------------------------------------------------
// S2.2 句柄编解码
// ---------------------------------------------------------------------------

TEST(SzHandle, EmptyHandleIsZero) {
    EXPECT_EQ(OSZ_H_NULL, 0u);
    // 空句柄解出来三个字段全 0
    EXPECT_EQ(OSZ_H_POOL(OSZ_H_NULL), 0u);
    EXPECT_EQ(OSZ_H_SLOT(OSZ_H_NULL), 0u);
    EXPECT_EQ(OSZ_H_GEN(OSZ_H_NULL), 0u);
}

TEST(SzHandle, FirstGenerationIsOneNotZero) {
    // 这是本设计最关键的一条：池 0 槽 0 的首代句柄必须是 1，不能是 0。
    // 若首代从 0 开始，合法句柄与空句柄无法区分，所有"判 h==0"的检查失效。
    EXPECT_EQ(OSZ_GEN_FIRST, 1u);
    EXPECT_EQ(OSZ_H_MAKE(0, 0, OSZ_GEN_FIRST), 1u);
    EXPECT_NE(OSZ_H_MAKE(0, 0, OSZ_GEN_FIRST), OSZ_H_NULL);
}

TEST(SzHandle, MakeAndDecodeAreInverse) {
    const HandleCase cases[] = {
        {0,   0,   1,        0,   0,   1},
        {0,   1,   1,        0,   1,   1},
        {1,   0,   1,        1,   0,   1},
        {15,  254, 0xFFFFFu, 15,  254, 0xFFFFFu},
        {5,   10,  0x12345u, 5,   10,  0x12345u},
        {14,  127, 0x00001u, 14,  127, 0x00001u},
    };

    for (const auto &c : cases) {
        const uint32_t h = OSZ_H_MAKE(c.pool, c.slot, c.gen);
        EXPECT_EQ(OSZ_H_POOL(h), c.expect_pool) << "h=" << std::hex << h;
        EXPECT_EQ(OSZ_H_SLOT(h), c.expect_slot) << "h=" << std::hex << h;
        EXPECT_EQ(OSZ_H_GEN(h),  c.expect_gen)  << "h=" << std::hex << h;
    }
}

TEST(SzHandle, FieldsDoNotPolluteEachOther) {
    // 每个字段都做掩码：调用方传超界值时截断，而不是溢出污染邻居
    const uint32_t h = OSZ_H_MAKE(0xFFu, 0x1FFu, 0x1FFFFFu);

    EXPECT_EQ(OSZ_H_POOL(h), 0xFu);        // 只留低 4 bit
    EXPECT_EQ(OSZ_H_SLOT(h), 0xFFu);       // 只留低 8 bit
    EXPECT_EQ(OSZ_H_GEN(h), 0xFFFFFu);     // 只留低 20 bit
}

TEST(SzHandle, GenNeverAdvancesToZero) {
    // 回绕跳过 0：否则 0xFFFFF 之后槽位回到"空"状态，与从未发布无法区分
    EXPECT_EQ(sz_gen_next(0xFFFFEu), 0xFFFFFu);
    EXPECT_EQ(sz_gen_next(0xFFFFFu), OSZ_GEN_FIRST);
    EXPECT_EQ(sz_gen_next(OSZ_GEN_FIRST), 2u);

    /*
     * 连续推进整个周期（1..0xFFFFF 共 0xFFFFF 个值），永远拿不到 0，
     * 且走完一圈精确回到起点。
     *
     * 步数是 0xFFFFF 而不是 0x100000：合法 gen 的取值个数就是 0xFFFFF
     * （1 到 2^20-1），0 不在集合里。多走一步会再落到 2，看起来"也合法"，
     * 但这个写法会掩盖"周期长度算错"这类错误。
     */
    uint32_t g = OSZ_GEN_FIRST;
    for (uint32_t i = 0; i < OSZ_GEN_MAX; ++i) {
        g = sz_gen_next(g);
        ASSERT_NE(g, 0u) << "第 " << i << " 步退化为 0";
    }
    // 走完完整一圈回到起点
    EXPECT_EQ(g, OSZ_GEN_FIRST);
}

TEST(SzHandle, AllValidCombinationsRoundTrip) {
    // 不抽样：把 pool×slot 全组合、每个字段的边界 gen 都过一遍。
    // 组合数 16×255×3 ≈ 12k，宿主上瞬时完成，能钉住"某个特定位置写错"。
    const uint32_t gens[] = {OSZ_GEN_FIRST, 0x80000u, OSZ_GEN_MAX};

    std::set<uint32_t> seen;
    for (uint32_t p = 0; p < OSZ_POOL_NR; ++p) {
        for (uint32_t s = 0; s <= OSZ_SLOT_MAX; ++s) {
            for (uint32_t g : gens) {
                const uint32_t h = OSZ_H_MAKE(p, s, g);
                ASSERT_EQ(OSZ_H_POOL(h), p);
                ASSERT_EQ(OSZ_H_SLOT(h), s);
                ASSERT_EQ(OSZ_H_GEN(h), g);
                seen.insert(h);
            }
        }
    }
    // 所有组合必须互不相同（编码是双射，不是"大致唯一"）
    EXPECT_EQ(seen.size(), static_cast<size_t>(OSZ_POOL_NR) *
                               (OSZ_SLOT_MAX + 1u) * 3u);
}

// ---------------------------------------------------------------------------
// 槽记录打包：gen_st 一个 32 bit 字里装 state/type/gen
// ---------------------------------------------------------------------------

TEST(SzSlotPack, FieldsAreIndependent) {
    const uint32_t w = SZ_GEN_ST(SZ_ST_ALIVE, OSZ_OT_SEM, 0x12345u);

    EXPECT_EQ(SZ_STATE(w), static_cast<uint32_t>(SZ_ST_ALIVE));
    EXPECT_EQ(SZ_TYPE(w),  static_cast<uint32_t>(OSZ_OT_SEM));
    EXPECT_EQ(SZ_GEN(w),   0x12345u);
}

TEST(SzSlotPack, AllStatesAndTypesRoundTrip) {
    const uint32_t states[] = {SZ_ST_FREE, SZ_ST_INIT, SZ_ST_ALIVE,
                               SZ_ST_DEGRADED, SZ_ST_QUAR, SZ_ST_DEAD};
    const uint32_t types[] = {OSZ_OT_FREE, OSZ_OT_OBJ, OSZ_OT_TASK,
                              OSZ_OT_SEM, OSZ_OT_EVT, OSZ_OT_MTX,
                              OSZ_OT_SWT, OSZ_OT_SLAB, OSZ_OT_HEAP};

    for (uint32_t st : states) {
        for (uint32_t ty : types) {
            const uint32_t w = SZ_GEN_ST(st, ty, OSZ_GEN_FIRST);
            ASSERT_EQ(SZ_STATE(w), st) << "st=" << st << " ty=" << ty;
            ASSERT_EQ(SZ_TYPE(w), ty) << "st=" << st << " ty=" << ty;
            ASSERT_EQ(SZ_GEN(w), OSZ_GEN_FIRST);
        }
    }
}

TEST(SzSlotPack, StateIsTheHighByte) {
    // 顺序硬约束：state 在 [31:24]、type 在 [23:20]、gen 在 [19:0]。
    // 一旦有人调整位段，Debug 构建下的内存视图、以及"先读 state 再判 gen"
    // 这类单次加载拆字段的代码都要跟着改。
    const uint32_t w = SZ_GEN_ST(SZ_ST_DEAD, OSZ_OT_MTX, 0xFFFFFu);

    EXPECT_EQ(w >> 24, static_cast<uint32_t>(SZ_ST_DEAD));
    EXPECT_EQ((w >> 20) & 0xFu, static_cast<uint32_t>(OSZ_OT_MTX));
    EXPECT_EQ(w & 0xFFFFFu, 0xFFFFFu);
}
