// S2.4 / S2.5：销毁（retire / degrade）与 debug 隔离区
//
// 守的不变量（《对象管理模块详细设计》§7.4、§7.5、§7.6、§11.4）：
//
//   1. retire 是**唯一**的失效提交点：对象头先 DEAD，槽表 gen=next(gen)，
//      used--；旧句柄立即 STALE，重复 retire 不得二次 used-- 或二次入队；
//   2. 顺序不可反：先失效再让子类摘链的话，子类已无法通过句柄定位目标，
//      而调度器/等待队列仍能从旧节点取到它 —— 所以接口要求**调用方先摘链**，
//      object 只做最后的身份终止；
//   3. 毒化范围有界：只毒对象头之后的控制区，**绝不**清任务栈
//      （retire 在关中断里跑，清 8 KB 栈会把中断关成毫秒级）；
//   4. debug 下 retire → QUAR、位图**保持占用**、used--；
//      release 下直接 DEAD、位图清零。两者语义不同，不能混为一谈；
//   5. 隔离区按 **create attempt** 推进（不是 tick、不是全局次数）：
//      每次合法 reserve 在取位图前至多放行最老的一条，所以池被 QUAR
//      占满也不会永久自锁；
//   6. 隔离项 state/gen 与记录不符 = 硬损坏 → CORRUPT，且**不清**位图
//      （清掉就等于替别人释放了槽）。
//
// 这批用例同时覆盖 debug 与 release 两种构建：用编译期分支分别断言，
// 而不是"只测 release"。debug 是唯一能证明"证据窗口真的存在"的构建。

#include <gtest/gtest.h>

extern "C" {
#include "sz_obj.h"
}

namespace {

constexpr uint8_t  kPool    = 0;
constexpr uint32_t kSlots   = 8;
constexpr uint32_t kSlotSiz = 16;

/* 池存储 = 槽区 + 紧随其后的槽表（register 会把 slots 放在槽区之后） */
struct PoolStorage {
    alignas(8) uint8_t slots[kSlotSiz * kSlots];
    alignas(8) uint8_t table[kSlots * sizeof(sz_slot_t)];
};

static PoolStorage g_store;

class SzDestroy : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_EQ(sz_obj_module_init(), OS_OK);
        ASSERT_EQ(sz_obj_pool_register(kPool, g_store.slots, kSlotSiz, kSlots,
                                       OSZ_OT_OBJ), OS_OK);
    }

    /* 造一个已发布的 ALIVE 对象，返回句柄 */
    uint32_t MakeAlive(uint16_t owner = 1) {
        osz_obj_t *m = nullptr;
        uint32_t h = 0;
        EXPECT_EQ(sz_obj_reserve(kPool, OSZ_OT_OBJ, owner, owner, 0, &m, &h, "t"), OS_OK);
        EXPECT_EQ(m != nullptr, true);
        EXPECT_EQ(sz_obj_publish(h, OSZ_OT_OBJ), OS_OK);
        return h;
    }
};

}  // namespace

// ---------------------------------------------------------------------------
// retire：唯一失效提交点
// ---------------------------------------------------------------------------

TEST_F(SzDestroy, RetireMakesHandleStaleImmediately) {
    const uint32_t h = MakeAlive();

    osz_obj_t *got = nullptr;
    ASSERT_EQ(sz_obj_resolve(h, OSZ_OT_OBJ, &got), OS_OK);
    ASSERT_NE(got, nullptr);

    ASSERT_EQ(sz_obj_retire(h, OSZ_OT_OBJ), OS_OK);

    // 旧句柄立即失效 —— 这是 gen++ 的全部意义
    got = reinterpret_cast<osz_obj_t *>(0x1);
    EXPECT_EQ(sz_obj_resolve(h, OSZ_OT_OBJ, &got), OSZ_OBJ_E(OSZ_OBJ_ERR_STALE));
    EXPECT_EQ(got, nullptr);
}

TEST_F(SzDestroy, RetireBumpsGenAndDropsUsed) {
    const uint32_t h = MakeAlive();

    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPool, &st), OS_OK);
    ASSERT_EQ(st.used, 1u);

    const uint32_t sid = OSZ_H_SLOT(h);
    const uint32_t gen0 = OSZ_H_GEN(h);

    ASSERT_EQ(sz_obj_retire(h, OSZ_OT_OBJ), OS_OK);

    sz_obj_slot_view_t v{};
    ASSERT_EQ(sz_obj_slot_peek(kPool, sid, &v), OS_OK);

    // gen 推进一代，且绝不为 0
    EXPECT_EQ(v.gen, sz_gen_next(gen0));
    EXPECT_NE(v.gen, 0u);

    // used 恰好减一
    ASSERT_EQ(sz_obj_pool_stat(kPool, &st), OS_OK);
    EXPECT_EQ(st.used, 0u);
}

