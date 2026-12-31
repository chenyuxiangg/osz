#ifndef __SZ_OBJ_H__
#define __SZ_OBJ_H__

#include "ztype.h"
#include "menuconfig.h"
/*
 * err.h 只为 OSZ_E / OSZ_SS_OBJECT 两个宏：对象子码要编成
 * OSZ_E(OSZ_SS_OBJECT, xxx)，否则 shell 的 `err` 命令解不出子系统名。
 * err.h 本身只依赖 ztype.h，不引入 L2，分层不受影响。
 */
#include "err.h"

/*
 * 对象底座（S2）：固定池槽 + 20 bit 代际句柄
 * ===========================================
 *
 * 目标：把「对象还在不在、还是不是那一代」变成一个**可以判定**的问题。
 *
 * 现状（S2 之前）的问题不是"没有对象模型"，而是**身份靠裸指针**：IPC 对象
 * 从静态池或堆里拿一块内存，调用方拿着指针到处用；对象删除后再复用同一块
 * 内存，旧指针就静默指向了一个"看起来合法、其实是别人"的对象。任何越界写
 * 或漏摘链都会退化成"数据莫名其妙不对"，而没有一处能回答"这个句柄是不是
 * 已经死了"。
 *
 * 本模块只负责四件事（《对象管理模块详细设计》§1.1）：
 *   1. 身份 —— 句柄编解码、pool/slot/type/gen 校验、槽表权威账本；
 *   2. 创建事务 —— reserve / publish / abort 三段，ALIVE 是**唯一**发布点；
 *   3. 销毁事务 —— 子类先摘链，object 最后 retire（gen++ 与毒化）；
 *   4. 诊断 —— 逐槽复制稳定信息，不加 obj_list。
 *
 * 明确不做：引用计数、垃圾回收、堆合并、调度、跨核同步。
 *
 * 分层约束：本文件属 L1，只依赖 ztype/menuconfig。**不得** include task 或
 * hwi —— 调用者身份与毫秒时间由上层采集后作为**值参数**传进来，否则 L1 会被
 * 拉到 L2 之上，裁剪就断了（与 err 的注入点同一条理由）。
 */

/* ------------------------------------------------------------------------- */
/* 一、布局常量                                                               */
/* ------------------------------------------------------------------------- */

/*
 * 池号用 4 bit，所以数组固定 16 项。裁剪**不得**压缩这个数组：
 * 池号是句柄的对外可观测部分（pool 字段），数组长度一变，所有句柄的解释就变。
 */
#define OSZ_POOL_NR         16u

/*
 * 槽表调试开关（《对象管理模块详细设计》§4.3）。
 *
 * 开：槽记录多一个 site 字段（12 B → 16 B），retire 后对象先进入
 *     **隔离区** QUAR，物理槽保持占用 D 次，留出"释放后裸指针写"的证据窗口。
 * 关：槽记录 12 B，retire 直接 DEAD 并清位图，隔离区 RAM 为 0。
 *
 * 为什么单独一个开关，而不是复用 OSZ_CFG_DEBUG：后者是"有没有调试打印能力"，
 * 与本模块的 RAM 预算完全无关。一个产品可能要在 release 下保留 printf
 * （用于现场日志），但绝不能因此吃掉 107×4 B 槽表 + 858 B 隔离区。
 *
 * 默认 0：release 的容量与 RAM 是验收基准，debug 只用于验证证据窗口。
 */
#ifndef OSZ_CFG_MEM_DEBUG
#define OSZ_CFG_MEM_DEBUG   0
#endif

/*
 * 每池隔离深度 D。debug 专用，release 恒为 0。
 *
 * 只允许 0 或 8：别的值要重新评审 RAM（每池 8 条 × 8 B = 64 B，16 池 1 KB）
 * 与回收进度模型（"每次 create attempt 至多放行一条"是按 D 条队满推的）。
 */
#define OSZ_QUAR_DEPTH      8u

/*
 * 单池最多 255 槽，但槽号只到 254：第 255 位留给位图哨兵。
 *
 * 为什么需要哨兵：位图取槽要能在"整池全占"时停下来。用 0..254 的有效位 +
 * 一位永不复用的哨兵，`first_free` 只要扫到哨兵就知道满了，不必额外维护
 * 计数与位图的一致性 —— 两份状态一旦能各自更新，就一定有一天不一致。
 */
#define OSZ_SLOT_MAX        254u
#define OSZ_SLOT_SENTINEL   255u

