// S1.1 / S1.2：统一错误码体系
//
// 这两片是纯头文件能力（常量表 + 编解码宏），所以不需要链接任何 .c：
// 只要 include 进 TU 就能验证。
//
// 守的不变量（都来自《错误管理模块详细设计》§2.1）：
//   1. 每个子系统号唯一 —— 撞号会让两个模块的错误码无法区分；
//   2. 子系统号落在 1..255（0 保留给「未知/无错误」）；
//   3. code 落在 1..65535（0 保留给「无错误」，不能作为模块第一个子码）；
//   4. OSZ_E 编解码互逆，且高位/低位不互相污染；
//   5. 既有模块的错误码逐个可解，解码结果回到自己的子系统。

#include <gtest/gtest.h>

#include <set>
#include <string>
#include <vector>

extern "C" {
#include "err.h"
/* B022 防线：这两个模块的错误码头文件用于「同模块内子码不撞号」检查 */
#include "inner_softtimer_err.h"
#include "inner_task_err.h"
}

namespace {

// 所有对外登记的子系统：名字 + 编号，供唯一性与值域检查
struct SubsysEntry {
    const char *name;
    uint32_t    ss;
};

std::vector<SubsysEntry> AllSubsystems() {
    return {
        {"OBJECT",  OSZ_SS_OBJECT},
        {"MEM",     OSZ_SS_MEM},
        {"SEM",     OSZ_SS_SEM},
        {"MTX",     OSZ_SS_MTX},
        {"TASK",    OSZ_SS_TASK},
        {"EVENT",   OSZ_SS_EVENT},
        {"SORTLINK",OSZ_SS_SORTLINK},
        {"PRI_QUEUE", OSZ_SS_PRI_QUEUE},
        {"TIMER",   OSZ_SS_TIMER},
        {"SWT",     OSZ_SS_SWT},
        {"SHELL",   OSZ_SS_SHELL},
        {"DFX",     OSZ_SS_DFX},
        {"ERR",     OSZ_SS_ERR},
        {"STARTUP", OSZ_SS_STARTUP},
        {"HOOK",    OSZ_SS_HOOK},
        {"DRIVER",  OSZ_SS_DRIVER},
    };
}

}  // namespace

// ---------------------------------------------------------------------------
// S1.1 子系统编号表
// ---------------------------------------------------------------------------

TEST(ErrCode, SubsystemIdsAreUnique) {
    std::set<uint32_t> seen;
    for (const auto &e : AllSubsystems()) {
        auto r = seen.insert(e.ss);
        // 撞号的后果：两个模块的错误码数值完全相同，事后无法判断是谁报的
        EXPECT_TRUE(r.second) << "子系统号重复: " << e.name << " = " << e.ss;
    }
}

TEST(ErrCode, SubsystemIdsWithinValidRange) {
    for (const auto &e : AllSubsystems()) {
        // 0 保留：OSZ_E_SS(e)==0 表示「未知来源」，真模块不得占用
        EXPECT_GE(e.ss, 1u) << e.name;
        EXPECT_LE(e.ss, 255u) << e.name;
    }
}

TEST(ErrCode, ErrSubsystemIsSeventeen) {
    // 设计文档 §2.1 明确 ERR=17；这是对账点，不是随便取的
    EXPECT_EQ(OSZ_SS_ERR, 17u);
    EXPECT_EQ(OSZ_SS_STARTUP, 18u);
    EXPECT_EQ(OSZ_SS_HOOK, 19u);
    EXPECT_EQ(OSZ_SS_DRIVER, 20u);
}

TEST(ErrCode, LegacySubsystemsKeepTheirNumbers) {
    // 1~16 的既有编号保持不动（设计文档要求「只追加，不改既有」）
    EXPECT_EQ(OSZ_SS_OBJECT, 1u);
    EXPECT_EQ(OSZ_SS_MEM, 2u);
    EXPECT_EQ(OSZ_SS_SEM, 3u);
    EXPECT_EQ(OSZ_SS_MTX, 4u);
    EXPECT_EQ(OSZ_SS_TASK, 5u);
    EXPECT_EQ(OSZ_SS_EVENT, 6u);
    EXPECT_EQ(OSZ_SS_TIMER, 9u);
    EXPECT_EQ(OSZ_SS_SWT, 10u);
}

TEST(ErrCode, SortedLinkAndPriQueueNoLongerUseLowBits) {
    // 老约定是 SORTLINK=0x10 / PRI_QUEUE=0x20 / SHELL=0x0，把基址塞在低 16 位，
    // 与 (ss<<16)|code 不兼容：基址会和 code 直接相加，两个字段混成一个。
    // 重编号后它们必须是正常的子系统号。
    EXPECT_GE(OSZ_SS_SORTLINK, 1u);
    EXPECT_GE(OSZ_SS_PRI_QUEUE, 1u);
    EXPECT_GE(OSZ_SS_SHELL, 1u);
    EXPECT_LT(OSZ_SS_SORTLINK, 256u);
    EXPECT_LT(OSZ_SS_PRI_QUEUE, 256u);
    EXPECT_LT(OSZ_SS_SHELL, 256u);
}

