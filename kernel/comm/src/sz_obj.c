#include "sz_obj.h"
#include "qualifer.h"

/*
 * 对象底座实现（S2.3）：三段创建事务 + 解析
 *
 * 三条硬约束决定了这里的写法（《对象管理模块详细设计》§7.1~§7.3）：
 *
 *   1. **INIT 不可见**。reserve 之后槽是 INIT、位图占用、used++，但普通
 *      resolve 一律拒绝。半初始化对象被别处看见，是"对象模型存在但没人遵守"
 *      这类事故的起点：载荷还没初始化完，别人已经能拿到指针并读字段。
 *
 *   2. **publish 是唯一发布点**。提交前可 abort，提交后只能走子类销毁。
 *      把发布点做成单点，才能保证"任何可见对象都是完整的"这一性质可证明，
 *      而不是靠每个创建者各自的自觉。
 *
 *   3. **失败零副作用**。除 NOMEM 的饱和计数外，任何失败分支都不改账本 ——
 *      否则一次参数错误就能把 used 弄偏，而 used 偏了以后所有容量判断都不可信。
 *
 * 锁：L1 不能用 task.h 的 TASK_INT_LOCK（那是 L2，会让 L1 被拉到 L2 之上，
 * 裁剪掉 task 时 err/object 就编不过）。与 err.c/bestfit.c 同一套约定：
 * 板上用 arch 的关中断原语，宿主单测退化为空操作。
 */
#if !defined(OSZ_TESTING)
#include "arch_adapter.h"
#define SZ_INT_LOCK(save)           ARCH_INT_LOCK(save)
#define SZ_INT_UNLOCK(save)         ARCH_INT_UNLOCK(save)
#else
/* 宿主单测是单线程的：临界区退化，被测的状态机语义不受影响 */
#define SZ_INT_LOCK(save)           do { (save) = 0; } while (0)
#define SZ_INT_UNLOCK(save)         do { (void)(save); } while (0)
#endif

sz_pool_t g_pools[OSZ_POOL_NR];

/*
 * 每池一张 256 bit 位图。位为 1 表示该物理槽**不可分配**——覆盖
 * INIT/ALIVE/DEGRADED/QUAR；FREE/DEAD 位为 0。
 *
 * 为什么不把它放进 sz_pool_t：描述符要守 16 B 预算，位图是 32 B/池。
 * 而且位图与槽表是两个独立数组，正好可以让"两边打架"变成可检测状态
 * （见 reserve 里的 CORRUPT 分支）—— 合成一个结构体反而会掩盖这类损坏。
 */
STATIC uint32_t g_bitmaps[OSZ_POOL_NR][SZ_BITMAP_WORDS];

/*
 * 隔离区（debug 专用，§7.5）。每池一条 FIFO 环，深度 OSZ_QUAR_DEPTH。
 *
 * 记录只存"时间 + (新 gen, 槽号)"，不存对象指针、也不存载荷 ——
 * 它的用途是"证明这个槽刚被释放过"，不是保留对象现场。
 *
 * 为什么是 FIFO 而不是 LIFO：最新退休的那个恰恰是"最可能有悬垂指针
 * 在外面"的，LIFO 会让它第一个被复用，证据窗口就白开了。
 */
#if OSZ_CFG_MEM_DEBUG
typedef struct __sz_quar_t {
    uint32_t ts;        /* retire 时刻（模 2^32 ms），仅诊断 */
    uint32_t gen_slot;  /* [31:12] gen(20) | [11:0] slot */
} sz_quar_t;

#define SZ_Q_MAKE(gen, slot)    ((((uint32_t)(gen) & 0xFFFFFu) << 12) | \
                                 ((uint32_t)(slot) & 0xFFFu))
#define SZ_Q_GEN(q)             (((uint32_t)(q) >> 12) & 0xFFFFFu)
#define SZ_Q_SLOT(q)            ((uint32_t)(q) & 0xFFFu)

STATIC sz_quar_t g_quar[OSZ_POOL_NR][OSZ_QUAR_DEPTH];
STATIC uint8_t   g_qh[OSZ_POOL_NR];        /* head：最老一条 */
STATIC uint8_t   g_qn[OSZ_POOL_NR];        /* 当前条数 */
#endif

/*
 * 槽里需要毒化/清零的控制区长度（§5.4）。
 *
 * 只处理对象头之后的控制区，**绝不**碰任务栈：retire 在关中断里跑，
 * 清 8 KB 栈会把中断关成毫秒级；而且栈的残留本来就该由任务自己负责。
 */
