#ifndef __ERR_H__
#define __ERR_H__

#include "ztype.h"

/*
 * 错误底座（S1）
 * ==============
 *
 * 目标：把「失败」从「一个散落的返回码」升级成「有子系统归属、有现场证据」的错误。
 *
 * 三个阶段的能力逐层叠加：
 *   1. 统一编码 —— 错误码是 (子系统号 << 16) | 原因码，任何码都能解回"谁报的、报什么"；
 *   2. 现场槽   —— 每个执行体（任务 / ISR / 系统）留一份 16 B 证据，首错不丢；
 *   3. 上报接口 —— OSZ_ERR_RAISE 一处记录，调用方仍然拿到原返回码（不改控制流）。
 *
 * 设计文档：《错误管理模块详细设计》§2.1 / §2.2 / §2.3。
 */

/* ------------------------------------------------------------------------- */
/* 一、子系统编号（§2.1）                                                     */
/* ------------------------------------------------------------------------- */

/*
 * 编号规则：1~16 是既有模块，保持不动；新的往后追加。
 *
 * 为什么不能按 #ifdef 枚举顺序分配：子系统号是**对外可观测**的数值（会出现在
 * 返回码、日志、shell 输出里）。一旦由编译开关的先后决定，同一个模块在不同
 * 裁剪配置下就会拿到不同编号 —— 现场抓到的错误码无法跨配置对账。
 *
 * 0 保留：OSZ_E_SS(e) == 0 表示"未知来源"，真模块不得占用。
 */

#define OSZ_SS_OBJECT       1u
#define OSZ_SS_MEM          2u
#define OSZ_SS_SEM          3u
#define OSZ_SS_MTX          4u
#define OSZ_SS_TASK         5u
#define OSZ_SS_EVENT        6u
#define OSZ_SS_SORTLINK     7u
#define OSZ_SS_PRI_QUEUE    8u
#define OSZ_SS_TIMER        9u      /* 硬件 timer / driver 侧 */
#define OSZ_SS_SWT          10u     /* 软件定时器，不得与 OSZ_SS_TIMER 混用 */
#define OSZ_SS_SHELL        11u
#define OSZ_SS_DFX          12u

/* 新增（只追加）：16 之后的编号 */
#define OSZ_SS_ERR          17u
#define OSZ_SS_STARTUP      18u
#define OSZ_SS_HOOK         19u
#define OSZ_SS_DRIVER       20u     /* 下一可用子系统号为 21 */

/* ------------------------------------------------------------------------- */
/* 二、编码与解码（§2.1）                                                     */
/* ------------------------------------------------------------------------- */

/*
 * 字段宽度是刻意的：8 bit 子系统 + 16 bit 原因，剩下 8 bit 留给严重级等扩展，
 * 保持整个码是 32 bit，能直接装进返回值和寄存器。
 *
 * 两个入参都做掩码：调用方传超界值时截断到字段宽度，而不是溢出污染邻居字段。
 */
#define OSZ_E(ss, code)     ((((uint32_t)(ss) & 0xFFu) << 16) | \
                             ((uint32_t)(code) & 0xFFFFu))
#define OSZ_E_SS(e)         (((uint32_t)(e) >> 16) & 0xFFu)
#define OSZ_E_CODE(e)       ((uint32_t)(e) & 0xFFFFu)

/*
 * 合法可报告错误：ss != 0 且 code != 0。
 *
 * code == 0 保留给"无错误"，因此不能作为任何模块的第一个原因码 —— 否则
 * "没有错误"和"某模块的第 0 号错误"会是同一个数值，读取端无法区分。
 * 未知的非零组合仍然算合法（可留槽）：新版本模块加了原因码，旧读取端虽然
 * 不认识文本，但至少能把 ss/code 原样显示出来，而不是误判成功。
 */
static inline BOOL osz_e_is_valid(uint32_t e)
{
    return (BOOL)((OSZ_E_SS(e) != 0u) && (OSZ_E_CODE(e) != 0u));
}

/* 严重级：只描述"这个码默认多严重"，不改变函数返回值（§2.3） */
typedef enum __osz_err_severity_t {
    OSZ_ERR_SEV_INFO        = 0,
    OSZ_ERR_SEV_RECOVERABLE = 1,
    OSZ_ERR_SEV_DEGRADED    = 2,
    OSZ_ERR_SEV_FATAL       = 3,
} osz_err_severity_t;

/* ------------------------------------------------------------------------- */
/* 三、固定错误槽（§2.2）                                                     */
/* ------------------------------------------------------------------------- */

