#include "err.h"
#include "qualifer.h"

/*
 * 临界区：与 bestfit.c 同一套约定 —— 板上用 arch 的关中断原语，宿主单测
 * （OSZ_TESTING=1，由 test/CMakeLists.txt 注入）退化为空操作。
 *
 * 为什么 err 不能直接用 TASK_INT_LOCK：那个宏在 task.h 里，属于 L2。err 是
 * L1 底座，依赖 L2 会把分层反转 —— 裁剪掉 task 时 err 就编不过了。
 */
#if !defined(OSZ_TESTING)
#include "arch_adapter.h"
#define ERR_INT_LOCK(save)          ARCH_INT_LOCK(save)
#define ERR_INT_UNLOCK(save)        ARCH_INT_UNLOCK(save)
#else
/* 宿主单测是单线程的：临界区退化，被测的状态机语义不受影响 */
#define ERR_INT_LOCK(save)          do { (save) = 0; } while (0)
#define ERR_INT_UNLOCK(save)        do { (void)(save); } while (0)
#endif

/*
 * 固定错误槽 + 上报接口（S1.2 / S1.3）
 *
 * 三条硬约束决定了这里的写法：
 *
 *   1. **可被中断打断**。raise 会从任务和 ISR 两侧进来，而槽是要被更新的共享
 *      状态，所以更新必须在临界区里完成。临界区里只做纯内存写，不调时间、
 *      不调日志、不遍历链 —— 那些都放到锁外，避免把中断关得太久。
 *
 *   2. **首错不丢**。频发错误不能把第一个错误冲掉，因此只写 last，first 与
 *      first_ts 在槽从 EMPTY 迁到 ACTIVE 时写入一次，之后再不改变。
 *
 *   3. **不改变控制流**。raise 返回归一化后的码，调用方照常 return；err 不做
 *      长跳转、不重启、不调用可能失败的协作方。
 */

STATIC osz_err_slot_t g_err_slots[OSZ_ERR_SLOTS];

/* ------------------------------------------------------------------------- */
/* 注入点                                                                     */
/* ------------------------------------------------------------------------- */

/*
 * 这里**刻意不提供兜底定义**（曾经是 weak 版，已改掉）。
 *
 * 原因是一个很隐蔽的链接陷阱：err.c 和 err_port.c 同属 libk_comm.a。若 err.c
 * 自带 weak 定义，链接器把 err.o 拉进来之后，引用立刻被同目标文件里的 weak
 * 符号满足，于是 err_port.o **永远不会被拉进链接** —— 板上 osz_err_cur_owner
 * 静默退回 SYS 槽，所有错误都记在"系统"名下，而且编译、链接全无警告。
 * （实测：改之前 nm 出的是 W osz_err_cur_owner，而不是 err_port.c 的强符号。）
 *
 * 现在 err.c 只声明、不定义，产生真正的未定义引用，链接器必须去归档里找出
 * err_port.o。宿主单测则由 test/unit/.../err/err_host_stub.c 提供等价实现。
 */
extern uint32_t osz_err_now_ms(void);
extern int32_t  osz_err_cur_owner(void);

/* ------------------------------------------------------------------------- */
/* 内部                                                                       */
/* ------------------------------------------------------------------------- */

STATIC BOOL inner_owner_valid(int32_t owner)
{
    return (BOOL)((owner >= 0) && (owner < OSZ_ERR_SLOTS));
}

/*
 * 把 owner 归一化成一个可写的槽下标。
 *
 * OSZ_ERR_CURRENT 表示"报错者自己"：由注入点给出真实身份，取不到就归 SYS。
 * 其余非法值（负数、越界）也归 SYS —— err 的职责是留证据，不是校验调用者；
 * 直接丢弃会让"有人用错接口"这件事变得不可见。
 */
STATIC int32_t inner_resolve_owner(int32_t owner)
{
    if (owner == OSZ_ERR_CURRENT) {
        owner = osz_err_cur_owner();
    }
    if (!inner_owner_valid(owner)) {
        return OSZ_ERR_SYS;
    }
    return owner;
}

