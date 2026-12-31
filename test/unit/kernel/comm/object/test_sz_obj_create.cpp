// S2.3：创建事务（reserve / publish / abort）与 resolve
//
// 守的不变量（《对象管理模块详细设计》§7.1~§7.3、§5.1、§5.2）：
//
//   1. reserve 后槽是 INIT、位图占用、used++，但**普通 resolve 看不见**它 ——
//      半初始化对象绝不能对业务可见，这是"INIT 不是可服务态"的全部意义；
//   2. publish 是**唯一**发布点：提交前 abort 可用，提交后 abort 必须被拒；
//   3. abort 不改 gen、不进隔离区、used 恰好回退（不二次 used--）；
//   4. resolve 的失败必须**可区分**：参数错 / 能力不存在 / 代际过期 /
//      状态不可用 / 类型不符 / 元数据损坏，六种原因对应六种调用方动作；
//   5. 位图与槽表的矛盾必须报 CORRUPT，不能"挑一个看起来合理的继续"；
//   6. 失败路径零副作用：除了 NOMEM 的饱和计数，任何失败都不改账本。
//
// 为什么这些必须在宿主上测：宿主可以把池摆成任意畸形状态（位图与槽表打架、
// gen=0、slot 越界），板上做不到 —— 板上只能观察到"正常路径对"。

#include <gtest/gtest.h>

#include <vector>

extern "C" {
#include "sz_obj.h"
}

namespace {

constexpr uint8_t kPoolObj  = 0;   // 通用叶子对象池
constexpr uint8_t kPoolSem  = 5;   // 信号量池
constexpr int     kPoolSlots = 8;  // 测试用池规模：小到能手工摆状态

/*
 * 每个槽的物理跨度：对象头 + 若干控制字节 + 尾守卫。
 * 取 16 B（4 B 对齐，够放 8 B 对象头 + 4 B 控制区 + 4 B 守卫）。
 */
constexpr uint32_t kSlotSize = 16;

/*
 * 池存储 = 槽区 + 槽表。
 *
 * 这一点踩过坑：sz_obj_pool_register 把槽表**紧跟在槽区之后**（base +
 * slot_size*slot_cnt），所以调用方必须为两者一起分配。第一版只按
 * kPoolSlots*2 个 u64 分配，槽表写到数组之外，把紧邻的 g_pools 描述符
 * 直接踩坏 —— 表现是 pool_stat 报出另一个池的 slot_cnt，看上去像"注册没生效"。
 *
 * 用 struct 把两段绑在一起，比手工算偏移更难写错。
 */
struct PoolStorage {
    alignas(8) uint8_t slots[kSlotSize * kPoolSlots];
    alignas(8) uint8_t slot_table[kPoolSlots * sizeof(sz_slot_t)];
};

static PoolStorage g_pool_obj_store;
static PoolStorage g_pool_sem_store;

class SzCreate : public ::testing::Test {
protected:
    void SetUp() override {
        // 每次用例从"刚初始化"的状态开始：FREE、type=池型、gen=1、位图空
        ASSERT_EQ(sz_obj_module_init(), OS_OK);
        ASSERT_EQ(sz_obj_pool_register(kPoolObj, g_pool_obj_store.slots, kSlotSize,
                                       kPoolSlots, OSZ_OT_OBJ), OS_OK);
        ASSERT_EQ(sz_obj_pool_register(kPoolSem, g_pool_sem_store.slots, kSlotSize,
                                       kPoolSlots, OSZ_OT_SEM), OS_OK);
    }
};

}  // namespace

// ---------------------------------------------------------------------------
// 池初始化
// ---------------------------------------------------------------------------

TEST_F(SzCreate, FreshPoolHasNoUsedSlots) {
    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPoolObj, &st), OS_OK);

    EXPECT_EQ(st.slot_cnt, static_cast<uint32_t>(kPoolSlots));
    EXPECT_EQ(st.used, 0u);
    EXPECT_EQ(st.hwm, 0u);
    EXPECT_EQ(st.exhaust_cnt, 0u);
}