STATIC uint32_t inner_control_bytes(const sz_pool_t *p)
{
    if (p->slot_size <= sizeof(osz_obj_t)) {
        return 0;
    }
    /* 尾 4 B 是守卫，不动 */
    uint32_t n = (uint32_t)p->slot_size - (uint32_t)sizeof(osz_obj_t);
    return (n > 4u) ? (n - 4u) : 0u;
}

STATIC void inner_poison_control(osz_obj_t *mem, const sz_pool_t *p)
{
    uint32_t n = inner_control_bytes(p);
    uint8_t *p_start = (uint8_t *)mem + sizeof(osz_obj_t);

    for (uint32_t i = 0; i < n; ++i) {
        p_start[i] = 0xCDu;     /* 与堆的 0xCD 一致：一眼能认出"这是被毒化的旧槽" */
    }
}

/* ------------------------------------------------------------------------- */
/* 位图                                                                       */
/* ------------------------------------------------------------------------- */

BOOL sz_bitmap_test(uint8_t pool_id, uint32_t slot)
{
    if ((pool_id >= OSZ_POOL_NR) || (slot >= 256u)) {
        return FALSE;
    }
    return (BOOL)((g_bitmaps[pool_id][slot >> 5] >> (slot & 31u)) & 1u);
}

STATIC void inner_bitmap_set(uint8_t pool_id, uint32_t slot, BOOL on)
{
    uint32_t *w = &g_bitmaps[pool_id][slot >> 5];
    uint32_t bit = 1u << (slot & 31u);

    if (on) {
        *w |= bit;
    } else {
        *w &= ~bit;
    }
}

/*
 * 找第一个空位。返回 OSZ_SLOT_SENTINEL 表示"整池满"。
 *
 * 为什么扫位图而不是维护一个"下一个空位"游标：游标与位图是两份状态，
 * 任何一条路径漏更新就会永久错位，而且错位后表现为"明明有槽却分配不到"，
 * 极难定位。扫 8 个 u32 是常数时间，代价比一致性风险低得多。
 *
 * 关键：只扫到该池的 slot_cnt 为止。越过 slot_cnt 的位当作已占用 ——
 * 这样"位图里 slot_cnt 之外的位被误置"不会让分配器发出池外槽。
 */
uint32_t sz_bitmap_first_free(uint8_t pool_id)
{
    if (pool_id >= OSZ_POOL_NR) {
        return OSZ_SLOT_SENTINEL;
    }
    const sz_pool_t *p = &g_pools[pool_id];
    /* slot_cnt 是 uint8_t，天然 <= 255，不需要再夹一次上限；
     * 真正要防的是"位图里 slot_cnt 之外的位被误置"，靠 limit 就不会发出池外槽。 */
    uint32_t limit = p->slot_cnt;

    for (uint32_t slot = 0; slot < limit; ++slot) {
        if (!sz_bitmap_test(pool_id, slot)) {
            return slot;
        }
    }
    return OSZ_SLOT_SENTINEL;
}

/* ------------------------------------------------------------------------- */
/* 初始化                                                                     */
/* ------------------------------------------------------------------------- */

uint32_t sz_obj_module_init(void)
{
    for (uint32_t i = 0; i < OSZ_POOL_NR; ++i) {
        g_pools[i].base        = NULL;
        g_pools[i].slots       = NULL;
        g_pools[i].slot_size   = 0;
        g_pools[i].slot_cnt    = 0;
        g_pools[i].id          = (uint8_t)i;
        g_pools[i].type        = OSZ_OT_FREE;
        g_pools[i].used        = 0;
        g_pools[i].hwm         = 0;
        g_pools[i].exhaust_cnt = 0;
        for (uint32_t w = 0; w < SZ_BITMAP_WORDS; ++w) {
            g_bitmaps[i][w] = 0;
        }
#if OSZ_CFG_MEM_DEBUG
        g_qh[i] = 0;
        g_qn[i] = 0;
#endif
    }
    return OS_OK;
}

/*
 * 槽表注册：这里同时完成"初始状态"的写入。
 *
 * gen 显式写 1 而不是依赖 .bss 清零 —— 只清 .bss 得到的 gen=0 是**非法值**，
 * 而它又恰好长得像"空槽"，会让所有"gen 对不上就拒绝"的检查在首轮就失效。
 */