TEST_F(SzDestroy, RetireTwiceIsStaleWithoutDoubleDecrement) {
    const uint32_t h = MakeAlive();
    ASSERT_EQ(sz_obj_retire(h, OSZ_OT_OBJ), OS_OK);

    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPool, &st), OS_OK);
    const uint32_t used_after_first = st.used;

    // 第二次必须 STALE，且**不得**二次 used--（那会把计数带成负数/回绕）
    EXPECT_EQ(sz_obj_retire(h, OSZ_OT_OBJ), OSZ_OBJ_E(OSZ_OBJ_ERR_STALE));

    ASSERT_EQ(sz_obj_pool_stat(kPool, &st), OS_OK);
    EXPECT_EQ(st.used, used_after_first);
}

TEST_F(SzDestroy, RetireRejectsUnknownHandle) {
    // 空句柄 / gen=0 / 从未发布过的槽
    EXPECT_EQ(sz_obj_retire(OSZ_H_NULL, OSZ_OT_OBJ), OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL));
    EXPECT_EQ(sz_obj_retire(OSZ_H_MAKE(kPool, 0, 0), OSZ_OT_OBJ),
              OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL));

    // 池里没有对象时的 FRERE 槽：STALE（不是这一代）
    EXPECT_EQ(sz_obj_retire(OSZ_H_MAKE(kPool, 3, OSZ_GEN_FIRST), OSZ_OT_OBJ),
              OSZ_OBJ_E(OSZ_OBJ_ERR_STALE));
}

TEST_F(SzDestroy, RetireRejectsTypeMismatch) {
    const uint32_t h = MakeAlive();

    // 用错类型的删除入口：必须是 TYPE，且对象保持 ALIVE
    EXPECT_EQ(sz_obj_retire(h, OSZ_OT_SEM), OSZ_OBJ_E(OSZ_OBJ_ERR_TYPE));

    osz_obj_t *got = nullptr;
    EXPECT_EQ(sz_obj_resolve(h, OSZ_OT_OBJ, &got), OS_OK);
    EXPECT_NE(got, nullptr);

    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPool, &st), OS_OK);
    EXPECT_EQ(st.used, 1u);
}

TEST_F(SzDestroy, RetireRejectsInitState) {
    // INIT 是"资源已保留但未发布"，只能 abort，不能 retire —— 走错路会把
    // 一个从未对外的槽推进代际，消耗掉本不该消耗的身份
    osz_obj_t *m = nullptr;
    uint32_t h = 0;
    ASSERT_EQ(sz_obj_reserve(kPool, OSZ_OT_OBJ, 1, 1, 0, &m, &h, "t"), OS_OK);

    EXPECT_EQ(sz_obj_retire(h, OSZ_OT_OBJ), OSZ_OBJ_E(OSZ_OBJ_ERR_STATE));

    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPool, &st), OS_OK);
    EXPECT_EQ(st.used, 1u);
}

TEST_F(SzDestroy, RetirePoisonsControlAreaButNotBeyondSlot) {
    /*
     * 毒化必须**有界**：只覆盖本槽对象头之后的控制区。
     *
     * 这条用例守两件事：
     *   ① 控制区确实被写成了毒值（0xCD）—— 释放后裸指针写能看出痕迹；
     *   ② 相邻槽没被波及 —— 越界毒化会把别人的对象写坏，而那种损坏
     *      要等到很后面才表现为"某个不相干的对象字段莫名其妙变了"。
     */
    const uint32_t h0 = MakeAlive();
    const uint32_t h1 = MakeAlive();

    osz_obj_t *m0 = nullptr;
    osz_obj_t *m1 = nullptr;
    ASSERT_EQ(sz_obj_resolve(h0, OSZ_OT_OBJ, &m0), OS_OK);
    ASSERT_EQ(sz_obj_resolve(h1, OSZ_OT_OBJ, &m1), OS_OK);

    /* 先给两个槽的控制区写上可识别的标记 */
    for (uint32_t i = sizeof(osz_obj_t); i < kSlotSiz; ++i) {
        reinterpret_cast<uint8_t *>(m0)[i] = 0xAA;
        reinterpret_cast<uint8_t *>(m1)[i] = 0xAA;
    }

    ASSERT_EQ(sz_obj_retire(h0, OSZ_OT_OBJ), OS_OK);

    /* 被退休那个槽：控制区变成毒值（尾 4 B 守卫除外） */
    for (uint32_t i = sizeof(osz_obj_t); i < kSlotSiz - 4u; ++i) {
        EXPECT_EQ(reinterpret_cast<uint8_t *>(m0)[i], 0xCD) << "offset " << i;
    }

    /* 邻居槽：一个字节都没被动过 */
    for (uint32_t i = sizeof(osz_obj_t); i < kSlotSiz; ++i) {
        EXPECT_EQ(reinterpret_cast<uint8_t *>(m1)[i], 0xAA) << "neighbor offset " << i;
    }
}