TEST_F(SzCreate, FreshSlotsAreFreeWithFirstGen) {
    // A03：扫描全部槽，必须 FREE + type 等于池型 + gen=1 + 位图 0。
    // 只清 .bss 而不显式初始化首代，会得到 gen=0 的槽 —— 那正是要防的。
    for (uint32_t i = 0; i < static_cast<uint32_t>(kPoolSlots); ++i) {
        sz_obj_slot_view_t v{};
        ASSERT_EQ(sz_obj_slot_peek(kPoolObj, i, &v), OS_OK) << "slot " << i;
        EXPECT_EQ(v.state, SZ_ST_FREE) << "slot " << i;
        EXPECT_EQ(v.type,  OSZ_OT_OBJ) << "slot " << i;
        EXPECT_EQ(v.gen,   OSZ_GEN_FIRST) << "slot " << i;
        EXPECT_FALSE(v.bitmap_used) << "slot " << i;
    }
}

// ---------------------------------------------------------------------------
// reserve：保留但不可见
// ---------------------------------------------------------------------------

TEST_F(SzCreate, ReserveMakesSlotInitAndInvisible) {
    osz_obj_t *mem = nullptr;
    uint32_t token = 0;

    ASSERT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 1000, &mem, &token, "t"), OS_OK);

    ASSERT_NE(mem, nullptr);
    EXPECT_EQ(OSZ_H_POOL(token), static_cast<uint32_t>(kPoolObj));
    EXPECT_EQ(OSZ_H_GEN(token), OSZ_GEN_FIRST);   // 首代，且 reserve 不自增 gen
    EXPECT_EQ(mem->type, OSZ_OT_OBJ);
    EXPECT_EQ(mem->state, SZ_ST_INIT);

    // 槽是 INIT、位图占用、used=1
    sz_obj_slot_view_t v{};
    ASSERT_EQ(sz_obj_slot_peek(kPoolObj, OSZ_H_SLOT(token), &v), OS_OK);
    EXPECT_EQ(v.state, SZ_ST_INIT);
    EXPECT_TRUE(v.bitmap_used);

    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPoolObj, &st), OS_OK);
    EXPECT_EQ(st.used, 1u);
    EXPECT_EQ(st.hwm, 1u);

    // 关键：普通 resolve 看不见 INIT
    osz_obj_t *got = nullptr;
    EXPECT_EQ(sz_obj_resolve(token, OSZ_OT_OBJ, &got), OSZ_OBJ_E(OSZ_OBJ_ERR_STATE));
    EXPECT_EQ(got, nullptr);
}

TEST_F(SzCreate, ReserveFirstHandleOfPoolZeroSlotZeroIsOne) {
    // A02：池 0 槽 0 的首次创建必须给 0x00000001，不能是 0
    osz_obj_t *mem = nullptr;
    uint32_t token = 0;

    ASSERT_EQ(sz_obj_reserve(0, OSZ_OT_OBJ, 1, 1, 0, &mem, &token, "t"), OS_OK);
    EXPECT_EQ(token, 1u);
    EXPECT_NE(token, OSZ_H_NULL);
}

TEST_F(SzCreate, ReservePicksDistinctSlots) {
    std::vector<uint32_t> tokens;

    for (int i = 0; i < kPoolSlots; ++i) {
        osz_obj_t *mem = nullptr;
        uint32_t token = 0;
        ASSERT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &mem, &token, "t"), OS_OK)
            << "第 " << i << " 次";
        tokens.push_back(token);
    }

    // 槽号必须两两不同
    for (size_t i = 0; i < tokens.size(); ++i) {
        for (size_t j = i + 1; j < tokens.size(); ++j) {
            EXPECT_NE(OSZ_H_SLOT(tokens[i]), OSZ_H_SLOT(tokens[j]));
        }
    }
}

TEST_F(SzCreate, ReserveExhaustsToNoMemAndCountsSaturation) {
    for (int i = 0; i < kPoolSlots; ++i) {
        osz_obj_t *mem = nullptr;
        uint32_t token = 0;
        ASSERT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &mem, &token, "t"), OS_OK);
    }

    osz_obj_t *mem = reinterpret_cast<osz_obj_t *>(0x1);
    uint32_t token = 0xDEADBEEF;

    EXPECT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &mem, &token, "t"),
              OSZ_OBJ_E(OSZ_OBJ_ERR_NOMEM));
    // 失败必须把出参清零，不能留一个"看起来可用"的旧值
    EXPECT_EQ(mem, nullptr);
    EXPECT_EQ(token, OSZ_H_NULL);

    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPoolObj, &st), OS_OK);
    EXPECT_EQ(st.used, static_cast<uint32_t>(kPoolSlots));
    EXPECT_EQ(st.exhaust_cnt, 1u);   // 只有 NOMEM 才计数

    // 再失败一次，饱和计数继续长
    EXPECT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &mem, &token, "t"),
              OSZ_OBJ_E(OSZ_OBJ_ERR_NOMEM));
    ASSERT_EQ(sz_obj_pool_stat(kPoolObj, &st), OS_OK);
    EXPECT_EQ(st.exhaust_cnt, 2u);
}