uint32_t sz_obj_pool_register(uint8_t pool_id, void *base, uint32_t slot_size,
                              uint32_t slot_cnt, uint8_t type)
{
    if (pool_id >= OSZ_POOL_NR) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }
    if ((base == NULL) || (slot_cnt == 0) || (slot_cnt > 255u)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }
    if (slot_size < sizeof(osz_obj_t)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }
    if ((type == OSZ_OT_FREE) || (type > OSZ_OT_HEAP)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }
    /* 4 B 对齐：句柄只在 4 B 对齐的槽上成立，错位会让地址算术出错 */
    if (((uintptr_t)base & 0x3u) != 0u) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }

    sz_slot_t *slots = (sz_slot_t *)(void *)((uint8_t *)base +
                                             (uintptr_t)slot_size * slot_cnt);

    g_pools[pool_id].base        = base;
    g_pools[pool_id].slots       = slots;
    g_pools[pool_id].slot_size   = (uint16_t)slot_size;
    g_pools[pool_id].slot_cnt    = (uint8_t)slot_cnt;
    g_pools[pool_id].id          = pool_id;
    g_pools[pool_id].type        = type;
    g_pools[pool_id].used        = 0;
    g_pools[pool_id].hwm         = 0;
    g_pools[pool_id].exhaust_cnt = 0;

    for (uint32_t i = 0; i < slot_cnt; ++i) {
        slots[i].gen_st   = SZ_GEN_ST(SZ_ST_FREE, type, OSZ_GEN_FIRST);
        slots[i].owner    = 0;
        slots[i].caller   = 0;
        slots[i].alloc_ts = 0;
#if OSZ_CFG_MEM_DEBUG
        slots[i].site = NULL;
#endif
    }
    for (uint32_t w = 0; w < SZ_BITMAP_WORDS; ++w) {
        g_bitmaps[pool_id][w] = 0;
    }
    return OS_OK;
}

/* ------------------------------------------------------------------------- */
/* 解析                                                                       */
/* ------------------------------------------------------------------------- */

/*
 * 顺序是刻意的（§7.3）：**先验数值域，再取描述符，再验槽号**。
 *
 * 反过来写（先 g_pools[pid]，再判 pid）就意味着一个 pool=15 的伪造句柄
 * 会先做一次数组访问 —— 池数组是 16 项，15 还在界内，看不出问题；
 * 但同样的写法一旦照搬到"数组比编码空间窄"的地方就是越界读。
 * 把顺序固定下来，比"这次恰好没越界"重要。
 */
STATIC uint32_t inner_resolve_common(uint32_t h, uint8_t expected_type,
                                     uint32_t want_state,
                                     sz_pool_t **out_pool, sz_slot_t **out_slot,
                                     osz_obj_t **out_mem)
{
    if (out_pool != NULL) { *out_pool = NULL; }
    if (out_slot != NULL) { *out_slot = NULL; }
    if (out_mem != NULL)  { *out_mem  = NULL; }

    /* ① 空句柄 / gen=0：都在数组访问之前拒掉 */
    if ((h == OSZ_H_NULL) || (OSZ_H_GEN(h) == 0u)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }

    const uint32_t pid = OSZ_H_POOL(h);
    const uint32_t sid = OSZ_H_SLOT(h);

    if (pid >= OSZ_POOL_NR) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }

    /* ② 能力不存在：池号合法但该池被裁剪/未初始化 */
    sz_pool_t *p = &g_pools[pid];
    if ((p->slot_cnt == 0u) || (p->slots == NULL) || (p->base == NULL)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_NOSYS);
    }
    if (p->id != (uint8_t)pid) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_CORRUPT);
    }

    /* ③ 槽越界 */
    if (sid >= p->slot_cnt) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }

    sz_slot_t *sl = &p->slots[sid];
    const uint32_t word = sl->gen_st;      /* 一次加载：state/type/gen 同一快照 */
    const uint32_t state = SZ_STATE(word);

    /* ④ 代际：FREE/DEAD/QUAR 与旧 gen 都归 STALE —— "曾经或将来可能是对象，
     *    但不是这一代"。这与 STATE（半成品/已冻结）的调用方动作不同。 */
    if ((state == SZ_ST_FREE) || (state == SZ_ST_DEAD) || (state == SZ_ST_QUAR)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_STALE);
    }
    if (SZ_GEN(word) != OSZ_H_GEN(h)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_STALE);
    }
    if (SZ_GEN(word) == 0u) {
        /* 走到这里说明槽表 gen=0，是损坏而非过期 */
        return OSZ_OBJ_E(OSZ_OBJ_ERR_CORRUPT);
    }

    /* ⑤ 状态 */
    if (state != want_state) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_STATE);
    }

    /* ⑥ 类型：句柄声明的类型、池声明的类型、槽记录的类型三者必须一致 */
    if ((SZ_TYPE(word) != expected_type) || (p->type != expected_type)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_TYPE);
    }

    /* ⑦ 对象头镜像：槽表是权威账本，对象头是可交叉校验的镜像。
     *    不一致一律 CORRUPT —— 不能"挑一个看起来合理的继续运行"。 */
    osz_obj_t *mem = (osz_obj_t *)(void *)((uint8_t *)p->base +
                                           (uintptr_t)pid * 0u +   /* 保持写法对称 */
                                           (uintptr_t)sid * p->slot_size);
    if ((mem->type != expected_type) ||
        (mem->state != (uint8_t)want_state) ||
        (mem->owner != sl->owner)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_CORRUPT);
    }

    if (out_pool != NULL) { *out_pool = p; }
    if (out_slot != NULL) { *out_slot = sl; }
    if (out_mem != NULL)  { *out_mem  = mem; }
    return OS_OK;
}

