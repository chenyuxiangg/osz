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

add_osz_test(test_object
    test_object.cpp
    "${OSZ_KERNEL_DIR}/comm/src/object.c"
    "${OSZ_STRUCT_DIR}/double_link/src/dlink.c"
)
