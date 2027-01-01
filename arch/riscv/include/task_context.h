#ifndef __TASK_CONTEXT_H__
#define __TASK_CONTEXT_H__

#include "ztype.h"

/*
 * 任务上下文（arch 独占，S3.1）
 * ============================
 *
 * 为什么这个结构必须归 arch 独占、不能留在 task.h：
 *
 *   1. 它是一份**寄存器快照**，字段顺序与数量由 `schedule.S` / `trap_entry.S`
 *      的汇编偏移量硬编码决定。把这样的布局放在通用的 task.h 里，等于让
 *      调度器（L2 通用层）隐式依赖 RISC-V 的寄存器命名与顺序；
 *   2. 换架构时这个结构必须整体替换，而 task.h 的其他字段（状态、优先级、
 *      队列节点）是架构无关的。混在一起意味着"换 arch"要动通用层；
 *   3. S3.2 的目标是让 schedule/ 不再 include task.h。上下文布局若仍在
 *      task.h，那条目标不可能达成。
 *
 * 与 TCB 的关系：TCB 里只有一个 `tsk_context_pointer`（偏移 0，4 B），
 * 指向任务栈顶的这块 128 B 快照。也就是说**上下文本来就不在 TCB 内**，
 * 尺寸上 TCB 一直是 56 B。计划文档 S3.1 写的"剥离 128 B 上下文、
 * TCB 56→44 B"与代码不符——剥离早已完成，44 B 那个数字没有现状依据。
 * 本次只做结构搬迁（56 B 不变），计划文档那两处表述**尚未同步**，属已知欠账。
 *
 * 改动约束：字段顺序**不可随意调整**。调度与陷阱入口用固定偏移存取，
 * 改了顺序而没同步汇编，表现为"切回来时某个寄存器是别人的值"，
 * 且不会有任何编译期错误。
 */
typedef struct __osz_task_context_t {
    /* callee-saved：由被调用者保证，切换时必须保存 */
    uint32_t  s0;
    uint32_t  s1;
    uint32_t  s2;
    uint32_t  s3;
    uint32_t  s4;
    uint32_t  s5;
    uint32_t  s6;
    uint32_t  s7;
    uint32_t  s8;
    uint32_t  s9;
    uint32_t  s10;
    uint32_t  s11;

    /* 陷入相关：mepc 是恢复点，mstatus 携带中断使能与特权位 */
    uint32_t  mepc;
    uint32_t  mstatus;
    uint32_t  reserv_1;
    uint32_t  reserv_2;

    /* caller-saved + 参数寄存器 + 返回地址：抢占式切换时逐个保存 */
    uint32_t  t6;
    uint32_t  t5;
    uint32_t  t4;
    uint32_t  t3;
    uint32_t  a7;
    uint32_t  a6;
    uint32_t  a5;
    uint32_t  a4;
    uint32_t  a3;
    uint32_t  a2;
    uint32_t  a1;
    uint32_t  a0;
    uint32_t  t2;
    uint32_t  t1;
    uint32_t  t0;
    uint32_t  ra;
} osz_task_context_t;

/*
 * 32 个寄存器 × 4 B = 128 B。这个数字是栈预算与"任务切换要拷多少"的输入，
 * 一旦变化必须同步 review 栈尺寸配置。
 */
#if defined(__cplusplus)
static_assert(sizeof(osz_task_context_t) == 128U, "context snapshot must be 128 B");
#else
_Static_assert(sizeof(osz_task_context_t) == 128U, "context snapshot must be 128 B");
#endif

#endif /* __TASK_CONTEXT_H__ */