uint32_t sz_obj_resolve_locked(uint32_t token, uint8_t expected_type, osz_obj_t **mem)
{
    if (mem == NULL) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }
    *mem = NULL;
    return inner_resolve_common(token, expected_type, SZ_ST_ALIVE, NULL, NULL, mem);
}

uint32_t sz_obj_resolve(uint32_t token, uint8_t expected_type, osz_obj_t **mem)
{
    uint32_t intsave = 0;
    uint32_t ret;

    if (mem == NULL) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }
    *mem = NULL;    /* 先清零：失败时调用方拿到的绝不能是旧值 */

    SZ_INT_LOCK(intsave);
    ret = inner_resolve_common(token, expected_type, SZ_ST_ALIVE, NULL, NULL, mem);
    SZ_INT_UNLOCK(intsave);
    return ret;
}

/* ------------------------------------------------------------------------- */
/* reserve                                                                    */
/* ------------------------------------------------------------------------- */

uint32_t sz_obj_reserve(uint8_t pool_id, uint8_t type, uint16_t owner,
                        uint16_t caller, uint32_t now_ms,
                        osz_obj_t **mem, uint32_t *token, const char *site)
{
    (void)site;     /* 仅 debug 构建记录（见下） */

    if ((mem == NULL) || (token == NULL)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }
    /*
     * 先清零出参，再做其余校验。顺序很关键：调用方在失败后通常会检查
     * `if (*mem != NULL)` 来认为自己拿到了对象；留旧值就是在制造悬垂。
     */
    *mem = NULL;
    *token = OSZ_H_NULL;

    if (pool_id >= OSZ_POOL_NR) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }
    if ((type == OSZ_OT_FREE) || (type > OSZ_OT_HEAP)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }

    uint32_t intsave = 0;
    uint32_t ret = OS_OK;

    SZ_INT_LOCK(intsave);

    sz_pool_t *p = &g_pools[pool_id];
    if ((p->slot_cnt == 0u) || (p->slots == NULL) || (p->base == NULL)) {
        ret = OSZ_OBJ_E(OSZ_OBJ_ERR_NOSYS);
        goto out;
    }
    if ((p->id != pool_id) || (p->type != type)) {
        /* 池声明与实际不符：这是配置/内存损坏，不是调用参数问题。
         * 注意这里归 CORRUPT 而不是 INVAL —— 前者要求"停下来查"，
         * 后者会被当成"改改调用参数就好"。 */
        ret = OSZ_OBJ_E(OSZ_OBJ_ERR_CORRUPT);
        goto out;
    }
    /*
     * 再次核验描述符：注册时验过，但池描述符可能在运行期被越界写改掉。
     * slot_cnt 是 uint8_t，上限天然 255，所以这里只需验 slot_size 与 type/id
     * 的一致性 —— 写一条恒为假的比较只会带来 -Wtype-limits 噪声。
     */
    if (p->slot_size < sizeof(osz_obj_t)) {
        ret = OSZ_OBJ_E(OSZ_OBJ_ERR_CORRUPT);
        goto out;
    }

    /*
     * 每次**合法 create attempt** 在取位图前至多放行一条最老隔离项（§7.5）。
     *
     * "合法 attempt" 指已经通过池/类型校验、真的要开始分配的那一次 ——
     * 所以这条调用放在描述符校验之后、first_free 之前。
     *
     * 为什么必须这样做：debug 下 QUAR 占着物理槽，若回收只在"成功分配之后"
     * 推进，池被隔离项占满时会永远拿不到空槽 → 永久 NOMEM 自锁。
     * 放在分配之前，即使 this attempt 最终失败，回收也已经推进了一步。
     *
     * 隔离项损坏时返回 CORRUPT 并放弃本次分配：宁可这次分配不到，
     * 也不能在账本已经不可信的情况下继续发槽。
     */
    {
        uint32_t qrc = sz_obj_quar_expire_locked((uint8_t)pool_id);
        if (qrc != OS_OK) {
            ret = qrc;
            goto out;
        }
    }

    const uint32_t sid = sz_bitmap_first_free(pool_id);
    if (sid == OSZ_SLOT_SENTINEL) {
        /* 只有容量不足才动饱和计数；饱和到 255 后保持，不回绕 ——
         * 回绕会让"这个池到底卡过多少次"变成一个无意义的数。 */
        if (p->exhaust_cnt < 255u) {
            p->exhaust_cnt++;
        }
        ret = OSZ_OBJ_E(OSZ_OBJ_ERR_NOMEM);
        goto out;
    }

    sz_slot_t *sl = &p->slots[sid];
    const uint32_t word = sl->gen_st;
    const uint32_t st = SZ_STATE(word);
    const uint32_t gen = SZ_GEN(word);

    /*
     * 槽表必须同意"这个槽可分配"。
     *
     * 为什么这里**不**再查一次位图：sid 是 sz_bitmap_first_free() 返回的，
     * 按定义该位上就是 0。再查一遍 `sz_bitmap_test(sid)` 恒为假 —— 实测过：
     * 把这行删掉，全部用例照样绿，说明它从来没起作用。留一段恒不成立的
     * 检查比没有更糟：它让人以为"位图与槽表的矛盾在这里被兜住了"，而真正
     * 能兜住它的地方（诊断遍历 audit walk）就没人去做。
     *
     * 反方向的矛盾 —— 位图置位但槽表说 FREE —— 在分配路径上**观察不到**，
     * 因为那个槽根本不会被选中；它只会表现为"有槽却分配不到"，
     * 必须靠 audit walk 报 CORRUPT。这条边界写在这里，免得下次有人
     * 又加一行恒为真的检查来自我安慰。
     *
     * 真正需要在这里判的是槽表自身：位图丢了这个槽（说明它可以被分配），
     * 那槽表必须是 FREE 或 DEAD。
     */
    if ((st != SZ_ST_FREE) && (st != SZ_ST_DEAD)) {
        ret = OSZ_OBJ_E(OSZ_OBJ_ERR_CORRUPT);
        goto out;
    }
    if (gen == 0u) {
        ret = OSZ_OBJ_E(OSZ_OBJ_ERR_CORRUPT);
        goto out;
    }

    osz_obj_t *m = (osz_obj_t *)(void *)((uint8_t *)p->base +
                                         (uintptr_t)sid * p->slot_size);

    /* 对象头先写 INIT，控制区按池定界填毒。栈不在 O(1) 路径上 */
    inner_poison_control(m, p);
    m->type     = type;
    m->state    = SZ_ST_INIT;
    m->owner    = owner;
    m->reserved = 0;

    sl->owner    = owner;
    sl->caller   = caller;
    sl->alloc_ts = now_ms;