TEST_F(SzCreate, ReserveRejectsBadArgumentsWithoutTouchingLedger) {
    osz_obj_t *mem = nullptr;
    uint32_t token = 0;

    // NULL 出参
    EXPECT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, nullptr, &token, "t"),
              OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL));
    EXPECT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &mem, nullptr, "t"),
              OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL));

    // 池号越界：必须在索引 g_pools[] 之前拒掉
    EXPECT_EQ(sz_obj_reserve(OSZ_POOL_NR, OSZ_OT_OBJ, 1, 1, 0, &mem, &token, "t"),
              OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL));
    EXPECT_EQ(sz_obj_reserve(0xFF, OSZ_OT_OBJ, 1, 1, 0, &mem, &token, "t"),
              OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL));

    // 类型 0 保留给"空记录"，不能成为已发布类型
    EXPECT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_FREE, 1, 1, 0, &mem, &token, "t"),
              OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL));

    /*
     * 类型与池不符（池声明 OBJ，却要 SEM）→ CORRUPT，不是 INVAL。
     *
     * 这条按设计文档 §7.1 的算法走：`p->type != type` 归 CORRUPT。理由是
     * 它多半不是"调用参数写错一个数"，而是池表/句柄映射配错了 —— 报 INVAL
     * 会让人去改调用处，报 CORRUPT 才指向"查配置"。§10.1 把 TYPE 留给
     * "句柄还活着但类型不对"（resolve 侧），reserve 侧没有句柄可谈。
     */
    EXPECT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_SEM, 1, 1, 0, &mem, &token, "t"),
              OSZ_OBJ_E(OSZ_OBJ_ERR_CORRUPT));

    // 账本必须一点没动
    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPoolObj, &st), OS_OK);
    EXPECT_EQ(st.used, 0u);
    EXPECT_EQ(st.exhaust_cnt, 0u);   // 参数错不伪装成容量耗尽
}

TEST_F(SzCreate, ReserveOnCroppedPoolIsNoSysNotNoMem) {
    // 池号合法但该池被裁剪（slot_cnt=0）：这是"能力不存在"，不是"容量不足"。
    // 两者混在一起，现场会去扩池，而其实该查构建配置。
    osz_obj_t *mem = nullptr;
    uint32_t token = 0;

    EXPECT_EQ(sz_obj_reserve(1, OSZ_OT_TASK, 1, 1, 0, &mem, &token, "t"),
              OSZ_OBJ_E(OSZ_OBJ_ERR_NOSYS));
}

// ---------------------------------------------------------------------------
// publish：唯一发布点
// ---------------------------------------------------------------------------

TEST_F(SzCreate, PublishMakesObjectResolvable) {
    osz_obj_t *mem = nullptr;
    uint32_t token = 0;

    ASSERT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 7, 3, 500, &mem, &token, "t"), OS_OK);
    ASSERT_EQ(sz_obj_publish(token, OSZ_OT_OBJ), OS_OK);

    EXPECT_EQ(mem->state, SZ_ST_ALIVE);

    osz_obj_t *got = nullptr;
    ASSERT_EQ(sz_obj_resolve(token, OSZ_OT_OBJ, &got), OS_OK);
    EXPECT_EQ(got, mem);
    EXPECT_EQ(got->owner, 7u);

    // resolve 成功不改状态与计数
    sz_obj_slot_view_t v{};
    ASSERT_EQ(sz_obj_slot_peek(kPoolObj, OSZ_H_SLOT(token), &v), OS_OK);
    EXPECT_EQ(v.state, SZ_ST_ALIVE);
    EXPECT_EQ(v.gen, OSZ_GEN_FIRST);
}

TEST_F(SzCreate, PublishTwiceIsRejected) {
    osz_obj_t *mem = nullptr;
    uint32_t token = 0;

    ASSERT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &mem, &token, "t"), OS_OK);
    ASSERT_EQ(sz_obj_publish(token, OSZ_OT_OBJ), OS_OK);

    // 已经不是 INIT 了，不得再发布
    EXPECT_EQ(sz_obj_publish(token, OSZ_OT_OBJ), OSZ_OBJ_E(OSZ_OBJ_ERR_STATE));
}