TEST(ErrCode, MemAndEventNoLongerCollide) {
    // 这是本轮的直接动机：修复前 MEM_BASE_ERR == EVENT_BASE_ERR == 0x00020000，
    // 于是 MEM_NODE_CORRUPTED_ERR 与 EVENT_READ_NOT_EVENTS_TYPE_ERR 是同一个数
    // 0x00020004。两个模块之间无法区分，事后归因直接失效。
    EXPECT_NE(OSZ_SS_MEM, OSZ_SS_EVENT);

    const uint32_t mem_corrupted   = OSZ_E(OSZ_SS_MEM, 4);
    const uint32_t evt_not_events  = OSZ_E(OSZ_SS_EVENT, 4);
    EXPECT_NE(mem_corrupted, evt_not_events)
        << "MEM 的 code 4 与 EVENT 的 code 4 仍然撞号";
}

// ---------------------------------------------------------------------------
// S1.2 编解码
// ---------------------------------------------------------------------------

TEST(ErrCode, EncodeDecodeRoundTrip) {
    for (uint32_t ss = 1; ss <= 255; ss += 7) {
        for (uint32_t code = 1; code <= 0xFFFF; code = code * 3 + 1) {
            const uint32_t e = OSZ_E(ss, code);
            EXPECT_EQ(OSZ_E_SS(e), ss);
            EXPECT_EQ(OSZ_E_CODE(e), code);
        }
    }
}

TEST(ErrCode, EncodeDoesNotLeakBetweenFields) {
    // 低 16 位塞满时不得污染 ss；ss 塞满时不得污染 code
    const uint32_t max_code = OSZ_E(OSZ_SS_MEM, 0xFFFF);
    EXPECT_EQ(OSZ_E_SS(max_code), OSZ_SS_MEM);
    EXPECT_EQ(OSZ_E_CODE(max_code), 0xFFFFu);

    const uint32_t max_ss = OSZ_E(0xFF, 1);
    EXPECT_EQ(OSZ_E_SS(max_ss), 0xFFu);
    EXPECT_EQ(OSZ_E_CODE(max_ss), 1u);
}

TEST(ErrCode, EncodeMasksOutOfRangeInput) {
    // ss 超出 8 bit、code 超出 16 bit 时应当被截断到字段宽度，而不是溢出到邻居字段
    const uint32_t e = OSZ_E(0x1FF, 0x1FFFF);
    EXPECT_EQ(OSZ_E_SS(e), 0xFFu);
    EXPECT_EQ(OSZ_E_CODE(e), 0xFFFFu);
}

TEST(ErrCode, ZeroMeansNoError) {
    // 0 是「无错误」的哨兵，必须不被当作任何合法错误码
    EXPECT_EQ(OSZ_E(0, 0), 0u);
    EXPECT_FALSE(osz_e_is_valid(0));

    // code==0 保留给「无错误」，不能作为模块第一个子码
    EXPECT_FALSE(osz_e_is_valid(OSZ_E(OSZ_SS_MEM, 0)));
    // ss==0 表示未知来源，也不是合法可报告错误
    EXPECT_FALSE(osz_e_is_valid(OSZ_E(0, 5)));
    // 两者都非零才是合法错误
    EXPECT_TRUE(osz_e_is_valid(OSZ_E(OSZ_SS_MEM, 1)));
}

TEST(ErrCode, AllKnownCodesAreValidAndDecodable) {
    // 把各模块真实使用的错误码过一遍：既要合法，也要能解回自己的子系统
    struct Sample {
        uint32_t code;
        uint32_t ss;
    };
    const std::vector<Sample> samples = {
        {OSZ_E(OSZ_SS_MEM,     1), OSZ_SS_MEM},
        {OSZ_E(OSZ_SS_MEM,     4), OSZ_SS_MEM},
        {OSZ_E(OSZ_SS_SEM,     3), OSZ_SS_SEM},
        {OSZ_E(OSZ_SS_MTX,     5), OSZ_SS_MTX},
        {OSZ_E(OSZ_SS_TASK,    7), OSZ_SS_TASK},
        {OSZ_E(OSZ_SS_EVENT,   4), OSZ_SS_EVENT},
        {OSZ_E(OSZ_SS_OBJECT,  5), OSZ_SS_OBJECT},
        {OSZ_E(OSZ_SS_SHELL,   1), OSZ_SS_SHELL},
    };
    for (const auto &s : samples) {
        EXPECT_TRUE(osz_e_is_valid(s.code));
        EXPECT_EQ(OSZ_E_SS(s.code), s.ss);
        EXPECT_NE(OSZ_E_CODE(s.code), 0u);
    }
}

