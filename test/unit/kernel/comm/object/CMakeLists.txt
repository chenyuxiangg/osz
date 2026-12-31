# object.c test module.
#
# 直接测 object.c 里的对象池接口：get_free_obj 的出参判空、静态池登记、
# object_retire 的「静态回池 / 动态交还堆」分流。
#
# object.c 依赖 dlink_* 与 MODULE_INIT：dlink.c 一并编进来；
# MODULE_INIT 在宿主上退化成 section 属性，没人遍历 .init.* 段，所以
# module_init 不会自动跑 —— 用例里显式取出 init_module_init 调一次打底。
#
# object.h 引用 OSZ_CFG_OBJ_NAME_MAX_LENS，由 test/include/menuconfig.h
# 这个宿主 stub 提供（不要为此加 targets/platform/include：那会引入整份
# 目标配置，且 stub 仍会因 -iquote 顺序先命中）。

set(OSZ_MODULE_INCLUDE_DIRS
    "${OSZ_KERNEL_DIR}/comm/include"
    "${OSZ_STRUCT_DIR}/double_link/include"
    "${OSZ_KERNEL_DIR}/base/include"
)

# S1.4 之后 object.c 会在失败分支上报错误（OSZ_ERR_RAISE → osz_err_raise），
# 所以必须把 err.c 一并链进来；err.c 的两个注入点（时间/身份）由 err 目录的
# 宿主 stub 提供（err.c 刻意不自带兜底定义，理由见 err.c 的「注入点」一节）。
add_osz_test(test_object
    test_object.cpp
    "${OSZ_KERNEL_DIR}/comm/src/object.c"
    "${OSZ_KERNEL_DIR}/comm/src/err.c"
    "${CMAKE_CURRENT_LIST_DIR}/../err/err_host_stub.c"
    "${OSZ_STRUCT_DIR}/double_link/src/dlink.c"
)

# ---- S2.1 / S2.2：池槽布局与句柄编解码 -------------------------------------
#
# 纯头文件能力（结构体 + 宏 + inline），不链任何 .c：尺寸与位段能在宿主上用
# 编译期断言验证，不需要 arch / task / mem 参与链接 —— 这也是 object 能在
# L1 的前提。
#
# 单独成一个可执行而不是并进 test_object：一是 add_osz_test 只接受一个测试源
# （见文件开头），二是"纯算术"和"池状态机"混在一起后，一旦红了要先分辨是
# 布局错还是逻辑错，定位成本翻倍。
add_osz_test(test_sz_obj
    test_sz_obj.cpp
)

# ---- S2.3：创建事务状态机（reserve / publish / abort / resolve）------------
#
# 这片需要真实的池实例、位图与临界区，所以链 sz_obj.c。
# 对象子码 OSZ_OBJ_E() 用到 OSZ_E()，故 err.h 必须可见（只用到宏，不需要 err.c）。
# 临界区在 OSZ_TESTING 下退化为空操作（sz_obj.c 里按 OSZ_TESTING 分支），
# 因此不需要 arch / task 参与链接 —— 与 err.c 同一套约定。
add_osz_test(test_sz_obj_create
    test_sz_obj_create.cpp
    "${OSZ_KERNEL_DIR}/comm/src/sz_obj.c"
)

# ---- S2.4 / S2.5：销毁事务（retire / degrade）与 debug 隔离区 ---------------
#
# 两片合成一个可执行：retire 在 debug 下必须先进 QUAR 队、release 下直接 DEAD，
# 拆开测等于把同一段分支割成两半，反而看不出"两种构建语义是否一致"。
# 用例内部用 OSZ_CFG_MEM_DEBUG 分支分别断言两条路径。
add_osz_test(test_sz_obj_destroy
    test_sz_obj_destroy.cpp
    "${OSZ_KERNEL_DIR}/comm/src/sz_obj.c"
)

# ---- S2.5 的 debug 变体：同一份用例，开 OSZ_CFG_MEM_DEBUG 再跑一遍 ----------
#
# 为什么必须单独一个可执行：隔离区（QUAR）与 site 字段只在 debug 下存在，
# 而默认构建是 release。只跑 release 等于 S2.5 一行代码都没被验证过 ——
# 那正是"用例全绿但功能没启用"这种假绿的典型来源（S1.5 的 err 命令踩过）。
#
# add_osz_test 内部会建两个目标：静态库 osz_host_<label> 与可执行 test_<label>。
# 两边都要拿到这个 define：库决定 sz_obj.c 按哪种布局编译，
# 可执行决定用例里的 #if 分支走哪一条。少了任何一边都会两边不一致。
add_osz_test(test_sz_obj_destroy_dbg
    test_sz_obj_destroy.cpp
    "${OSZ_KERNEL_DIR}/comm/src/sz_obj.c"
)
target_compile_definitions(osz_host_sz_obj_destroy_dbg PRIVATE OSZ_CFG_MEM_DEBUG=1)
target_compile_definitions(test_sz_obj_destroy_dbg      PRIVATE OSZ_CFG_MEM_DEBUG=1)