TEST_F(SzCreate, PublishRejectsTypeMismatch) {
    osz_obj_t *mem = nullptr;
    uint32_t token = 0;

    ASSERT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &mem, &token, "t"), OS_OK);
    EXPECT_EQ(sz_obj_publish(token, OSZ_OT_SEM), OSZ_OBJ_E(OSZ_OBJ_ERR_TYPE));

    // 被拒之后仍是 INIT，还可以正常发布
    EXPECT_EQ(sz_obj_publish(token, OSZ_OT_OBJ), OS_OK);
}

// ---------------------------------------------------------------------------
// abort：gen 不变、无残留
// ---------------------------------------------------------------------------

TEST_F(SzCreate, AbortRestoresLedgerWithoutBumpingGen) {
    osz_obj_t *mem = nullptr;
    uint32_t token = 0;

    ASSERT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &mem, &token, "t"), OS_OK);
    ASSERT_EQ(sz_obj_abort(token, OSZ_OT_OBJ), OS_OK);

    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPoolObj, &st), OS_OK);
    EXPECT_EQ(st.used, 0u);

    sz_obj_slot_view_t v{};
    ASSERT_EQ(sz_obj_slot_peek(kPoolObj, OSZ_H_SLOT(token), &v), OS_OK);

    // 首代 abort：回到 FREE（从未发布过），gen 不变
    EXPECT_EQ(v.state, SZ_ST_FREE);
    EXPECT_EQ(v.gen, OSZ_GEN_FIRST);
    EXPECT_FALSE(v.bitmap_used);

    // 槽可以再次被 reserve，且拿到的是同一个首代句柄
    osz_obj_t *mem2 = nullptr;
    uint32_t token2 = 0;
    ASSERT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &mem2, &token2, "t"), OS_OK);
    EXPECT_EQ(token2, token);
}

TEST_F(SzCreate, AbortAfterPublishIsRejected) {
    osz_obj_t *mem = nullptr;
    uint32_t token = 0;

    ASSERT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &mem, &token, "t"), OS_OK);
    ASSERT_EQ(sz_obj_publish(token, OSZ_OT_OBJ), OS_OK);

    // ALIVE 提交之后不得再走 abort —— 已是可见对象，只能经子类销毁路径
    EXPECT_EQ(sz_obj_abort(token, OSZ_OT_OBJ), OSZ_OBJ_E(OSZ_OBJ_ERR_STATE));

    // 对象仍然可用
    osz_obj_t *got = nullptr;
    EXPECT_EQ(sz_obj_resolve(token, OSZ_OT_OBJ, &got), OS_OK);
}

TEST_F(SzCreate, AbortTwiceIsRejected) {
    osz_obj_t *mem = nullptr;
    uint32_t token = 0;

    ASSERT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &mem, &token, "t"), OS_OK);
    ASSERT_EQ(sz_obj_abort(token, OSZ_OT_OBJ), OS_OK);

    // 第二次 abort 必须被拒，且不得二次 used--
    EXPECT_EQ(sz_obj_abort(token, OSZ_OT_OBJ), OSZ_OBJ_E(OSZ_OBJ_ERR_STALE));

    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPoolObj, &st), OS_OK);
    EXPECT_EQ(st.used, 0u);
}

// ---------------------------------------------------------------------------
// resolve：六种失败必须可区分
// ---------------------------------------------------------------------------

TEST_F(SzCreate, ResolveRejectsEmptyAndMalformedHandles) {
    osz_obj_t *got = nullptr;

    // 空句柄
    EXPECT_EQ(sz_obj_resolve(OSZ_H_NULL, OSZ_OT_OBJ, &got), OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL));
    EXPECT_EQ(got, nullptr);

    // gen=0 的句柄：任何合法句柄 gen 都非 0
    EXPECT_EQ(sz_obj_resolve(OSZ_H_MAKE(kPoolObj, 0, 0), OSZ_OT_OBJ, &got),
              OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL));

    // 池号越界（编码后 15，但该池未注册）
    EXPECT_EQ(sz_obj_resolve(OSZ_H_MAKE(15, 0, 1), OSZ_OT_OBJ, &got),
              OSZ_OBJ_E(OSZ_OBJ_ERR_NOSYS));

    // slot 越界：本池只有 8 槽
    EXPECT_EQ(sz_obj_resolve(OSZ_H_MAKE(kPoolObj, kPoolSlots, 1), OSZ_OT_OBJ, &got),
              OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL));

    // NULL 出参
    EXPECT_EQ(sz_obj_resolve(OSZ_H_MAKE(kPoolObj, 0, 1), OSZ_OT_OBJ, nullptr),
              OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL));
}