/*
 * 每个执行体一份，16 B。为什么是"首错 + 末错 + 计数"而不是环形缓冲：
 *   · 环形缓冲会被高频错误冲掉，最关键的**第一个**错误反而最先丢失；
 *   · 3 个 u32 就能回答"最早出什么、最近出什么、出了几次"这三个排障问题；
 *   · 定长 16 B，可静态分配，符合 L1 容器零动态分配的要求。
 *
 * 状态机（不变量见 §2.2）：
 *   EMPTY     : first=last=count=first_ts=0
 *   ACTIVE    : first!=0, last!=0, 1<=count<UINT32_MAX
 *   SATURATED : count==UINT32_MAX，继续 raise 只更新 last
 *
 * raise 永远保留 first/first_ts —— 这是"首错不丢"的全部意义。
 */
typedef struct __osz_err_slot_t {
    uint32_t first_err;     /* 本代首次错误；0 = EMPTY */
    uint32_t last_err;      /* 最近一次有效（或已归一化）的错误 */
    uint32_t count;         /* 本代报告次数，UINT32_MAX 饱和 */
    uint32_t first_ts;      /* 首次报告时锁外采集的 ms；0 可表示时刻 0/未知 */
} osz_err_slot_t;

/* 执行体索引：任务用 tid，ISR 与系统各占一个额外槽（§2.2 的 N+2） */
#ifndef OSZ_CFG_TASK_LIMIT
#define OSZ_CFG_TASK_LIMIT  16
#endif

#define OSZ_ERR_SYS         ((int32_t)OSZ_CFG_TASK_LIMIT)
#define OSZ_ERR_ISR         ((int32_t)(OSZ_CFG_TASK_LIMIT + 1))
#define OSZ_ERR_CURRENT     (-1)
#define OSZ_ERR_BAD_CONTEXT (-2)
#define OSZ_ERR_SLOTS       (OSZ_CFG_TASK_LIMIT + 2)

/* ------------------------------------------------------------------------- */
/* 四、注入点（§3 依赖设计）                                                  */
/* ------------------------------------------------------------------------- */

/*
 * err 属于 L1 底座，只能向下依赖「身份、时间、锁」这类只读能力，不能反过来
 * 依赖 task/arch 的具体实现（否则 L1 会被拉到 L2 之上，裁剪就断了）。
 *
 * 所以这两个能力以**弱符号**形式声明：板上有 arch/task 提供真实现，宿主测试
 * 不链接它们时由 err.c 里的弱兜底返回 0（时间未知 / 无身份）。这比在每个调用
 * 点 #ifdef 要干净，也让 err 在宿主上可独立测试。
 */
uint32_t osz_err_now_ms(void);      /* 弱：板上由 hwi/timer 提供 */
int32_t  osz_err_cur_owner(void);   /* 弱：板上由 task 提供，返回 tid 或 ISR/SYS */

/* ------------------------------------------------------------------------- */
/* 五、对外接口                                                               */
/* ------------------------------------------------------------------------- */

/* 清空一个槽（reuse 时用；在 EMPTY 上幂等） */
void     osz_err_clear(int32_t owner);
/* 清空所有槽（启动/测试用） */
void     osz_err_clear_all(void);

/*
 * 记录一次错误，返回**归一化后**的错误码：非法值（ss==0 或 code==0）会被
 * 归一化为 SS=ERR / code=INVALID，这样"报了个坏码"本身也留下证据，
 * 而不是静默丢掉。
 *
 * 返回值可以直接 return 给调用方。
 */
uint32_t osz_err_raise(int32_t owner, uint32_t err);

/*
 * 接入点：在**失败分支**上报一次，然后照常 return。
 *
 * 只该用在"这里确实出错了"的分支上。正常控制流（没有字符可读、缓冲区为空、
 * 状态不符预期就跳过）**不要**用它 —— 那会把错误槽灌满噪声，真出事时反而
 * 看不出首错。判据就一句：这个分支意味着调用方的请求没被满足吗？
 */
#define OSZ_ERR_RAISE(e)    osz_err_raise(OSZ_ERR_CURRENT, (uint32_t)(e))

/* 只读访问：读取某个执行体的槽（bounds 检查，越界返回 OSZ_ERR_BAD_CONTEXT） */
const osz_err_slot_t *osz_err_slot(int32_t owner);

/* 便利判定 */
BOOL     osz_err_slot_is_empty(const osz_err_slot_t *slot);

/* err 模块自身的错误子码 */
#define OSZ_ERR_INVALID     1u      /* 被归一化的非法错误码 */

#endif /* __ERR_H__ */
