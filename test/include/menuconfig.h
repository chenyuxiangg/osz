#ifndef __MENUCONFIG_H__
#define __MENUCONFIG_H__

/*
 * Host-side stub for the auto-generated `menuconfig.h`.
 *
 * The OSZ build system generates `targets/platform/include/menuconfig.h`
 * from Kconfig to expose OSZ_CFG_* feature macros to the kernel.
 *
 * 补宏规则
 * --------
 * 只补「**头文件里**被引用、且会改变结构/枚举形状」的宏，值必须与
 * `targets/platform/include/menuconfig.h`（由 Kconfig 生成）保持一致。
 *
 * 为什么必须补：本目录在 `-iquote` 列表里排第一，会**遮蔽**真实生成的
 * menuconfig.h。原先这里一行不写（理由：受测的少量 .c 不引用 OSZ_CFG_*），
 * 但 object.h 这种做法打破了前提 ——
 *
 *   · 直接后果：`OSZ_CFG_OBJ_NAME_MAX_LENS` 未定义，宿主测试编译失败；
 *   · 更隐蔽的后果：`osz_module_enum_t` 的成员本身被 `#ifdef OSZ_CFG_*`
 *     包着。少定义一个开关不只是少个宏，而是**枚举值整体错位**：
 *     OSZ_MOD_SEM 从 4 变成 1 之类。测试照样编过、照样通过，
 *     但断言的对象和板上根本不是同一套编号。
 *
 * 这就是宿主 stub 与真板配置的漂移，且只在测试侧显现。所以这里显式抄一份
 * 与当前目标板一致的开关集合，并用 #ifndef 保护，真实配置仍可覆盖。
 */

/* ---- 模块开关：决定 osz_module_enum_t 的成员与取值 ---- */
#ifndef OSZ_CFG_INTERRUPT
#define OSZ_CFG_INTERRUPT   1
#endif
#ifndef OSZ_CFG_MEM
#define OSZ_CFG_MEM         1
#endif
#ifndef OSZ_CFG_TASK
#define OSZ_CFG_TASK        1
#endif
#ifndef OSZ_CFG_EVENT
#define OSZ_CFG_EVENT       1
#endif
#ifndef OSZ_CFG_SEM
#define OSZ_CFG_SEM         1
#endif
#ifndef OSZ_CFG_MUTEX
#define OSZ_CFG_MUTEX       1
#endif
#ifndef OSZ_CFG_SOFTTIMER
#define OSZ_CFG_SOFTTIMER   1
#endif

/* ---- 结构体字段容量 ---- */
#ifndef OSZ_CFG_OBJ_NAME_MAX_LENS
#define OSZ_CFG_OBJ_NAME_MAX_LENS   8
#endif

/* ---- 调度 / 任务容量（S3.2 起宿主侧要编 task 的视图实现） ---- */
/*
 * 这几个值此前宿主侧不需要：受测的 .c（dlink / sortlink / bestfit / strtoul）
 * 不引用任务规模。S3.2 把 sched_view 的实现放进 task 模块后用宿主用例锁
 * 「视图偏移与 TCB 一致」，task.h 于是被真正编译，`g_tasks[OSZ_CFG_TASK_LIMIT]`
 * 这类数组维度就必须存在。
 *
 * 同样与 targets/platform/include/menuconfig.h 对齐 —— 数值一旦分叉，
 * 宿主上量出来的 sizeof/offsetof 就不再代表板上布局，用例会给出假绿。
 */
#ifndef OSZ_CFG_SCHEDULE
#define OSZ_CFG_SCHEDULE            1
#endif
#ifndef OSZ_CFG_PREEMPTION
#define OSZ_CFG_PREEMPTION          1
#endif
#ifndef OSZ_CFG_TASK_LIMIT
#define OSZ_CFG_TASK_LIMIT          16
#endif
#ifndef OSZ_CFG_TASK_PRI_LOWEST
#define OSZ_CFG_TASK_PRI_LOWEST     31
#endif
#ifndef OSZ_CFG_TASK_STACK_DEFAULT_SIZE
#define OSZ_CFG_TASK_STACK_DEFAULT_SIZE 0x2000
#endif
#ifndef OSZ_CFG_PRI_QUEUE_LIMIT
#define OSZ_CFG_PRI_QUEUE_LIMIT     0x20
#endif

/*
 * 注意：以上取值与 targets/platform/include/menuconfig.h 对齐。
 * 若将来改 Kconfig 默认值，这里必须同步 —— 否则宿主测试与板上会静默分叉。
 */

#endif /* __MENUCONFIG_H__ */