TEST_F(SzDestroy, RetiredSlotIsReusableWithNewGen) {
    // C05：销毁后同槽新建，旧句柄 STALE，新句柄只有 gen 不同
    const uint32_t h_old = MakeAlive();
    const uint32_t sid = OSZ_H_SLOT(h_old);

    ASSERT_EQ(sz_obj_retire(h_old, OSZ_OT_OBJ), OS_OK);

    osz_obj_t *m = nullptr;
    uint32_t h_new = 0;
    ASSERT_EQ(sz_obj_reserve(kPool, OSZ_OT_OBJ, 1, 1, 0, &m, &h_new, "t"), OS_OK);
    ASSERT_EQ(sz_obj_publish(h_new, OSZ_OT_OBJ), OS_OK);

    // 复用同一个槽
    EXPECT_EQ(OSZ_H_SLOT(h_new), sid);
    // 但代际不同
    EXPECT_NE(OSZ_H_GEN(h_new), OSZ_H_GEN(h_old));
    EXPECT_EQ(OSZ_H_GEN(h_new), sz_gen_next(OSZ_H_GEN(h_old)));

    osz_obj_t *got = nullptr;
    EXPECT_EQ(sz_obj_resolve(h_old, OSZ_OT_OBJ, &got), OSZ_OBJ_E(OSZ_OBJ_ERR_STALE));
    EXPECT_EQ(sz_obj_resolve(h_new, OSZ_OT_OBJ, &got), OS_OK);
}

// ---------------------------------------------------------------------------
// degrade：逻辑降级但仍计 used
// ---------------------------------------------------------------------------

TEST_F(SzDestroy, DegradeBlocksNormalAccessButKeepsUsed) {
    const uint32_t h = MakeAlive();

    ASSERT_EQ(sz_obj_degrade(h, OSZ_OT_OBJ), OS_OK);

    // 普通 resolve 拒绝
    osz_obj_t *got = nullptr;
    EXPECT_EQ(sz_obj_resolve(h, OSZ_OT_OBJ, &got), OSZ_OBJ_E(OSZ_OBJ_ERR_STATE));
    EXPECT_EQ(got, nullptr);

    // 但仍计 used：DEGRADED 是"还在，但已冻结"，资源没释放
    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPool, &st), OS_OK);
    EXPECT_EQ(st.used, 1u);

    sz_obj_slot_view_t v{};
    ASSERT_EQ(sz_obj_slot_peek(kPool, OSZ_H_SLOT(h), &v), OS_OK);
    EXPECT_EQ(v.state, SZ_ST_DEGRADED);
    EXPECT_TRUE(v.bitmap_used);      // 物理槽仍占着
    EXPECT_EQ(v.gen, OSZ_H_GEN(h));  // 代际不变
}

TEST_F(SzDestroy, DegradeIsNotReversible) {
    const uint32_t h = MakeAlive();
    ASSERT_EQ(sz_obj_degrade(h, OSZ_OT_OBJ), OS_OK);

    // 本版没有恢复入口：再 degrade 一次必须被拒（它已经不是 ALIVE）
    EXPECT_EQ(sz_obj_degrade(h, OSZ_OT_OBJ), OSZ_OBJ_E(OSZ_OBJ_ERR_STATE));

    // publish/abort 也不能把它救回来
    EXPECT_EQ(sz_obj_publish(h, OSZ_OT_OBJ), OSZ_OBJ_E(OSZ_OBJ_ERR_STATE));
    /*
     * abort 返回 STATE 而不是 STALE —— 这条按设计文档 §10.1 的划分：
     *   STALE = 旧 gen / FREE / DEAD / QUAR，即"不是这一代了"；
     *   STATE = INIT / DEGRADED，即"对象还在，但当前状态不允许这个操作"。
     * DEGRADED 的对象仍然存在、仍占 used、诊断读得到，所以是 STATE。
     * 报 STALE 会误导调用方去清理本地句柄，而其实它该做的是走受控销毁。
     */
    EXPECT_EQ(sz_obj_abort(h, OSZ_OT_OBJ), OSZ_OBJ_E(OSZ_OBJ_ERR_STATE));
}

