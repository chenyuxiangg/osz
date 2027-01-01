// S1.3：16 B 固定错误槽的状态机
//
// 守的不变量（《错误管理模块详细设计》§2.2）：
//   1. EMPTY 首次 raise 后进入 ACTIVE，first/last 都是那个码，count==1；
//   2. 后续 raise 只改 last 与 count，**first 与 first_ts 永不改变**（首错不丢）；
//   3. count 在 UINT32_MAX 饱和，继续 raise 只更新 last；
//   4. clear 回到 EMPTY，且在 EMPTY 上幂等；
//   5. 槽是 16 B —— 这是能静态分配进 L1 的前提，变了要重新算内存预算；
//   6. 每个执行体的槽互相隔离：一个任务高频报错不得污染另一个任务。

#include <gtest/gtest.h>

extern "C" {
#include "err.h"
#include "ztype.h"
}

namespace {

constexpr uint32_t E_MEM_1  = OSZ_E(OSZ_SS_MEM, 1);
constexpr uint32_t E_MEM_4  = OSZ_E(OSZ_SS_MEM, 4);
constexpr uint32_t E_TASK_7 = OSZ_E(OSZ_SS_TASK, 7);

class ErrSlot : public ::testing::Test {
protected:
    void SetUp() override { osz_err_clear_all(); }
    void TearDown() override { osz_err_clear_all(); }
};

}  // namespace

TEST_F(ErrSlot, SlotIsSixteenBytes) {
    // 16 B 是设计约束：任务槽 = N+2 个，直影响 RAM 预算与裁剪
    EXPECT_EQ(sizeof(osz_err_slot_t), 16u);
}

TEST_F(ErrSlot, StartsEmpty) {
    const osz_err_slot_t *s = osz_err_slot(0);
    ASSERT_NE(s, nullptr);
    EXPECT_TRUE(osz_err_slot_is_empty(s));
    EXPECT_EQ(s->first_err, 0u);
    EXPECT_EQ(s->last_err, 0u);
    EXPECT_EQ(s->count, 0u);
    EXPECT_EQ(s->first_ts, 0u);

    // 未用过的槽也必须是 EMPTY（.bss 清零即可满足，但要有用例钉住）
    EXPECT_TRUE(osz_err_slot_is_empty(osz_err_slot(1)));
}

TEST_F(ErrSlot, FirstRaiseMakesActive) {
    const uint32_t got = osz_err_raise(0, E_MEM_1);
    EXPECT_EQ(got, E_MEM_1) << "raise 必须原样返回合法错误码";

    const osz_err_slot_t *s = osz_err_slot(0);
    ASSERT_NE(s, nullptr);
    EXPECT_FALSE(osz_err_slot_is_empty(s));
    EXPECT_EQ(s->first_err, E_MEM_1);
    EXPECT_EQ(s->last_err, E_MEM_1);
    EXPECT_EQ(s->count, 1u);
}

TEST_F(ErrSlot, RepeatedRaiseKeepsFirstError) {
    // 这是整个模块存在的理由：高频错误不能把首错冲掉
    (void)osz_err_raise(0, E_MEM_1);      // 首错
    (void)osz_err_raise(0, E_MEM_4);
    (void)osz_err_raise(0, E_TASK_7);
    (void)osz_err_raise(0, E_MEM_1);

    const osz_err_slot_t *s = osz_err_slot(0);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->first_err, E_MEM_1) << "首错被后续错误覆盖了";
    EXPECT_EQ(s->last_err, E_MEM_1) << "last 必须是最新一次";
    EXPECT_EQ(s->count, 4u);
}

TEST_F(ErrSlot, FirstTimestampIsNotRewritten) {
    (void)osz_err_raise(0, E_MEM_1);
    const uint32_t ts0 = osz_err_slot(0)->first_ts;

    for (int i = 0; i < 5; ++i) {
        (void)osz_err_raise(0, E_MEM_4);
    }
    EXPECT_EQ(osz_err_slot(0)->first_ts, ts0) << "first_ts 必须锁定首错时刻";
}