#if OSZ_CFG_MEM_DEBUG
    sl->site = site;
#endif
    /* gen 沿用，不在 reserve 自增 —— 自增是 retire 的事，两者分开才能保证
     * "同一代内 reserve/abort 可以反复，只有真正销毁才推进代际" */
    sl->gen_st = SZ_GEN_ST(SZ_ST_INIT, type, gen);

    inner_bitmap_set(pool_id, sid, TRUE);
    p->used++;
    if (p->used > p->hwm) {
        p->hwm = p->used;
    }

    *mem   = m;
    *token = OSZ_H_MAKE(pool_id, sid, gen);

out:
    SZ_INT_UNLOCK(intsave);
    if (ret != OS_OK) {
        *mem = NULL;
        *token = OSZ_H_NULL;
    }
    return ret;
}

/* ------------------------------------------------------------------------- */
/* publish / abort                                                            */
/* ------------------------------------------------------------------------- */

uint32_t sz_obj_publish_locked(uint32_t token, uint8_t expected_type)
{
    sz_pool_t *p = NULL;
    sz_slot_t *sl = NULL;
    osz_obj_t *m = NULL;
    uint32_t ret;

    ret = inner_resolve_common(token, expected_type, SZ_ST_INIT, &p, &sl, &m);
    if (ret != OS_OK) {
        return ret;
    }

    /*
     * 提交点：先写对象头（镜像），再写槽表（权威）。
     *
     * 顺序不能反。反过来的话，两个观察者可能分别看到"槽表 ALIVE、对象头还
     * INIT"，而 CORRUPT 检查会把这个瞬态判成损坏 —— 一个自己制造出来的
     * 假警报，比不检查更糟。写对象头在前，则任何时刻"槽表 ALIVE"都蕴含
     * "对象头已 ALIVE"。
     */
    m->state = SZ_ST_ALIVE;
    sl->gen_st = SZ_GEN_ST(SZ_ST_ALIVE, expected_type, SZ_GEN(sl->gen_st));
    return OS_OK;
}