/*
 * 写路径（raise/clear）用上面的宽松归一化：err 的职责是留证据，调用者传了
 * 越界 owner 就归 SYS，别让"接口用错"这件事本身消失。
 *
 * 读路径（osz_err_slot）必须**严格**：越界就是越界，返回 NULL。写路径的容错
 * 不能被读路径继承，否则 osz_err_slot(OSZ_ERR_SLOTS + 1) 会静默返回 SYS 槽，
 * 调用者读到的是一份完全不相干的现场 —— 比拿不到更糟。
 */
STATIC BOOL inner_owner_strict(int32_t owner)
{
    if (owner == OSZ_ERR_CURRENT) {
        owner = osz_err_cur_owner();
    }
    return inner_owner_valid(owner);
}

/* 非法码归一化：ss==0 或 code==0 都变成 ERR/INVALID，保留"报了坏码"这一事实 */
STATIC uint32_t inner_normalize(uint32_t err)
{
    if (!osz_e_is_valid(err)) {
        return OSZ_E(OSZ_SS_ERR, OSZ_ERR_INVALID);
    }
    return err;
}

/* ------------------------------------------------------------------------- */
/* 对外                                                                       */
/* ------------------------------------------------------------------------- */

void osz_err_clear(int32_t owner)
{
    int32_t idx = inner_resolve_owner(owner);
    uint32_t intsave = 0;

    ERR_INT_LOCK(intsave);
    g_err_slots[idx].first_err = 0u;
    g_err_slots[idx].last_err  = 0u;
    g_err_slots[idx].count     = 0u;
    g_err_slots[idx].first_ts  = 0u;
    ERR_INT_UNLOCK(intsave);
}

void osz_err_clear_all(void)
{
    uint32_t intsave = 0;

    ERR_INT_LOCK(intsave);
    for (int32_t i = 0; i < OSZ_ERR_SLOTS; ++i) {
        g_err_slots[i].first_err = 0u;
        g_err_slots[i].last_err  = 0u;
        g_err_slots[i].count     = 0u;
        g_err_slots[i].first_ts  = 0u;
    }
    ERR_INT_UNLOCK(intsave);
}

uint32_t osz_err_raise(int32_t owner, uint32_t err)
{
    const uint32_t code = inner_normalize(err);
    const int32_t  idx  = inner_resolve_owner(owner);
    uint32_t intsave = 0;
    BOOL     first   = FALSE;

    /*
     * 时间戳在**锁外**取：取时间要走 timer 驱动，不同平台代价差别很大，
     * 放进临界区会把关中断时间拉长到不可控。代价是极少数情况下时间戳会
     * 比错误"晚一点点"，但只影响 first_ts 的精度，不影响首错本身。
     */
    const uint32_t now = osz_err_now_ms();

    ERR_INT_LOCK(intsave);
    osz_err_slot_t *slot = &g_err_slots[idx];

    if (slot->count == 0u) {
        /* EMPTY -> ACTIVE：这一代的首错，一次写入，之后不再改 */
        slot->first_err = code;
        slot->first_ts  = now;
        slot->count     = 1u;
        first           = TRUE;
    } else if (slot->count != UINT32_MAX) {
        /* ACTIVE：只更新 last，保留 first/first_ts */
        slot->count++;
    }
    /* SATURATED（count == UINT32_MAX）：继续 raise 只更新 last，计数不再增长 */

    slot->last_err = code;
    ERR_INT_UNLOCK(intsave);

    (void)first;
    return code;
}

const osz_err_slot_t *osz_err_slot(int32_t owner)
{
    /* 严格校验：越界一律 NULL，绝不回落到 SYS 槽（见 inner_owner_strict） */
    if (!inner_owner_strict(owner)) {
        return NULL;
    }
    return &g_err_slots[inner_resolve_owner(owner)];
}

BOOL osz_err_slot_is_empty(const osz_err_slot_t *slot)
{
    return (BOOL)((slot == NULL) || (slot->count == 0u));
}