TEST_F(ErrSlot, CountSaturatesInsteadOfWrapping) {
    // 回绕会让"报了 4G 次以上"看起来像"只报了 1 次"，排障时是致命的误导
    for (uint32_t i = 0; i < 3; ++i) {
        (void)osz_err_raise(0, E_MEM_1);
    }
    ASSERT_EQ(osz_err_slot(0)->count, 3u);

    // 直接把 count 推到饱和点，避免在用例里真跑 40 亿次
    osz_err_slot_t *w = const_cast<osz_err_slot_t *>(osz_err_slot(0));
    w->count = UINT32_MAX;

    (void)osz_err_raise(0, E_MEM_4);
    EXPECT_EQ(w->count, UINT32_MAX) << "饱和后 count 不得回绕";
    EXPECT_EQ(w->last_err, E_MEM_4) << "饱和后仍须更新 last";
    EXPECT_EQ(w->first_err, E_MEM_1) << "饱和后首错仍不得改变";
}

TEST_F(ErrSlot, ClearReturnsToEmpty) {
    (void)osz_err_raise(0, E_MEM_1);
    (void)osz_err_raise(0, E_MEM_4);
    ASSERT_FALSE(osz_err_slot_is_empty(osz_err_slot(0)));

    osz_err_clear(0);
    const osz_err_slot_t *s = osz_err_slot(0);
    EXPECT_TRUE(osz_err_slot_is_empty(s));
    EXPECT_EQ(s->first_err, 0u);
    EXPECT_EQ(s->last_err, 0u);
    EXPECT_EQ(s->count, 0u);
    EXPECT_EQ(s->first_ts, 0u);

    // 清空后重新报错，应当当作新的一代：first 重新写入
    (void)osz_err_raise(0, E_TASK_7);
    EXPECT_EQ(osz_err_slot(0)->first_err, E_TASK_7);
    EXPECT_EQ(osz_err_slot(0)->count, 1u);
}

TEST_F(ErrSlot, ClearIsIdempotentOnEmpty) {
    for (int i = 0; i < 3; ++i) {
        osz_err_clear(0);
        EXPECT_TRUE(osz_err_slot_is_empty(osz_err_slot(0)));
    }
}

TEST_F(ErrSlot, OwnerSlotsAreIsolated) {
    // 一个任务高频报错，不能污染另一个任务的现场
    for (uint32_t i = 0; i < 10; ++i) {
        (void)osz_err_raise(0, E_MEM_4);
    }
    (void)osz_err_raise(1, E_TASK_7);

    EXPECT_EQ(osz_err_slot(0)->count, 10u);
    EXPECT_EQ(osz_err_slot(0)->first_err, E_MEM_4);

    EXPECT_EQ(osz_err_slot(1)->count, 1u);
    EXPECT_EQ(osz_err_slot(1)->first_err, E_TASK_7);
    EXPECT_EQ(osz_err_slot(1)->last_err, E_TASK_7);
}

TEST_F(ErrSlot, IsrAndSysHaveTheirOwnSlots) {
    // N+2：任务之外，ISR 与 SYS 各占一槽，否则中断里的错误无处可写
    (void)osz_err_raise(OSZ_ERR_SYS, E_MEM_1);
    (void)osz_err_raise(OSZ_ERR_ISR, E_TASK_7);

    EXPECT_EQ(osz_err_slot(OSZ_ERR_SYS)->first_err, E_MEM_1);
    EXPECT_EQ(osz_err_slot(OSZ_ERR_ISR)->first_err, E_TASK_7);
    EXPECT_NE(OSZ_ERR_SYS, OSZ_ERR_ISR);
    EXPECT_LT(OSZ_ERR_ISR, OSZ_ERR_SLOTS);
}

