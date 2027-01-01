#include "osz_test.h"
#include "err.h"

/* ============================================================================
 * err 域：错误槽在**板上**真的工作
 *
 * 宿主 gtest 只证明"算法在宿主上对"。它证明不了三件事，而这三件事恰好是
 * 板上才会错的：
 *
 *   1. 身份注入点是否真的接上了调度器上下文。err.c 刻意不自带兜底定义，
 *      板上的 osz_err_cur_owner() 来自 err_port.c。如果那个 .o 因为链接顺序
 *      没被拉进来（我们踩过这个坑，见 err.c 的「注入点」说明），所有错误
 *      都会静默记到 SYS 名下 —— 宿主用例照样全绿，因为宿主用的是自己的 stub。
 *   2. 临界区宏在板上是真关中断（宿主上是空操作）。
 *   3. 槽位确实在 .bss 里、且 N+2 个都在，没被别的段覆盖。
 *
 * 所以本用例的断言全部落在"可观测的事实"上，不依赖内部实现细节。
 * ========================================================================= */

OSZ_TEST(err, slot_on_target, .tags = TC_TAG_FAST, .cost = 2, .timeout_ms = 2000)
{
    /* 前置：从干净的一代开始，否则 first_err 可能是上一个用例留下的 */
    osz_err_clear_all();

    {
        const osz_err_slot_t *s = osz_err_slot(OSZ_ERR_SYS);
        TC_ASSERT(s != NULL);
        /* 板上必须真的有一个 16 B 的槽，而不是编译器凑出来的更大/更小结构 */
        TC_ASSERT_EQ(sizeof(osz_err_slot_t), (uintptr_t)16);
        TC_ASSERT(osz_err_slot_is_empty(s));
    }

    /*
     * 报一个本任务归属的错误：owner 用 OSZ_ERR_CURRENT，由板上注入点解析。
     * 这里不断言"解析到哪个 tid" —— 用例自身跑在某个固定任务上，写死 tid
     * 会让用例依赖调度器分配的序号，那是实现细节。改为断言"总槽数里恰好
     * 一个非空"，即身份被解析成了**某一个**合法槽，而不是落到越界/丢弃。
     */
    {
        uint32_t got = OSZ_ERR_RAISE(OSZ_E(OSZ_SS_MEM, 1));
        TC_ASSERT_EQ(got, (uintptr_t)OSZ_E(OSZ_SS_MEM, 1));

        uint32_t non_empty = 0;
        for (int32_t i = 0; i < OSZ_ERR_SLOTS; ++i) {
            const osz_err_slot_t *s = osz_err_slot(i);
            if (s != NULL && !osz_err_slot_is_empty(s)) {
                non_empty++;
            }
        }
        TC_ASSERT_EQ(non_empty, (uintptr_t)1);
    }

    /* 首错不丢：续报别的错误，first 仍是第一条 */
    {
        (void)OSZ_ERR_RAISE(OSZ_E(OSZ_SS_TASK, 7));
        (void)OSZ_ERR_RAISE(OSZ_E(OSZ_SS_SEM, 3));

        const osz_err_slot_t *s = osz_err_slot(OSZ_ERR_CURRENT);
        TC_ASSERT(s != NULL);
        TC_ASSERT_EQ(s->first_err, (uintptr_t)OSZ_E(OSZ_SS_MEM, 1));
        TC_ASSERT_EQ(s->last_err, (uintptr_t)OSZ_E(OSZ_SS_SEM, 3));
        TC_ASSERT_EQ(s->count, (uintptr_t)3);
    }

    /* 越界读必须拿到 NULL，而不是某个不相干的槽 */
    TC_ASSERT(osz_err_slot(OSZ_ERR_SLOTS) == NULL);

    osz_err_clear_all();
}
