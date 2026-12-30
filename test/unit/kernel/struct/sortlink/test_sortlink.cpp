// Unit tests for OSZ's sorted doubly-linked list (`sortlink`).
//
// The OSZ sortlink keeps entries in *ascending absolute timeout order*,
// but each entry stores its *delta* from the previous entry's fire time
// (the head sentinel holds the special "infinity" timeout). This is the
// classic O(1)-per-tick software-timer representation.
//
// Insertion semantics (verified by these tests):
//   - Walking the dlist runs from head.next through to head again.
//     In OSZ's dlink, that path corresponds to earliest-fire-first.
//   - Inserting in *descending* timeout order (largest timeout inserted
//     first) yields a list where each entry's stored delta equals the
//     gap from the previous entry, and the order is exactly the desired
//     fire order: smallest timeout first.
//   - The implementation REJECTS a zero timeout (`SORTLINK_TIMEOUT_INVALID`).
//   - `sortlink_delete` adds the deleted entry's delta back to the next
//     entry (so a "gap" closes up).

#include <gtest/gtest.h>

#include <utility>
#include <vector>

extern "C" {
#include "sortlink.h"
#include "dlink.h"
#include "inner_sortlink_err.h"
}

namespace {

// Walk the dlist from head.next, copying each SORT_LINK pointer into out[].
// Returns the number of entries collected.
static int collect(const SORT_LINK &head, SORT_LINK *out[], int max) {
    int n = 0;
    DLINK_NODE *iter = nullptr;
    DLINK_FOREACH(iter, &PSORTLINK_LIST(&head)) {
        if (n >= max) break;
        out[n++] = STRUCT_ENTRY(SORT_LINK, list, iter);
    }
    return n;
}

TEST(SortLink, InitSetsInfinityTimeoutOnHead) {
    SORT_LINK head{};
    sortlink_init(&head);
    EXPECT_EQ(PSORTLINK_TIMEOUT(&head), 0xFFFFFFFFu);
    EXPECT_EQ(DLINK_EMPTY(&PSORTLINK_LIST(&head)), 1);
}

TEST(SortLink, InsertSingleEntry) {
    SORT_LINK head{};
    sortlink_init(&head);

    // NOTE: do NOT call sortlink_init on `a` — init overwrites the
    // timeout with SORTLINK_MAX_TIMEOUT. The OSZ sortlink only requires
    // the head to be initialized; leaf entries just need their timeout
    // and an empty dlist (which default-construction gives us).
    SORT_LINK a{};
    PSORTLINK_TIMEOUT(&a) = 7;

    EXPECT_EQ(sortlink_insert(&head, &a), OS_OK);

    SORT_LINK *items[4] = {nullptr, nullptr, nullptr, nullptr};
    int n = collect(head, items, 4);
    ASSERT_EQ(n, 1);
    EXPECT_EQ(items[0], &a);
    EXPECT_EQ(PSORTLINK_TIMEOUT(items[0]), 7u);
}

TEST(SortLink, InsertDescendingTimeoutPreservesDeltas) {
    // Inserting larger timeouts first lets each new entry land at the
    // front of the iteration, with its stored timeout equal to the gap
    // from the next entry's fire time.
    SORT_LINK head{};
    sortlink_init(&head);

    SORT_LINK a{}, b{}, c{};
    PSORTLINK_TIMEOUT(&a) = 1;
    PSORTLINK_TIMEOUT(&b) = 3;
    PSORTLINK_TIMEOUT(&c) = 5;

    ASSERT_EQ(sortlink_insert(&head, &c), OS_OK);  // 5
    ASSERT_EQ(sortlink_insert(&head, &b), OS_OK);  // 3
    ASSERT_EQ(sortlink_insert(&head, &a), OS_OK);  // 1

    SORT_LINK *items[4] = {nullptr};
    int n = collect(head, items, 4);
    ASSERT_EQ(n, 3);

    // Fire order = a (1), b (3), c (5).
    EXPECT_EQ(items[0], &a);
    EXPECT_EQ(items[1], &b);
    EXPECT_EQ(items[2], &c);

    // Deltas: a fires 1 tick from now, b fires 2 ticks after a,
    // c fires 2 ticks after b. Cumulative: 1, 3, 5.
    EXPECT_EQ(PSORTLINK_TIMEOUT(items[0]), 1u);
    EXPECT_EQ(PSORTLINK_TIMEOUT(items[1]), 2u);
    EXPECT_EQ(PSORTLINK_TIMEOUT(items[2]), 2u);
}

TEST(SortLink, InsertAscendingTimeoutProducesUnusualDeltas) {
    // Document the actual behaviour: inserting smaller timeouts first
    // walks to the end of the dlist and accumulates deltas along the
    // way, but the LIST ends up in ascending absolute-timeout order
    // (a first, c last). This is the same layout you'd get from
    // descending inserts; the difference is just which deltas each
    // entry winds up storing.
    SORT_LINK head{};
    sortlink_init(&head);

    SORT_LINK a{}, b{}, c{};
    PSORTLINK_TIMEOUT(&a) = 1;
    PSORTLINK_TIMEOUT(&b) = 3;
    PSORTLINK_TIMEOUT(&c) = 5;

    ASSERT_EQ(sortlink_insert(&head, &a), OS_OK);  // 1
    ASSERT_EQ(sortlink_insert(&head, &b), OS_OK);  // 3
    ASSERT_EQ(sortlink_insert(&head, &c), OS_OK);  // 5

    SORT_LINK *items[4] = {nullptr};
    int n = collect(head, items, 4);
    ASSERT_EQ(n, 3);

    // Entries are sorted by absolute timeout ascending.
    EXPECT_EQ(items[0], &a);
    EXPECT_EQ(items[1], &b);
    EXPECT_EQ(items[2], &c);

    // Stored deltas (each is the gap from the previous entry's fire
    // time):
    //   a: stored timeout unchanged = 1.
    //   b: subtractions along the walk -> 3 - a.delta(1) = 2.
    //   c: subtractions along the walk -> 5 - a.delta(1) - b.delta(2) = 2.
    EXPECT_EQ(PSORTLINK_TIMEOUT(items[0]), 1u);
    EXPECT_EQ(PSORTLINK_TIMEOUT(items[1]), 2u);
    EXPECT_EQ(PSORTLINK_TIMEOUT(items[2]), 2u);
}

TEST(SortLink, RejectsZeroTimeout) {
    SORT_LINK head{};
    sortlink_init(&head);

    SORT_LINK a{};
    PSORTLINK_TIMEOUT(&a) = 0;

    EXPECT_EQ(sortlink_insert(&head, &a), SORTLINK_TIMEOUT_INVALID);
    EXPECT_EQ(DLINK_EMPTY(&PSORTLINK_LIST(&head)), 1);
}

TEST(SortLink, DeleteMiddleClosesGap) {
    SORT_LINK head{};
    sortlink_init(&head);

    SORT_LINK a{}, b{}, c{};
    PSORTLINK_TIMEOUT(&a) = 1;
    PSORTLINK_TIMEOUT(&b) = 3;
    PSORTLINK_TIMEOUT(&c) = 5;

    sortlink_insert(&head, &c);  // 5
    sortlink_insert(&head, &b);  // 3
    sortlink_insert(&head, &a);  // 1

    // Layout: head -> a(1) -> b(2) -> c(2) -> head.
    ASSERT_EQ(PSORTLINK_TIMEOUT(&b), 2u);

    EXPECT_EQ(sortlink_delete(&head, &b), OS_OK);

    SORT_LINK *items[4] = {nullptr};
    int n = collect(head, items, 4);
    ASSERT_EQ(n, 2);
    EXPECT_EQ(items[0], &a);
    EXPECT_EQ(items[1], &c);

    // a's delta is unchanged.
    EXPECT_EQ(PSORTLINK_TIMEOUT(items[0]), 1u);
    // c absorbs b's old delta: was 2, plus b's 2 -> 4.
    EXPECT_EQ(PSORTLINK_TIMEOUT(items[1]), 4u);
}

TEST(SortLink, DeleteHeadEntry) {
    SORT_LINK head{};
    sortlink_init(&head);

    SORT_LINK a{}, b{}, c{};
    PSORTLINK_TIMEOUT(&a) = 1;
    PSORTLINK_TIMEOUT(&b) = 3;
    PSORTLINK_TIMEOUT(&c) = 5;

    sortlink_insert(&head, &c);
    sortlink_insert(&head, &b);
    sortlink_insert(&head, &a);

    // Delete a (the entry that fires first).
    // sortlink_delete absorbs the deleted entry's delta into its
    // successor. Before delete: a.delta=1, b.delta=2, c.delta=2.
    // After: b.delta becomes 1 + 2 = 3, c.delta stays 2.
    EXPECT_EQ(sortlink_delete(&head, &a), OS_OK);

    SORT_LINK *items[4] = {nullptr};
    int n = collect(head, items, 4);
    ASSERT_EQ(n, 2);
    EXPECT_EQ(items[0], &b);
    EXPECT_EQ(items[1], &c);
    EXPECT_EQ(PSORTLINK_TIMEOUT(items[0]), 3u);
    EXPECT_EQ(PSORTLINK_TIMEOUT(items[1]), 2u);
}

TEST(SortLink, DeleteTailEntry) {
    SORT_LINK head{};
    sortlink_init(&head);

    SORT_LINK a{}, b{}, c{};
    PSORTLINK_TIMEOUT(&a) = 1;
    PSORTLINK_TIMEOUT(&b) = 3;
    PSORTLINK_TIMEOUT(&c) = 5;

    sortlink_insert(&head, &c);
    sortlink_insert(&head, &b);
    sortlink_insert(&head, &a);

    // Delete c (the entry that fires last).
    EXPECT_EQ(sortlink_delete(&head, &c), OS_OK);

    SORT_LINK *items[4] = {nullptr};
    int n = collect(head, items, 4);
    ASSERT_EQ(n, 2);
    EXPECT_EQ(items[0], &a);
    EXPECT_EQ(items[1], &b);
    // No successor exists, so nothing needs to absorb c's delta.
    EXPECT_EQ(PSORTLINK_TIMEOUT(items[0]), 1u);
    EXPECT_EQ(PSORTLINK_TIMEOUT(items[1]), 2u);

    // The head sentinel must stay at "infinity". Deleting the tail makes
    // the successor the sentinel; folding c's delta (2) into it would wrap
    // 0xFFFFFFFF + 2 -> 1 and make the sentinel look like a due entry.
    EXPECT_EQ(PSORTLINK_TIMEOUT(&head), 0xFFFFFFFFu);
}

// Deleting the *only* entry leaves an empty list whose head sentinel is
// still "infinity". This is the exact shape the kernel hits on every
// timeout wakeup: one sleeper, woken up, list becomes empty.
TEST(SortLink, DeleteLastEntryKeepsHeadInfinity) {
    SORT_LINK head{};
    sortlink_init(&head);

    SORT_LINK only{};
    PSORTLINK_TIMEOUT(&only) = 1;  // e.g. osz_msleep(1)
    sortlink_insert(&head, &only);

    EXPECT_EQ(sortlink_delete(&head, &only), OS_OK);

    EXPECT_EQ(DLINK_EMPTY(&PSORTLINK_LIST(&head)), 1);
    // 0xFFFFFFFF + 1 wraps to 0 -> the tick handler would treat the
    // sentinel as a due task and spin forever holding the interrupt lock.
    EXPECT_EQ(PSORTLINK_TIMEOUT(&head), 0xFFFFFFFFu);
}

// ---------------------------------------------------------------------------
// 欠账用例（S0.3）：极端插入 / 删除重插的属性检查
//
// 背景：特性进展与开发计划 §S0.3 记了一条「sortlink 极端插入」，但一直没有
// 用例说清「极端」的具体形态。这里用确定性伪随机序列把三条不变量钉住：
//   1. 任意「插入 → 删除 → 再插入」序列之后，遍历出的**绝对触发时刻**必须
//      严格非降（delta 累加出来的时刻就是真实到期时刻）；
//   2. 遍历出的 (节点, 绝对时刻) 多重集必须与独立模型完全一致（不丢不重不错位）；
//   3. 遍历必须在有限步内结束（不发生成环）。
// 刻意包含大量重复 timeout 与「删中间再插同值」—— 最容易暴露
// `iter == head` 被误判成「插到头」以及删除时 delta 折叠错误的形态。
// ---------------------------------------------------------------------------

namespace {

struct SortLinkModel {
    // 独立于实现的参考模型：按绝对时刻升序维护 (节点, 绝对时刻)
    std::vector<std::pair<SORT_LINK *, unsigned>> items;