/* 对象类型码。只追加，发布后不得重排或复用（会出现在句柄与诊断输出里） */
#define OSZ_OT_FREE         0u   /* 空记录，不能成为已发布对象的类型 */
#define OSZ_OT_OBJ          1u   /* 通用叶子对象 */
#define OSZ_OT_TASK         2u
#define OSZ_OT_SEM          3u
#define OSZ_OT_EVT          4u
#define OSZ_OT_MTX          5u
#define OSZ_OT_SWT          6u
#define OSZ_OT_SLAB         7u
#define OSZ_OT_HEAP         8u   /* 无池无句柄，仅 DFX 分类用 */

/* 槽状态码 */
#define SZ_ST_FREE          0u
#define SZ_ST_INIT          1u
#define SZ_ST_ALIVE         2u
#define SZ_ST_DEGRADED      3u
#define SZ_ST_QUAR          4u
#define SZ_ST_DEAD          5u

/*
 * 跨模块对象身份（S2.6）。
 *
 * IPC / task / softtimer 对外都收发这个类型。它是**唯一**可以长期持有的
 * 对象引用；裸指针只在库内部同一关中断区间里出现。
 */
typedef uint32_t osz_hdl_t;

/* 句柄位段 */
#define OSZ_H_POOL(h)       (((uint32_t)(h) >> 28) & 0xFu)
#define OSZ_H_SLOT(h)       (((uint32_t)(h) >> 20) & 0xFFu)
#define OSZ_H_GEN(h)        ((uint32_t)(h) & 0xFFFFFu)

/*
 * 三个入参都做掩码：调用方传超界值时截断到字段宽度，而不是溢出污染邻居。
 * 这与 OSZ_E 的处理一致 —— 编码器宁可产出"值不对但结构合法"的句柄，
 * 也不要产出"看起来像个别的池的对象"的句柄。
 */
#define OSZ_H_MAKE(p, s, g) ((((uint32_t)(p) & 0xFu)    << 28) | \
                             (((uint32_t)(s) & 0xFFu)   << 20) | \
                             ((uint32_t)(g) & 0xFFFFFu))

#define OSZ_H_NULL          0u

/*
 * 首代 gen = 1，不是 0。这条是整个设计的**根**：
 *
 * 若首代从 0 开始，池 0 槽 0 的合法首代句柄就是 0x00000000 —— 与空句柄
 * OSZ_H_NULL 撞成同一个值。此后所有 `if (h == OSZ_H_NULL)` 的检查都会把
 * "一个真实存在的对象"误判成"没有对象"，而且没有任何编译期警告。
 *
 * 改成 1 之后，空/未初始化/合法首代三者可以无歧义区分。
 */
#define OSZ_GEN_FIRST       1u
#define OSZ_GEN_MAX         0xFFFFFu

/*
 * 代际推进：回绕跳过 0。
 *
 * 0 保留给"从未发布"，若允许回绕到 0，槽位会短暂呈现出"空"的状态，
 * 与"这个槽从来没被用过"无法区分 —— 诊断里会看不出这是一次回绕。
 */
static inline uint32_t sz_gen_next(uint32_t gen)
{
    return (gen == OSZ_GEN_MAX) ? OSZ_GEN_FIRST : (gen + 1u);
}

/* ------------------------------------------------------------------------- */
/* 二、数据结构（§2.1 ~ §2.4）                                                */
/* ------------------------------------------------------------------------- */

/*
 * 对象头，8 B。**必须位于每个子类载荷的偏移 0** ——
 * object 侧拿到的是基类指针，靠这个前缀读 type/state/owner，
 * 然后在同一个临界区里转成子类指针。
 *
 * reserved 的语义按类型分派，object 不解释：
 *   - 非 TASK 且非 SWT：必须为 0；
 *   - TASK：[7:0] base_priority、[15:8] mutex_held，高 16 位为 0；
 *   - SWT：见 softtimer 自己的位域定义。
 */
typedef struct __sz_obj_t {
    uint8_t  type;      /* OSZ_OT_* */
    uint8_t  state;     /* SZ_ST_* 的对象头侧（INIT/ALIVE/DEGRADED/DEAD） */
    uint16_t owner;     /* domain(4) | id(12)，创建后不可转让 */
    uint32_t reserved;  /* 见上，object 不解释 */
} sz_obj_t;

/*
 * 槽记录，release 12 B / debug 16 B。
 *
 * 为什么 state/type/gen 打进同一个 32 bit 字：read 侧必须能**一次加载**
 * 拿到这三个字段的同一份快照。拆成三个字段就有被 ISR 撕开的窗口 ——
 * 读到"旧的 gen + 新的 state"会得出一个从未存在过的状态组合。
 * 因此这里刻意用移位而不是 C 位域（位域的布局是实现定义的，且无法保证
 * 单次加载）。
 */