TEST_F(SzDestroy, DegradedObjectCanBeRetired) {
    // DEGRADED 必须仍可被销毁：否则降级就成了永久泄漏
    const uint32_t h = MakeAlive();
    ASSERT_EQ(sz_obj_degrade(h, OSZ_OT_OBJ), OS_OK);
    ASSERT_EQ(sz_obj_retire(h, OSZ_OT_OBJ), OS_OK);

    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPool, &st), OS_OK);
    EXPECT_EQ(st.used, 0u);
}

// ---------------------------------------------------------------------------
// 隔离区：debug 下 QUAR，release 下直接 DEAD
// ---------------------------------------------------------------------------

TEST_F(SzDestroy, RetireLandsInQuarantineOnlyInDebugBuild) {
    const uint32_t h = MakeAlive();
    const uint32_t sid = OSZ_H_SLOT(h);

    ASSERT_EQ(sz_obj_retire(h, OSZ_OT_OBJ), OS_OK);

    sz_obj_slot_view_t v{};
    ASSERT_EQ(sz_obj_slot_peek(kPool, sid, &v), OS_OK);

#if OSZ_CFG_MEM_DEBUG
    // debug：物理槽仍被占住，留证据窗口
    EXPECT_EQ(v.state, SZ_ST_QUAR);
    EXPECT_TRUE(v.bitmap_used);
    // 隔离项计数可见
    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPool, &st), OS_OK);
    EXPECT_EQ(st.quar_cnt, 1u);
#else
    // release：直接回收，位图清零
    EXPECT_EQ(v.state, SZ_ST_DEAD);
    EXPECT_FALSE(v.bitmap_used);
    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPool, &st), OS_OK);
    EXPECT_EQ(st.quar_cnt, 0u);
#endif
}

TEST_F(SzDestroy, QuarantineAdvancesOnePerCreateAttempt) {
    /*
     * D02/D03/D05：隔离按 **create attempt** 推进，不是 tick、不是全局次数。
     *
     * 这条是整个隔离设计的核心可证伪点：
     *   - 每次合法 reserve 在取位图前至多放行**一条**最老隔离项；
     *   - 即使池被 QUAR 占满，后续 attempt 也能逐条放行 → 不会永久自锁。
     *
     * release 构建下隔离区不存在（D=0），本条退化为"池立刻可用"。
     */
    /* 把 8 个槽全部造出来再全部 retire */
    uint32_t hs[kSlots];
    for (uint32_t i = 0; i < kSlots; ++i) {
        hs[i] = MakeAlive();
    }
    for (uint32_t i = 0; i < kSlots; ++i) {
        ASSERT_EQ(sz_obj_retire(hs[i], OSZ_OT_OBJ), OS_OK);
    }

    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPool, &st), OS_OK);
    EXPECT_EQ(st.used, 0u);

#if OSZ_CFG_MEM_DEBUG
    /* debug 池深度 D 条（这里 8 槽 = D 上限），全部处于隔离 */
    EXPECT_EQ(st.quar_cnt, kSlots);

    /*
     * 关键：池已被隔离项占满，但 reserve 仍必须成功 ——
     * 每次 attempt 放行一条最老的隔离项，回收进度不依赖"先有空槽"。
     */
    for (uint32_t i = 0; i < kSlots; ++i) {
        osz_obj_t *m = nullptr;
        uint32_t h = 0;
        ASSERT_EQ(sz_obj_reserve(kPool, OSZ_OT_OBJ, 1, 1, 0, &m, &h, "t"), OS_OK)
            << "第 " << i << " 次 attempt 自锁了";
        ASSERT_EQ(sz_obj_abort(h, OSZ_OT_OBJ), OS_OK);   /* 立刻还回去，只验证可取 */
    }
#else
    /* release：没有隔离，8 个槽应当立刻全部可用 */
    EXPECT_EQ(st.quar_cnt, 0u);
    for (uint32_t i = 0; i < kSlots; ++i) {
        osz_obj_t *m = nullptr;
        uint32_t h = 0;
        ASSERT_EQ(sz_obj_reserve(kPool, OSZ_OT_OBJ, 1, 1, 0, &m, &h, "t"), OS_OK);
        ASSERT_EQ(sz_obj_abort(h, OSZ_OT_OBJ), OS_OK);
    }
#endif
}