uint32_t sz_obj_publish(uint32_t token, uint8_t expected_type)
{
    uint32_t intsave = 0;
    uint32_t ret;

    SZ_INT_LOCK(intsave);
    ret = sz_obj_publish_locked(token, expected_type);
    SZ_INT_UNLOCK(intsave);
    return ret;
}

uint32_t sz_obj_abort(uint32_t token, uint8_t expected_type)
{
    uint32_t intsave = 0;
    uint32_t ret;

    SZ_INT_LOCK(intsave);

    sz_pool_t *p = NULL;
    sz_slot_t *sl = NULL;
    osz_obj_t *m = NULL;

    /*
     * 只接受 INIT。ALIVE 已发布 → STATE（必须走子类销毁）；
     * FREE/DEAD → STALE（重复 abort）。
     *
     * 这两条分开报，是因为调用方动作不同：STATE 说明"你的状态机走错了"，
     * STALE 说明"这个句柄已经处理过"。
     */
    ret = inner_resolve_common(token, expected_type, SZ_ST_INIT, &p, &sl, &m);
    if (ret != OS_OK) {
        SZ_INT_UNLOCK(intsave);
        return ret;
    }

    const uint32_t gen = SZ_GEN(sl->gen_st);

    /*
     * gen 不变、不进隔离区、used 恰好回退。
     *
     * 首代 abort 回到 FREE（从未发布过，物理槽从未产出过对象），
     * 之后的代际 abort 回到 DEAD（保留"用过又还回来"这个历史）。
     * 两者的区别在诊断上有意义，在分配上等价。
     */
    m->state = SZ_ST_DEAD;
    inner_poison_control(m, p);
    sl->gen_st = SZ_GEN_ST((gen == OSZ_GEN_FIRST) ? SZ_ST_FREE : SZ_ST_DEAD,
                           expected_type, gen);
    inner_bitmap_set(p->id, OSZ_H_SLOT(token), FALSE);
    if (p->used > 0u) {
        p->used--;
    }

    SZ_INT_UNLOCK(intsave);
    return OS_OK;
}

/* ------------------------------------------------------------------------- */
/* 诊断                                                                       */
/* ------------------------------------------------------------------------- */

/* ------------------------------------------------------------------------- */
/* 隔离区与销毁事务（S2.4 / S2.5，§7.4 ~ §7.5）                               */
/* ------------------------------------------------------------------------- */

#if OSZ_CFG_MEM_DEBUG
STATIC void inner_quar_push_locked(uint8_t pool_id, uint32_t slot,
                                   uint32_t new_gen, uint32_t now_ms)
{
    const uint8_t tail = (uint8_t)((g_qh[pool_id] + g_qn[pool_id]) % OSZ_QUAR_DEPTH);

    g_quar[pool_id][tail].ts       = now_ms;
    g_quar[pool_id][tail].gen_slot = SZ_Q_MAKE(new_gen, slot);
    g_qn[pool_id]++;
}
#endif

/*
 * 放行最老一条隔离项：QUAR → DEAD，位图清零，证据（gen/type/owner）保留。
 *
 * 关键失败模式：如果记录的 gen/slot 与槽表当前状态对不上，说明槽表被别的
 * 路径改过（越界写、或有人手工碰了），此时**绝不**清位图 —— 清掉等于替
 * 别人释放了槽，会把"一个正在用的槽"变成"可分配"，制造第二个 owner。
 * 返回 CORRUPT 让上层停下来查。
 */
uint32_t sz_obj_quar_expire_locked(uint8_t pool_id)
{
#if OSZ_CFG_MEM_DEBUG
    if (pool_id >= OSZ_POOL_NR) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }
    if (g_qn[pool_id] == 0u) {
        return OS_OK;
    }

    sz_quar_t *q = &g_quar[pool_id][g_qh[pool_id]];
    const uint32_t slot = SZ_Q_SLOT(q->gen_slot);
    const uint32_t gen  = SZ_Q_GEN(q->gen_slot);
    sz_pool_t *p = &g_pools[pool_id];

    if ((p->slots == NULL) || (slot >= p->slot_cnt)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_CORRUPT);
    }

    sz_slot_t *sl = &p->slots[slot];
    const uint32_t word = sl->gen_st;

    if ((SZ_STATE(word) != SZ_ST_QUAR) || (SZ_GEN(word) != gen)) {
        /* 错代 —— 不清位图，交给调用方报 CORRUPT */
        return OSZ_OBJ_E(OSZ_OBJ_ERR_CORRUPT);
    }

    osz_obj_t *m = (osz_obj_t *)(void *)((uint8_t *)p->base +
                                         (uintptr_t)slot * p->slot_size);
    inner_poison_control(m, p);
    /* 保留 gen/type/owner 作为证据：诊断仍能回答"这个槽上一次是谁用的、哪一代" */
    sl->gen_st = SZ_GEN_ST(SZ_ST_DEAD, SZ_TYPE(word), gen);
    inner_bitmap_set(pool_id, slot, FALSE);

    g_qh[pool_id] = (uint8_t)((g_qh[pool_id] + 1u) % OSZ_QUAR_DEPTH);
    g_qn[pool_id]--;
    return OS_OK;
