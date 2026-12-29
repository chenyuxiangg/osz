define_module(
    NAME target_qemu
    TYPE EXECUTABLE
    SOURCES 
        src/main.c
    DISASSEMBLE_TOOL
        ${CMAKE_OBJDUMP}
    PRIVATE_INCLUDES
        ${COMPILER_GLOBAL_INCLUDE}
    PRIVATE_DEFINITIONS
        ${OSZ_CFG_MACRO}
    PRIVATE_DEPENDENCIES
        ${OSZ_KERNEL_MODULES}
    # QEMU配置
    ENABLE_QEMU_RUN ON
    # 解析顺序 tools/qemu → $QEMU_PATH → PATH（见 construct/cmake/global_var.cmake）；
    # 留空时 define_module 会自己再 find_program 兜底。
    QEMU_EXECUTABLE ${OSZ_QEMU_EXECUTABLE}
    QEMU_MACHINE virt
    QEMU_CPU rv32
    QEMU_OPTIONS
        -nographic
        -bios none
    # GDB配置
    ENABLE_GDB_DEBUG ON
    # tools/toolchain 兼容层 → 工具链自带 <prefix>-gdb → PATH
    GDB_EXECUTABLE ${OSZ_GDB_EXECUTABLE}
    GDB_PORT 1234
    GDB_SCRIPT ${OSZ_BUILD_DIR}/script/gdbinit
)

# 板上系统测试镜像（OSZ_TEST_BUILD=ON 时才有意义）
if(OSZ_TEST_BUILD)
    add_subdirectory(test)
endif()