TEST_F(SzCreate, ResolveDistinguishesStaleFromTypeAndState) {
    osz_obj_t *mem = nullptr;
    uint32_t token = 0;

    ASSERT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &mem, &token, "t"), OS_OK);

    // INIT → STATE（资源仍在明确主体手里）
    osz_obj_t *got = nullptr;
    EXPECT_EQ(sz_obj_resolve(token, OSZ_OT_OBJ, &got), OSZ_OBJ_E(OSZ_OBJ_ERR_STATE));

    ASSERT_EQ(sz_obj_publish(token, OSZ_OT_OBJ), OS_OK);

    // 类型不符 → TYPE（句柄还活着，只是不是这个东西）
    EXPECT_EQ(sz_obj_resolve(token, OSZ_OT_SEM, &got), OSZ_OBJ_E(OSZ_OBJ_ERR_TYPE));

    ASSERT_EQ(sz_obj_abort(token, OSZ_OT_OBJ), OSZ_OBJ_E(OSZ_OBJ_ERR_STATE));
}

TEST_F(SzCreate, ResolveOldGenerationIsStale) {
    osz_obj_t *mem = nullptr;
    uint32_t token = 0;

    ASSERT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &mem, &token, "t"), OS_OK);
    ASSERT_EQ(sz_obj_publish(token, OSZ_OT_OBJ), OS_OK);
    ASSERT_EQ(sz_obj_abort(token, OSZ_OT_OBJ), OSZ_OBJ_E(OSZ_OBJ_ERR_STATE));

    // 伪造一个 gen 更大的句柄：槽还是 ALIVE，但代际对不上
    const uint32_t future = OSZ_H_MAKE(OSZ_H_POOL(token), OSZ_H_SLOT(token), 99);
    osz_obj_t *got = nullptr;
    EXPECT_EQ(sz_obj_resolve(future, OSZ_OT_OBJ, &got), OSZ_OBJ_E(OSZ_OBJ_ERR_STALE));
}

// ---------------------------------------------------------------------------
// 元数据自洽：位图与槽表打架必须报 CORRUPT
// ---------------------------------------------------------------------------

TEST_F(SzCreate, BitmapSlotDisagreementIsCorrupt) {
    /*
     * 畸形状态："位图说这个槽空着，槽表却说是 ALIVE"。
     *
     * 这是**危险的那个方向**：分配器会把它当成可用槽发出去，调用方拿到的
     * 是别人正在用的对象 —— 两个 owner 写同一块内存，比直接失败糟得多。
     *
     * 注入点必须在**首空槽**（slot 0）：reserve 是按位图找第一个空位再校验
     * 该槽，不是全表扫描。反方向（位图占用、槽表 FREE）它不会碰到，因为
     * 该槽根本不会被选中 —— 那类不一致要靠诊断遍历（S2.5 的 audit walk）发现，
     * 这里如实区分，不假装 reserve 能兜住所有损坏。
     */
    ASSERT_EQ(sz_obj_test_set_slot(kPoolObj, 0, SZ_ST_ALIVE, OSZ_GEN_FIRST), OS_OK);

    osz_obj_t *mem = nullptr;
    uint32_t token = 0;

    // 位图 0 号位仍是空的，所以 first_free 会选中 slot 0，然后发现矛盾
    EXPECT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &mem, &token, "t"),
              OSZ_OBJ_E(OSZ_OBJ_ERR_CORRUPT));
    EXPECT_EQ(mem, nullptr);
    EXPECT_EQ(token, OSZ_H_NULL);

    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPoolObj, &st), OS_OK);
    EXPECT_EQ(st.used, 0u);      // 报 CORRUPT 不得改账本
}

