# sched_view（L1 调度视图）测试模块 —— S3.2
#
# 被测对象只有一个 TU：kernel/base/task/src/task_sched_view.c
# 它把 sched_view.h 的不透明句柄映射到 TCB 字段，是「调度器不再 include
# task.h」这条架构约束的实现侧。
#
# 为什么只编这一个 .c（而不是整个 task 模块）：task.c 还依赖 mem / timer /
# pri_queue，链进来就把单测变成集成测试，失败时也分不清是视图算错了还是
# 调度在别处坏了。这里用测试侧定义的 g_tasks / gp_new_task / gp_current_task
# 提供同类全局，被测代码看到的仍是**真实** osz_task_t 布局，所以
# 「视图偏移 == TCB 偏移」这条判据不会被削弱。
#
# 额外的宿主侧前置条件（S3.2 引入）：
#   - test/include/ztype.h 补了 `reg_t`（csr.h 的原型要用）；
#   - test/include/menuconfig.h 补了 TASK_LIMIT / PRI_LOWEST / PRI_QUEUE_LIMIT 等
#     （task.h 的 g_tasks 数组维度要用）。
# 两项都与 targets/platform/include/menuconfig.h 同值，否则宿主量出的
# sizeof/offsetof 不代表板上布局。

set(OSZ_MODULE_INCLUDE_DIRS
    "${OSZ_KERNEL_DIR}/comm/include"
    "${OSZ_KERNEL_DIR}/base/task/include"
    "${OSZ_ARCH_DIR}/riscv/include"
    "${OSZ_STRUCT_DIR}/double_link/include"
    "${OSZ_STRUCT_DIR}/sortlink/include"
)

add_osz_test(test_sched_view
    test_sched_view.cpp
    "${OSZ_KERNEL_DIR}/base/task/src/task_sched_view.c"
)