typedef struct __sz_slot_t {
    uint32_t gen_st;    /* [31:24] state | [23:20] type | [19:0] gen */
    uint16_t owner;     /* 归属者；权限与孤儿判据 */
    uint16_t caller;    /* 实际申请者；可与 owner 不同 */
    uint32_t alloc_ts;  /* reserve 时采集的模 2^32 ms；只作诊断 */
#if OSZ_CFG_MEM_DEBUG
    const char *site;   /* 静态字面量，不拥有不释放 */
#endif
} sz_slot_t;

#define SZ_GEN_ST(st, ty, gen) ((((uint32_t)(st) & 0xFFu) << 24) | \
                                (((uint32_t)(ty) & 0xFu)  << 20) | \
                                ((uint32_t)(gen) & 0xFFFFFu))

#define SZ_STATE(w)         (((uint32_t)(w) >> 24) & 0xFFu)
#define SZ_TYPE(w)          (((uint32_t)(w) >> 20) & 0xFu)
#define SZ_GEN(w)           ((uint32_t)(w) & 0xFFFFFu)

/*
 * 池描述符，16 B。16 个 = 256 B。
 *
 * used 的定义刻意不含 QUAR：QUAR 已逻辑死亡，但仍占物理槽（debug 隔离窗口）。
 * 所以 release 下 bitmap 占用数 == used；debug 下 == used + 隔离项数。
 * 把这两个概念混成一个计数，是"debug 能跑、release 容量对不上"这类问题的
 * 经典来源。
 */
typedef struct __sz_pool_t {
    void       *base;       /* 槽 0；object 位于各槽偏移 0 */
    sz_slot_t  *slots;      /* NULL 表示该池无逐槽账本（裁剪/未初始化） */
    uint16_t    slot_size;  /* 含守卫，4 B 对齐 */
    uint8_t     slot_cnt;   /* 0 = 该池被裁剪；有效池 1..255 */
    uint8_t     id;         /* 等于数组下标与句柄的 pool 字段 */
    uint8_t     type;       /* 池内固定类型 */
    uint8_t     used;       /* INIT+ALIVE+DEGRADED，不含 QUAR */
    uint8_t     hwm;        /* used 历史高水位 */
    uint8_t     exhaust_cnt;/* 饱和计数；到 255 后保持 */
} sz_pool_t;

/* ------------------------------------------------------------------------- */
/* 三、对象错误子码（§10.1）                                                  */
/* ------------------------------------------------------------------------- */

/*
 * 与既有 OBJECT_*_ERR 并存：后者是 S1 之前"池没有释放路径"时代的子码，
 * 语义更粗（一个 ALL_USED 盖住容量、越界、损坏三种情况）。S2 引入的这套
 * 把失败原因拆开 —— 因为调用方的动作完全不同：参数错是改调用，
 * NOMEM 是扩池，STALE 是清句柄，CORRUPT 是停下来查内存。
 *
 * 只追加，不复用。
 */
#define OSZ_OBJ_ERR_INVAL       1u   /* NULL 出参、h=0、gen=0、pool/slot 越界 */
#define OSZ_OBJ_ERR_NOSYS       2u   /* 池被裁剪、slots=NULL、未初始化 */
#define OSZ_OBJ_ERR_NOMEM       3u   /* 请求池无可用槽 */
#define OSZ_OBJ_ERR_STALE       4u   /* 旧 gen、FREE/DEAD/QUAR、重复销毁 */
#define OSZ_OBJ_ERR_TYPE        5u   /* 期望类型不符 */
#define OSZ_OBJ_ERR_STATE       6u   /* INIT/DEGRADED 等状态不可操作 */
#define OSZ_OBJ_ERR_PERM        7u   /* 非 owner */
#define OSZ_OBJ_ERR_CORRUPT     8u   /* 元数据互相矛盾 */
#define OSZ_OBJ_ERR_BUSY        9u   /* 子类仍有等待者/在途回调 */

/* 返回码：OSZ_E(OSZ_SS_OBJECT, 子码) */
#define OSZ_OBJ_E(code)         (OSZ_E(OSZ_SS_OBJECT, (code)))

/* ------------------------------------------------------------------------- */
/* 五、池实例与对外接口（S2.3）                                               */
/* ------------------------------------------------------------------------- */

/*
 * 池描述符数组。16 项固定，按池号索引；未注册的池 slot_cnt==0。
 *
 * 为什么不放进 mem：mem 管堆与物理池，object 管身份账本。两者共用 slot_size
 * 这类物理量，但账本（gen/state/used）只属于 object —— 一份状态一个写者。
 */