#else
    (void)pool_id;
    return OS_OK;       /* release 无隔离区 */
#endif
}

uint32_t sz_obj_retire_locked(uint32_t token, uint8_t expected_type)
{
    if ((token == OSZ_H_NULL) || (OSZ_H_GEN(token) == 0u)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }
    const uint32_t pid = OSZ_H_POOL(token);
    const uint32_t sid = OSZ_H_SLOT(token);

    if (pid >= OSZ_POOL_NR) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }

    sz_pool_t *p = &g_pools[pid];
    if ((p->slot_cnt == 0u) || (p->slots == NULL) || (p->base == NULL)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_NOSYS);
    }
    if (sid >= p->slot_cnt) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }

    sz_slot_t *sl = &p->slots[sid];
    const uint32_t word  = sl->gen_st;
    const uint32_t state = SZ_STATE(word);

    /* FREE/DEAD/QUAR 或旧代：都是"不是这一代"，统一 STALE。
     * 重复 retire 走到这里 —— 于是天然不会二次 used-- 或二次入队。 */
    if ((state == SZ_ST_FREE) || (state == SZ_ST_DEAD) || (state == SZ_ST_QUAR)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_STALE);
    }
    if (SZ_GEN(word) != OSZ_H_GEN(token)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_STALE);
    }
    /* INIT 只能 abort：retire 一个从未发布的槽会白白消耗一代身份 */
    if (state == SZ_ST_INIT) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_STATE);
    }
    if ((state != SZ_ST_ALIVE) && (state != SZ_ST_DEGRADED)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_STATE);
    }
    if ((SZ_TYPE(word) != expected_type) || (p->type != expected_type)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_TYPE);
    }

    osz_obj_t *m = (osz_obj_t *)(void *)((uint8_t *)p->base +
                                         (uintptr_t)sid * p->slot_size);

    /* 对象头镜像必须与槽表一致；不对就是被越界写过，停下来查 */
    if ((m->type != expected_type) ||
        ((m->state != SZ_ST_ALIVE) && (m->state != SZ_ST_DEGRADED)) ||
        (m->owner != sl->owner)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_CORRUPT);
    }

#if OSZ_CFG_MEM_DEBUG
    /*
     * 队满先放行最老一条。
     *
     * 顺序刻意放在"写对象头 DEAD"之前：如果预检失败（隔离项与槽表对不上），
     * 本次 retire 必须**完全不动**目标对象 —— 否则会出现"对象已 DEAD 但
     * 新 gen 还没写、隔离项也没推进"的半死状态，比不做还糟。
     */
    if (g_qn[pid] >= OSZ_QUAR_DEPTH) {
        uint32_t rc = sz_obj_quar_expire_locked(pid);
        if (rc != OS_OK) {
            return rc;      /* 目标对象、gen、used 全保持原状 */
        }
    }
#endif

    const uint32_t new_gen = sz_gen_next(SZ_GEN(word));

    /* 提交点：对象头先 DEAD（镜像），再写槽表（权威）。顺序理由同 publish。 */
    m->state = SZ_ST_DEAD;
    inner_poison_control(m, p);

#if OSZ_CFG_MEM_DEBUG
    sl->gen_st = SZ_GEN_ST(SZ_ST_QUAR, expected_type, new_gen);
    inner_quar_push_locked(pid, sid, new_gen, 0);
    /* QUAR 已逻辑死亡 → 不占 used；但位图保持 1（物理槽仍占用） */
#else
    sl->gen_st = SZ_GEN_ST(SZ_ST_DEAD, expected_type, new_gen);
    inner_bitmap_set(pid, sid, FALSE);
#endif

    if (p->used > 0u) {
        p->used--;
    }
    return OS_OK;
}

