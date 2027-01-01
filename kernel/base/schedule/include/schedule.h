#ifndef __OSZ_SCHED_H__
#define __OSZ_SCHED_H__
#include "comm.h"

extern VOID first_schedule(VOID);
extern VOID schedule(VOID);

/*
 * 调度策略的唯一入口。
 *
 * 历史上这里有两个互斥分支（coordination / preemption），各自无条件 #define
 * os_schedule；同时开启时后者静默覆盖前者，Kconfig 勾了什么与最终跑什么可能
 * 不一致。coordination 路径的代码停留在旧 API（TASK_CB / os_create_task /
 * switch_to 均已不存在），任何一个 defconfig 打开它都会编译失败，因此整棵
 * 目录已删除（2026-12-29，见特性进展与开发计划 S0.5）。
 *
 * 将来若需要非抢占策略，按架构 ADR 的静态策略 FIXED/RR/COOP 重新设计，
 * 不要再复活 coordination 这种"另一个调度器"的做法。
 */
#ifdef OSZ_CFG_PREEMPTION
#include "preemption.h"
#define os_schedule_init    os_preemp_sched_init
#define os_schedule         os_preemp_reschedule
extern BOOL g_need_preemp;
extern BOOL g_int_active;
#endif

#ifndef OSZ_CFG_PREEMPTION
#error "当前仅支持抢占式调度，请启用 OSZ_CFG_PREEMPTION"
#endif

#endif