extern sz_pool_t g_pools[OSZ_POOL_NR];

/* 池级一致统计（§5.3）。调用方工作区，不常驻全局 */
typedef struct __sz_obj_pool_stat_t {
    uint32_t slot_cnt;
    uint32_t used;
    uint32_t hwm;
    uint32_t exhaust_cnt;
    /*
     * 隔离项数。release 恒 0（隔离区不存在）。
     *
     * 它单独一个字段而不是并进 used，是因为两者语义不同：
     * used 已不含隔离项（QUAR 已逻辑死亡），但物理槽仍被占着。所以恒等式是
     *   release: bitmap_used == used
     *   debug  : bitmap_used == used + quar_cnt
     * 把 QUAR 计进 used 会让"容量还有多少"和"活着几个对象"两个问题都答错。
     */
    uint32_t quar_cnt;
} sz_obj_pool_stat_t;

/* 单槽只读视图（诊断用，带 gen 便于调用方识别"读到之后已变化"） */
typedef struct __sz_obj_slot_view_t {
    uint32_t state;
    uint32_t type;
    uint32_t gen;
    uint32_t owner;
    uint32_t caller;
    uint32_t alloc_ts;
    BOOL     bitmap_used;
} sz_obj_slot_view_t;

/* 全局初始化：把 16 个描述符清成"未注册" */
uint32_t sz_obj_module_init(void);

/*
 * 注册一个池。必须在任何 reserve 之前调用一次。
 *
 * slot_size 是槽的物理跨度（含守卫），base 必须按 4 B 对齐。type 是池内固定
 * 类型 —— 一个池只放一种对象，这消掉了"池内混放导致 resolve 靠猜类型"的问题。
 */
uint32_t sz_obj_pool_register(uint8_t pool_id, void *base, uint32_t slot_size,
                              uint32_t slot_cnt, uint8_t type);

/*
 * 三段创建事务（§5.1）。
 *
 * reserve 与 abort 一定不会把 half-init 对象暴露给普通 resolve；
 * publish 是**唯一**的发布点。caller/now_ms 由上层在锁外采集后传入。
 */
uint32_t sz_obj_reserve(uint8_t pool_id, uint8_t type, uint16_t owner,
                        uint16_t caller, uint32_t now_ms,
                        sz_obj_t **mem, uint32_t *token, const char *site);

uint32_t sz_obj_publish(uint32_t token, uint8_t expected_type);
uint32_t sz_obj_publish_locked(uint32_t token, uint8_t expected_type);
uint32_t sz_obj_abort(uint32_t token, uint8_t expected_type);

/*
 * 解析（§5.2）。只接受 ALIVE，且校验范围、状态、gen、类型和对象头镜像。
 * 返回的裸指针**只在当前临界区内有效** —— 它不是存活租约。
 */
uint32_t sz_obj_resolve(uint32_t token, uint8_t expected_type, sz_obj_t **mem);
uint32_t sz_obj_resolve_locked(uint32_t token, uint8_t expected_type, sz_obj_t **mem);

/*
 * 销毁事务（§7.4）。
 *
 * 调用方**必须**先在自己的临界区里把该对象的全部外部关系（ready/wait/
 * delay/pend 链）摘干净，再调 retire。顺序不能反：
 * 若先 retire 再去摘链，子类已无法通过句柄解析到目标（gen 已变），
 * 而调度器/等待队列仍能从旧节点取到它 —— 那就是 UAF。
 *
 * retire 接受 ALIVE 或 DEGRADED；INIT 只能 abort（否则会白白消耗一代身份）。
 * 重复 retire 返回 STALE，且**不会**二次 used-- 或二次入隔离队。
 */
uint32_t sz_obj_retire(uint32_t token, uint8_t expected_type);
uint32_t sz_obj_retire_locked(uint32_t token, uint8_t expected_type);

/*
 * 降级（§5.2）：ALIVE → DEGRADED。
 *
 * 普通解析从此拒绝，但诊断读得到；对象**仍计 used**、物理槽仍占用。
 * 本版没有"恢复 ALIVE"的入口 —— 未经校验的恢复只会掩盖损坏。
 * 调用前子类应先停止服务或摘除运行关系（object 只改标签，不碰队列）。
 */
uint32_t sz_obj_degrade(uint32_t token, uint8_t expected_type);

/*
 * 隔离区（§7.5，仅 debug 有效）。
 *
 * 队满时 retire 会先尝试放行最老一条；若那条记录的 state/gen 与槽表不符，
 * 判定 CORRUPT 且**不清位图**（清掉等于替别人释放了槽），本次 retire 失败，
 * 目标对象保持原状。
 */