uint32_t sz_obj_retire(uint32_t token, uint8_t expected_type)
{
    uint32_t intsave = 0;
    uint32_t ret;

    SZ_INT_LOCK(intsave);
    ret = sz_obj_retire_locked(token, expected_type);
    SZ_INT_UNLOCK(intsave);
    return ret;
}

uint32_t sz_obj_degrade(uint32_t token, uint8_t expected_type)
{
    uint32_t intsave = 0;
    uint32_t ret = OS_OK;

    SZ_INT_LOCK(intsave);

    sz_pool_t *p = NULL;
    sz_slot_t *sl = NULL;
    osz_obj_t *m = NULL;

    /* 只接受 ALIVE → DEGRADED。本版没有恢复入口。 */
    ret = inner_resolve_common(token, expected_type, SZ_ST_ALIVE, &p, &sl, &m);
    if (ret != OS_OK) {
        SZ_INT_UNLOCK(intsave);
        return ret;
    }

    /* 对象头先写，槽表后写：与 publish 同一理由 */
    m->state = SZ_ST_DEGRADED;
    sl->gen_st = SZ_GEN_ST(SZ_ST_DEGRADED, expected_type, SZ_GEN(sl->gen_st));
    /* used 不变：DEGRADED 是"还在但已冻结"，资源没释放 */

    SZ_INT_UNLOCK(intsave);
    return OS_OK;
}

uint32_t sz_obj_pool_stat(uint8_t pool_id, sz_obj_pool_stat_t *out)
{
    if (out == NULL) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }
    out->slot_cnt    = 0;
    out->used        = 0;
    out->hwm         = 0;
    out->exhaust_cnt = 0;
    out->quar_cnt    = 0;

    if (pool_id >= OSZ_POOL_NR) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }

    uint32_t intsave = 0;
    SZ_INT_LOCK(intsave);
    const sz_pool_t *p = &g_pools[pool_id];
    out->slot_cnt    = p->slot_cnt;
    out->used        = p->used;
    out->hwm         = p->hwm;
    out->exhaust_cnt = p->exhaust_cnt;
#if OSZ_CFG_MEM_DEBUG
    out->quar_cnt    = g_qn[pool_id];
#else
    out->quar_cnt    = 0;
#endif
    SZ_INT_UNLOCK(intsave);
    return OS_OK;
}

uint32_t sz_obj_slot_peek(uint8_t pool_id, uint32_t slot, sz_obj_slot_view_t *out)
{
    if (out == NULL) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }
    out->state = out->type = out->gen = 0;
    out->owner = out->caller = out->alloc_ts = 0;
    out->bitmap_used = FALSE;

    if (pool_id >= OSZ_POOL_NR) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }

    uint32_t intsave = 0;
    SZ_INT_LOCK(intsave);

    const sz_pool_t *p = &g_pools[pool_id];
    if ((p->slot_cnt == 0u) || (p->slots == NULL)) {
        SZ_INT_UNLOCK(intsave);
        return OSZ_OBJ_E(OSZ_OBJ_ERR_NOSYS);
    }
    if (slot >= p->slot_cnt) {
        SZ_INT_UNLOCK(intsave);
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }

    const uint32_t word = p->slots[slot].gen_st;
    out->state    = SZ_STATE(word);
    out->type     = SZ_TYPE(word);
    out->gen      = SZ_GEN(word);
    out->owner    = p->slots[slot].owner;
    out->caller   = p->slots[slot].caller;
    out->alloc_ts = p->slots[slot].alloc_ts;
    out->bitmap_used = sz_bitmap_test(pool_id, slot);

    SZ_INT_UNLOCK(intsave);
    return OS_OK;
}

/* ------------------------------------------------------------------------- */
/* 测试注入（仅 OSZ_TESTING）                                                 */
/* ------------------------------------------------------------------------- */

uint32_t sz_obj_test_set_slot(uint8_t pool_id, uint32_t slot, uint32_t state, uint32_t gen)
{
    if (pool_id >= OSZ_POOL_NR) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }
    const sz_pool_t *p = &g_pools[pool_id];
    if ((p->slots == NULL) || (slot >= p->slot_cnt)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }
    g_pools[pool_id].slots[slot].gen_st = SZ_GEN_ST(state, p->type, gen);
    return OS_OK;
}

uint32_t sz_obj_test_set_bitmap(uint8_t pool_id, uint32_t slot, BOOL used)
{
    if ((pool_id >= OSZ_POOL_NR) || (slot >= 256u)) {
        return OSZ_OBJ_E(OSZ_OBJ_ERR_INVAL);
    }
    inner_bitmap_set(pool_id, slot, used);
    return OS_OK;
}