TEST_F(SzDestroy, QuarantineEntryIsFifo) {
    /*
     * 先进先出：先退休的槽先被放行。
     *
     * 如果做成 LIFO，最新退休的那个会被立刻复用 —— 而它恰恰是"最可能有
     * 悬垂指针在外面"的那个，证据窗口就白开了。
     */
    uint32_t h_first  = MakeAlive();
    uint32_t h_second = MakeAlive();

    ASSERT_EQ(sz_obj_retire(h_first,  OSZ_OT_OBJ), OS_OK);
    ASSERT_EQ(sz_obj_retire(h_second, OSZ_OT_OBJ), OS_OK);

    /* 一次 attempt 放行最老的一条（h_first 那个槽），然后自己占一个新槽 */
    osz_obj_t *m = nullptr;
    uint32_t h = 0;
    ASSERT_EQ(sz_obj_reserve(kPool, OSZ_OT_OBJ, 1, 1, 0, &m, &h, "t"), OS_OK);

#if OSZ_CFG_MEM_DEBUG
    /*
     * FIFO 的判据是"哪个槽被选走了"，不是"它现在停在什么状态"。
     *
     * 放行（QUAR→DEAD、位图清）与分配（DEAD→INIT、位图置）发生在同一次
     * reserve 里，中间没有可观察的间隙 —— 所以放行完的槽立刻被本次 reserve
     * 占用，看到的是 INIT，而不是 DEAD。第一版按"停在 DEAD"断言，是把这个
     * 瞬态当成了稳态。
     *
     * 真正能区分 FIFO 与 LIFO 的事实是：本次拿到的必须是**最老那个**槽。
     */
    EXPECT_EQ(OSZ_H_SLOT(h), OSZ_H_SLOT(h_first))
        << "应复用最老（先退休）的槽；复用第二个说明是 LIFO";
    EXPECT_EQ(OSZ_H_GEN(h), sz_gen_next(OSZ_H_GEN(h_first)))
        << "复用时应沿用退休时推进过的 gen";

    /* 另一个槽仍在隔离：状态 QUAR、位图保持占用、旧句柄已失效 */
    sz_obj_slot_view_t v2{};
    ASSERT_EQ(sz_obj_slot_peek(kPool, OSZ_H_SLOT(h_second), &v2), OS_OK);
    EXPECT_EQ(v2.state, SZ_ST_QUAR);
    EXPECT_TRUE(v2.bitmap_used);

    osz_obj_t *got = nullptr;
    EXPECT_EQ(sz_obj_resolve(h_second, OSZ_OT_OBJ, &got),
              OSZ_OBJ_E(OSZ_OBJ_ERR_STALE));
#endif

    ASSERT_EQ(sz_obj_abort(h, OSZ_OT_OBJ), OS_OK);
}

// ---------------------------------------------------------------------------
// 计数守恒：位图占位数 == used + quar（debug）/ used（release）
// ---------------------------------------------------------------------------

TEST_F(SzDestroy, BitmapUsedEqualsUsedPlusQuarantine) {
    /*
     * 这条是账本自洽的**总断言**。
     *
     * used 刻意不含 QUAR：QUAR 已逻辑死亡（旧句柄已失效），但物理槽仍占着。
     * 于是两条恒等式必须同时成立：
     *   release: bitmap_used == used
     *   debug  : bitmap_used == used + quar_cnt
     *
     * 一旦有人把 QUAR 计进 used（或忘了从 used 里减），这里立刻红。
     * 这类错误在别处只会表现为"容量莫名少了几格"，极难定位。
     */
    /* 混合状态：2 个存活、2 个隔离、其余空闲 */
    uint32_t alive1 = MakeAlive();
    uint32_t alive2 = MakeAlive();
    uint32_t dead1  = MakeAlive();
    uint32_t dead2  = MakeAlive();

    ASSERT_EQ(sz_obj_retire(dead1, OSZ_OT_OBJ), OS_OK);
    ASSERT_EQ(sz_obj_retire(dead2, OSZ_OT_OBJ), OS_OK);

    (void)alive1;
    (void)alive2;

    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPool, &st), OS_OK);
    EXPECT_EQ(st.used, 2u);

    /* 数位图里被置位的个数 */
    uint32_t bitmap_used = 0;
    for (uint32_t i = 0; i < kSlots; ++i) {
        sz_obj_slot_view_t v{};
        ASSERT_EQ(sz_obj_slot_peek(kPool, i, &v), OS_OK);
        if (v.bitmap_used) {
            bitmap_used++;
        }
    }

#if OSZ_CFG_MEM_DEBUG
    EXPECT_EQ(st.quar_cnt, 2u);
    EXPECT_EQ(bitmap_used, st.used + st.quar_cnt);
#else
    EXPECT_EQ(st.quar_cnt, 0u);
    EXPECT_EQ(bitmap_used, st.used);
#endif
}