uint32_t sz_obj_quar_expire_locked(uint8_t pool_id);

/* 诊断：池级统计与单槽视图 */
uint32_t sz_obj_pool_stat(uint8_t pool_id, sz_obj_pool_stat_t *out);
uint32_t sz_obj_slot_peek(uint8_t pool_id, uint32_t slot, sz_obj_slot_view_t *out);

/*
 * 测试专用：直接把某个槽摆成指定状态 / 设置位图位。
 *
 * 只在 OSZ_TESTING 构建下存在。用途是构造"位图与槽表打架""gen=0"这类
 * **正常路径永远走不到**的畸形状态 —— 这类分支只能用注入验证，
 * 而它们恰好是最容易被"挑一个看起来合理的继续运行"掩盖的地方。
 */
uint32_t sz_obj_test_set_slot(uint8_t pool_id, uint32_t slot, uint32_t state, uint32_t gen);
uint32_t sz_obj_test_set_bitmap(uint8_t pool_id, uint32_t slot, BOOL used);

/* ------------------------------------------------------------------------- */
/* 六、内部位操作（可被测试直接验证）                                         */
/* ------------------------------------------------------------------------- */

#define SZ_BITMAP_WORDS     8u          /* 256 bit */

/* 在一张 256 bit 位图里找第一个 0 位；返回 OSZ_SLOT_SENTINEL 表示全满 */
uint32_t sz_bitmap_first_free(uint8_t pool_id);

BOOL     sz_bitmap_test(uint8_t pool_id, uint32_t slot);

/* ------------------------------------------------------------------------- */
/* 四、布局静态断言                                                           */
/* ------------------------------------------------------------------------- */

/*
 * 只在 32 bit 指针下断言尺寸。
 *
 * 理由：这些数字（8/16/12）是 **RV32 ILP32** 的事实，其中 pool 描述符里有
 * `void *base` 与 `sz_slot_t *slots` 两个指针。宿主单测是 64 bit，指针 8 B，
 * 同一个结构体在那里自然更大 —— 那不是缺陷，是两台机器。无条件断言会让
 * 宿主测试永远红着，进而被"顺手注释掉"，反而失去保护。
 *
 * 与 bestfit.h 的 MEM_STATIC_ASSERT 同一套做法：用 __SIZEOF_POINTER__ 判平台。
 */
#if defined(__cplusplus)
#define SZ_STATIC_ASSERT(cond, msg)    static_assert(cond, msg)
#else
#define SZ_STATIC_ASSERT(cond, msg)    _Static_assert(cond, msg)
#endif

/* 对象头：所有子类载荷的前缀，与指针宽度无关，任何平台都必须 8 B */
SZ_STATIC_ASSERT(sizeof(sz_obj_t) == 8U, "object header must be 8 B");
/*
 * 用 __builtin_offsetof 而不是 <stddef.h> 的 offsetof：内核构建带 -nostdinc，
 * 没有标准头可包含；而 offset.h 的 OFFSET 是"取空指针成员地址"的表达式，
 * 在 _Static_assert 里不是整型常量表达式。__builtin_offsetof 两个编译器都有，
 * 且是真正的常量。
 */
SZ_STATIC_ASSERT(__builtin_offsetof(sz_obj_t, state) == 1U,
                 "obj.state must follow obj.type");

#if defined(__SIZEOF_POINTER__) && (__SIZEOF_POINTER__ == 4)
/* RV32 专属：这些是 RAM 预算表的输入 */
SZ_STATIC_ASSERT(sizeof(sz_pool_t) == 16U, "pool descriptor must be 16 B on rv32");
#if OSZ_CFG_MEM_DEBUG
SZ_STATIC_ASSERT(sizeof(sz_slot_t) == 16U, "slot record must be 16 B in debug");
#else
SZ_STATIC_ASSERT(sizeof(sz_slot_t) == 12U, "slot record must be 12 B in release");
#endif
#endif

/* 槽号与位图哨兵必须自洽：有效槽号 + 一个哨兵 = 256 = 位图宽度 */
SZ_STATIC_ASSERT(OSZ_SLOT_MAX + 1U == OSZ_SLOT_SENTINEL,
                 "slot sentinel must immediately follow the last valid slot");
SZ_STATIC_ASSERT(OSZ_SLOT_SENTINEL + 1U == 256U,
                 "slot space must fill exactly one 256-bit bitmap");

#endif /* __SZ_OBJ_H__ */