TEST_F(ErrSlot, InvalidCodeIsNormalizedNotDropped) {
    // 报了个非法码，本身就是需要留证据的事件：归一化成 ERR/INVALID。
    // 直接丢弃会让"有人调错了接口"永远不可见。
    const uint32_t got = osz_err_raise(0, 0u);
    EXPECT_EQ(got, OSZ_E(OSZ_SS_ERR, OSZ_ERR_INVALID));
    EXPECT_EQ(OSZ_E_SS(got), OSZ_SS_ERR);
    EXPECT_EQ(osz_err_slot(0)->first_err, got);
    EXPECT_EQ(osz_err_slot(0)->count, 1u);

    // code==0（"无错误"）同样不是合法错误
    const uint32_t got2 = osz_err_raise(1, OSZ_E(OSZ_SS_MEM, 0));
    EXPECT_EQ(OSZ_E_SS(got2), OSZ_SS_ERR);
    EXPECT_EQ(OSZ_E_CODE(got2), OSZ_ERR_INVALID);
}

TEST_F(ErrSlot, BadOwnerFallsBackToSys) {
    // 越界 owner 归 SYS：留证据优先于校验调用者，但绝不能写进别的槽（越界写）
    (void)osz_err_raise(OSZ_ERR_SLOTS + 10, E_MEM_1);
    EXPECT_EQ(osz_err_slot(OSZ_ERR_SYS)->first_err, E_MEM_1);

    (void)osz_err_raise(-9999, E_TASK_7);
    EXPECT_EQ(osz_err_slot(OSZ_ERR_SYS)->last_err, E_TASK_7);

    // 槽 0 未被污染
    EXPECT_TRUE(osz_err_slot_is_empty(osz_err_slot(0)));
}

TEST_F(ErrSlot, SlotAccessIsBoundsChecked) {
    EXPECT_EQ(osz_err_slot(OSZ_ERR_SLOTS), nullptr);
    EXPECT_EQ(osz_err_slot(OSZ_ERR_SLOTS + 100), nullptr);
    EXPECT_TRUE(osz_err_slot_is_empty(nullptr));
}

// ---------------------------------------------------------------------------
// S1.4：注入点（身份 / 时间）
//
// err.c 不提供兜底定义，板上有 err_port.c、宿主有 err_host_stub.c。这里验证
// 注入点确实被用上 —— 否则"每条错误都记在 SYS 名下"这种退化不会有任何报错。
// ---------------------------------------------------------------------------

extern "C" {
void osz_err_test_set_owner(int32_t owner);
void osz_err_test_set_now_ms(uint32_t ms);
}

TEST_F(ErrSlot, CurrentOwnerComesFromInjectionPoint) {
    // OSZ_ERR_CURRENT 必须解析成注入点给的身份，而不是固定归 SYS
    osz_err_test_set_owner(3);
    (void)osz_err_raise(OSZ_ERR_CURRENT, E_MEM_1);

    EXPECT_EQ(osz_err_slot(3)->first_err, E_MEM_1);
    EXPECT_TRUE(osz_err_slot_is_empty(osz_err_slot(OSZ_ERR_SYS)))
        << "有身份时不该再落到 SYS 槽";

    // 换成 ISR 身份，应记在 ISR 槽
    osz_err_test_set_owner(OSZ_ERR_ISR);
    (void)osz_err_raise(OSZ_ERR_CURRENT, E_TASK_7);
    EXPECT_EQ(osz_err_slot(OSZ_ERR_ISR)->first_err, E_TASK_7);

    osz_err_test_set_owner(0);
}

TEST_F(ErrSlot, FirstTimestampIsTheFirstErrorMoment) {
    // 这条只有在时间可注入时才验证得了：旧版兜底恒返回 0，比较两个 0 永远通过
    osz_err_test_set_now_ms(1000);
    (void)osz_err_raise(0, E_MEM_1);
    EXPECT_EQ(osz_err_slot(0)->first_ts, 1000u);

    // 时间推进后继续报错，first_ts 必须还是首错那一刻
    osz_err_test_set_now_ms(5000);
    (void)osz_err_raise(0, E_MEM_4);
    EXPECT_EQ(osz_err_slot(0)->first_ts, 1000u)
        << "续报不能刷新 first_ts";

    // 新的一代（clear 之后）才用新时刻
    osz_err_clear(0);
    osz_err_test_set_now_ms(9000);
    (void)osz_err_raise(0, E_TASK_7);
    EXPECT_EQ(osz_err_slot(0)->first_ts, 9000u);

    osz_err_test_set_now_ms(0);
}