TEST_F(SzCreate, BitmapLostSlotShowsAsCapacityLoss) {
    /*
     * 反方向的不一致：**位图置位但槽表说 FREE**。
     *
     * 这种损坏在分配路径上**观察不到** —— first_free 会跳过它，reserve 拿到
     * 的是别的槽，一切"正常"。它唯一的症状是"明显还有空槽，却分配不到"。
     *
     * 所以这条用例守的不是"reserve 能报错"（它报不了），而是两件更基本的事：
     *   ① 分配器不会因此发出一个池外槽或踩坏账本；
     *   ② 这个槽确实从可用容量里消失了 —— 症状可诊断，而不是静默。
     *
     * 真正能把这类损坏判成 CORRUPT 的是诊断遍历（audit walk，S2.5）。
     * 这条用例的存在同时是一个提醒：别指望分配路径兜住所有元数据损坏。
     */
    ASSERT_EQ(sz_obj_test_set_bitmap(kPoolObj, 0, true), OS_OK);   // 白占 0 号槽

    osz_obj_t *mem = nullptr;
    uint32_t token = 0;

    // 仍然能分配 —— 拿到的是 1 号槽，不是被白占的 0 号
    ASSERT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &mem, &token, "t"), OS_OK);
    EXPECT_EQ(OSZ_H_SLOT(token), 1u);

    // 把剩下的槽全部占满：只能拿到 kPoolSlots-1 个（0 号被白占）
    int got = 1;
    for (; got < kPoolSlots; ++got) {
        osz_obj_t *m2 = nullptr;
        uint32_t t2 = 0;
        uint32_t rc = sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &m2, &t2, "t");
        if (rc == OSZ_OBJ_E(OSZ_OBJ_ERR_NOMEM)) {
            break;
        }
        ASSERT_EQ(rc, OS_OK) << "第 " << got << " 次";
    }

    // 可用槽数 = 总数 - 1（被白占的那个）
    EXPECT_EQ(got, kPoolSlots - 1);

    // 账本与位图仍然自洽：used 就是真正分配出去的个数
    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPoolObj, &st), OS_OK);
    EXPECT_EQ(st.used, static_cast<uint32_t>(kPoolSlots - 1));
}

TEST_F(SzCreate, ZeroGenSlotIsCorrupt) {
    /*
     * gen=0 在槽表里只可能是损坏（初始化与回绕都跳过 0）。
     * 同样注入在首空槽 slot 0 —— 理由见上一条。
     */
    ASSERT_EQ(sz_obj_test_set_slot(kPoolObj, 0, SZ_ST_FREE, 0), OS_OK);

    osz_obj_t *mem = nullptr;
    uint32_t token = 0;
    EXPECT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &mem, &token, "t"),
              OSZ_OBJ_E(OSZ_OBJ_ERR_CORRUPT));
}

// ---------------------------------------------------------------------------
// 跨池隔离：一个池的状态机不得影响另一个池
// ---------------------------------------------------------------------------

TEST_F(SzCreate, PoolsAreIndependent) {
    osz_obj_t *a = nullptr;
    uint32_t ta = 0;
    ASSERT_EQ(sz_obj_reserve(kPoolObj, OSZ_OT_OBJ, 1, 1, 0, &a, &ta, "t"), OS_OK);

    osz_obj_t *b = nullptr;
    uint32_t tb = 0;
    ASSERT_EQ(sz_obj_reserve(kPoolSem, OSZ_OT_SEM, 1, 1, 0, &b, &tb, "t"), OS_OK);

    EXPECT_EQ(OSZ_H_POOL(ta), static_cast<uint32_t>(kPoolObj));
    EXPECT_EQ(OSZ_H_POOL(tb), static_cast<uint32_t>(kPoolSem));

    // 两个池各自的第一个槽，都是首代
    EXPECT_EQ(OSZ_H_GEN(ta), OSZ_GEN_FIRST);
    EXPECT_EQ(OSZ_H_GEN(tb), OSZ_GEN_FIRST);

    // 拿 OBJ 池的句柄去 SEM 池解析必须不成立（跨池句柄不能互相顶替）
    osz_obj_t *got = nullptr;
    ASSERT_EQ(sz_obj_publish(ta, OSZ_OT_OBJ), OS_OK);
    ASSERT_EQ(sz_obj_publish(tb, OSZ_OT_SEM), OS_OK);

    EXPECT_EQ(sz_obj_resolve(tb, OSZ_OT_OBJ, &got), OSZ_OBJ_E(OSZ_OBJ_ERR_TYPE));
    EXPECT_EQ(sz_obj_resolve(ta, OSZ_OT_SEM, &got), OSZ_OBJ_E(OSZ_OBJ_ERR_TYPE));

    sz_obj_pool_stat_t st{};
    ASSERT_EQ(sz_obj_pool_stat(kPoolObj, &st), OS_OK);
    EXPECT_EQ(st.used, 1u);
    ASSERT_EQ(sz_obj_pool_stat(kPoolSem, &st), OS_OK);
    EXPECT_EQ(st.used, 1u);
}
