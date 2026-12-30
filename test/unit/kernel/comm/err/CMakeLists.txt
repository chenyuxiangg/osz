# err 模块单测（S1.1 / S1.2 / S1.3）
#
# 为什么拆成两个可执行：
#   add_osz_test(<name> <一个测试源> [<osz.c>...]) 的第一个位置参数是**唯一**的
#   测试源，后面所有参数都被当作 OSZ 源码编进静态库。所以「一个可执行装多个
#   测试 TU」在这个框架里做不到 —— 把第二个 .cpp 传进来会被当成被测源码，
#   编进库却不会注册任何用例（gtest 照样报 PASSED，是静默假绿）。
#   因此按能力边界拆成两个：
#
#   · test_err_code —— 常量表与编解码，纯头文件，不链接任何 .c
#   · test_err_slot —— 16 B 错误槽的状态机，链接 err.c
#
# err.c 只依赖锁与「取时间/取身份」两个注入点，宿主上用 OSZ_TESTING 退化，
# 所以不需要 arch / task 参与链接（这也是把 err 放 L1 的前提）。

# test_err_code 除了 comm/include，还要能看见 softtimer / task 的错误码头文件
# （用于「同模块内子码不撞号」的静态防线）。这两个模块的头文件本身只依赖
# err.h + ztype.h，不会把整份目标配置拖进来。
set(OSZ_MODULE_INCLUDE_DIRS
    "${OSZ_KERNEL_DIR}/comm/include"
    "${OSZ_KERNEL_DIR}/base/softtimer/include"
    "${OSZ_KERNEL_DIR}/base/task/include"
)

add_osz_test(test_err_code
    test_err_code.cpp
)

add_osz_test(test_err_slot
    test_err_slot.cpp
    "${OSZ_KERNEL_DIR}/comm/src/err.c"
    "${CMAKE_CURRENT_LIST_DIR}/err_host_stub.c"
)