// ---------------------------------------------------------------------------
// B022 的可执行防线：同模块内子码不得撞号
//
// 只写在文档里的规则迟早会失效。跨模块撞号已由子系统编号表解决，但模块**内部**
// 的子码唯一性是另一个独立问题 —— softtimer 就出过两个 0x6。
// ---------------------------------------------------------------------------

namespace {

struct CodeEntry {
    const char *name;
    uint32_t    value;
};

// 逐模块登记（新增错误码时只需追加到对应列表）
std::vector<CodeEntry> SofttimerCodes() {
    return {
        {"CHECK_FUNC_ERR",          SOFTTIMER_CHECK_FUNC_ERR},
        {"CHECK_NAME_ERR",          SOFTTIMER_CHECK_NAME_ERR},
        {"CHECK_TIMEOUT_ERR",       SOFTTIMER_CHECK_TIMEOUT_ERR},
        {"CHECK_TIMER_ATTR_ERR",    SOFTTIMER_CHECK_TIMER_ATTR_ERR},
        {"CHECK_TIMER_INVALID_ERR", SOFTTIMER_CHECK_TIMER_INVALID_ERR},
        {"CHECK_PARAMS_NULL_ERR",   SOFTTIMER_CHECK_PARAMS_NULL_ERR},
        {"DEL_SWT_NOT_USED_ERR",    SOFTTIMER_DEL_SWT_NOT_USED_ERR},
        {"SWT_ID_OVER_ERR",         SOFTTIMER_SWT_ID_OVER_ERR},
    };
}

std::vector<CodeEntry> TaskCodes() {
    return {
        {"CREATE_CHECK_NAME_ERR",         TASK_CREATE_CHECK_NAME_ERR},
        {"CREATE_CHECK_STACK_AGLIGN_ERR", TASK_CREATE_CHECK_STACK_AGLIGN_ERR},
        {"CREATE_CHECK_STACK_SIZE_ERR",   TASK_CREATE_CHECK_STACK_SIZE_ERR},
        {"INIT_TASK_MAX_NUM_INVALID_ERR", TASK_INIT_TASK_MAX_NUM_INVALID_ERR},
        {"CREATE_TASK_OVER_LIMIT_ERR",    TASK_CREATE_TASK_OVER_LIMIT_ERR},
        {"CREATE_CHECK_STACK_BASE_ERR",   TASK_CREATE_CHECK_STACK_BASE_ERR},
        {"CREATE_CHECK_TASK_ENTRY_ERR",   TASK_CREATE_CHECK_TASK_ENTRY_ERR},
        {"NO_WAIT_ERR",                   TASK_NO_WAIT_ERR},
        {"WAIT_TIMEOUT_ERR",              TASK_WAIT_TIMEOUT_ERR},
        {"WAIT_WAKE_UP_ERR",              TASK_WAIT_WAKE_UP_ERR},
        {"WAKE_TASK_ID_NOT_EXIST",        TASK_WAKE_TASK_ID_NOT_EXIST},
    };
}

void ExpectCodesUnique(const char *module, const std::vector<CodeEntry> &codes) {
    for (size_t i = 0; i < codes.size(); ++i) {
        EXPECT_TRUE(osz_e_is_valid(codes[i].value))
            << module << "." << codes[i].name << " 不是合法错误码";
        for (size_t j = i + 1; j < codes.size(); ++j) {
            EXPECT_NE(codes[i].value, codes[j].value)
                << module << " 内部撞号: " << codes[i].name
                << " == " << codes[j].name << " (0x" << std::hex
                << codes[i].value << ")";
        }
    }
}

}  // namespace

TEST(ErrCode, SofttimerCodesAreUniqueWithinModule) {
    ExpectCodesUnique("softtimer", SofttimerCodes());
}

TEST(ErrCode, TaskCodesAreUniqueWithinModule) {
    ExpectCodesUnique("task", TaskCodes());
}

TEST(ErrCode, EveryCodeBelongsToItsOwnSubsystem) {
    // 子码唯一还不够：还得确认每个码解回来是自己的子系统，
    // 否则"换了基址但忘了改子码引用"这类错误一样会漏过去。
    for (const auto &c : SofttimerCodes()) {
        EXPECT_EQ(OSZ_E_SS(c.value), OSZ_SS_SWT) << c.name;
    }
    for (const auto &c : TaskCodes()) {
        EXPECT_EQ(OSZ_E_SS(c.value), OSZ_SS_TASK) << c.name;
    }
}