    void insert(SORT_LINK *p, unsigned abs) {
        size_t pos = items.size();
        for (size_t k = 0; k < items.size(); ++k) {
            if (abs < items[k].second) { pos = k; break; }
        }
        items.insert(items.begin() + static_cast<long>(pos), {p, abs});
    }

    bool erase(SORT_LINK *p) {
        for (size_t k = 0; k < items.size(); ++k) {
            if (items[k].first == p) {
                items.erase(items.begin() + static_cast<long>(k));
                return true;
            }
        }
        return false;
    }
};

// 遍历实际链表、累加 delta 得到绝对时刻，与模型逐项比对
static ::testing::AssertionResult matches_model(const SORT_LINK &head,
                                               const SortLinkModel &m) {
    SORT_LINK *items[16] = {nullptr};
    const int n = collect(head, items, 16);
    if (static_cast<size_t>(n) != m.items.size()) {
        return ::testing::AssertionFailure()
               << "条目数不一致: 实际 " << n << " 期望 " << m.items.size();
    }
    unsigned acc = 0;
    for (int i = 0; i < n; ++i) {
        acc += PSORTLINK_TIMEOUT(items[i]);
        const auto idx = static_cast<size_t>(i);
        if (items[i] != m.items[idx].first) {
            return ::testing::AssertionFailure() << "第 " << i << " 项节点不一致";
        }
        if (acc != m.items[idx].second) {
            return ::testing::AssertionFailure()
                   << "第 " << i << " 项绝对时刻不一致: 实际 " << acc
                   << " 期望 " << m.items[idx].second;
        }
    }
    return ::testing::AssertionSuccess();
}

}  // namespace

TEST(SortLink, RandomInsertDeleteResortProperty) {
    unsigned seed = 0x9E3779B9u;
    SORT_LINK pool[8]{};

    for (int trial = 0; trial < 200; ++trial) {
        SORT_LINK head{};
        sortlink_init(&head);
        SortLinkModel m;
        bool live[8] = {false};

        for (int op = 0; op < 32; ++op) {
            seed = seed * 1103515245u + 12345u;
            const int idx = static_cast<int>((seed >> 16) % 8);
            const unsigned kind = (seed >> 8) % 3;

            if ((kind == 2) && !m.items.empty()) {
                const size_t k = (seed >> 4) % m.items.size();
                SORT_LINK *victim = m.items[k].first;
                ASSERT_EQ(sortlink_delete(&head, victim), OS_OK);
                for (int q = 0; q < 8; ++q) {
                    if (&pool[q] == victim) { live[q] = false; }
                }
                ASSERT_TRUE(m.erase(victim));
            } else if (!live[idx]) {
                unsigned to;
                if (kind == 0) {
                    to = 1 + (seed >> 12) % 3;      // 大量重复小值
                } else if (kind == 1) {
                    to = 1 + (seed >> 12) % 200;    // 大范围
                } else {
                    to = 1;                          // 恒为 1：最压 delta 连续折叠
                }
                PSORTLINK_TIMEOUT(&pool[idx]) = to;
                ASSERT_EQ(sortlink_insert(&head, &pool[idx]), OS_OK);
                live[idx] = true;
                m.insert(&pool[idx], to);
            }

            SCOPED_TRACE(::testing::Message() << "trial=" << trial << " op=" << op);
            ASSERT_TRUE(matches_model(head, m));
        }
    }
}

}  // namespace