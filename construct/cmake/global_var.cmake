# =================================== Global Var ===============================
include(${CMAKE_SOURCE_DIR}/construct/cmake/cfg.cmake)

set(OSZ_KERNEL_DIR ${CMAKE_SOURCE_DIR}/kernel)
set(OSZ_KERNEL_BASE_DIR ${OSZ_KERNEL_DIR}/base)
set(OSZ_KERNEL_COMM_DIR ${OSZ_KERNEL_DIR}/comm)
set(OSZ_KERNEL_DEBUG_DIR ${OSZ_KERNEL_DIR}/debug)
set(OSZ_KERNEL_DFX_DIR ${OSZ_KERNEL_DIR}/dfx)
set(OSZ_KERNEL_DRIVERS_DIR ${OSZ_KERNEL_DIR}/drivers)
set(OSZ_KERNEL_SHELL_DIR ${OSZ_KERNEL_DIR}/shell)
set(OSZ_KERNEL_STARTUP_DIR ${OSZ_KERNEL_DIR}/startup)
set(OSZ_KERNEL_STRUCT_DIR ${OSZ_KERNEL_DIR}/struct)
set(OSZ_PLATFORM_DIR ${CMAKE_SOURCE_DIR}/platform)
set(OSZ_TARGETS_DIR ${CMAKE_SOURCE_DIR}/targets)
set(OSZ_BUILD_DIR ${CMAKE_SOURCE_DIR}/construct)
set(OSZ_TOOLS_DIR ${CMAKE_SOURCE_DIR}/tools)

# ------------------------------------------------------------------------------
# QEMU / GDB 可执行文件解析（run / debug 目标用）
#
# 仓库里 tools/qemu、tools/toolchain 都是「可选、被 .gitignore 忽略」的本地
# 软链或解压目录（见 construct/script/env.sh）。新 worktree 里它们默认不存在，
# 此时不能写死 tools/ 下的路径，否则 ${target}_run / ${target}_debug 会
# 直接 127（not found）。解析顺序：
#   QEMU：tools/qemu → $QEMU_PATH → PATH
#   GDB ：tools/toolchain（兼容层路径）→ 工具链自带 <prefix>-gdb → PATH
# 全都没有时留空，由 define_module 自己再兜一次（notice，不阻断编译）。
# ------------------------------------------------------------------------------
set(_osz_qemu_candidates
    "${OSZ_TOOLS_DIR}/qemu/bin/qemu-system-riscv32"
    "$ENV{QEMU_PATH}/bin/qemu-system-riscv32"
)
set(OSZ_QEMU_EXECUTABLE "")
foreach(_candidate ${_osz_qemu_candidates})
    if(NOT OSZ_QEMU_EXECUTABLE AND _candidate AND EXISTS "${_candidate}")
        set(OSZ_QEMU_EXECUTABLE "${_candidate}")
    endif()
endforeach()
if(NOT OSZ_QEMU_EXECUTABLE)
    find_program(OSZ_QEMU_EXECUTABLE NAMES qemu-system-riscv32)
endif()

set(_osz_gdb_candidates
    "${OSZ_TOOLS_DIR}/toolchain/riscv32-unknown-elf/bin/riscv32-unknown-elf-gdb"
)
if(DEFINED OSZ_TOOLCHAIN_BIN AND OSZ_TOOLCHAIN_BIN AND DEFINED TOOLCHAIN_PREFIX)
    list(APPEND _osz_gdb_candidates "${OSZ_TOOLCHAIN_BIN}/${TOOLCHAIN_PREFIX}-gdb")
endif()
set(OSZ_GDB_EXECUTABLE "")
foreach(_candidate ${_osz_gdb_candidates})
    if(NOT OSZ_GDB_EXECUTABLE AND _candidate AND EXISTS "${_candidate}")
        set(OSZ_GDB_EXECUTABLE "${_candidate}")
    endif()
endforeach()
if(NOT OSZ_GDB_EXECUTABLE)
    find_program(OSZ_GDB_EXECUTABLE NAMES gdb)
endif()
if(NOT OSZ_QEMU_EXECUTABLE)
    message(WARNING "未找到 qemu-system-riscv32（tools/qemu、QEMU_PATH、PATH 都没有），"
                    "target_qemu_run 将不可用；编译不受影响。")
endif()
if(NOT OSZ_GDB_EXECUTABLE)
    message(WARNING "未找到 RISC-V gdb（tools/toolchain、工具链 bin、PATH 都没有），"
                    "target_qemu_debug 将不可用；编译不受影响。")
endif()

# 目标镜像共用的内核模块集合：产品镜像与测试镜像都从这里取，
# 避免两个 target 的依赖列表各自漂移。
#
# 必须与 construct/make/comm.mk 的 MODULES_$(OSZ_CFG_*) 一一对应：那份是
# Make 构建的真实装配表（受 Kconfig 开关控制），这边是 CMake 的。两份表
# 一旦漂移，两种构建产出的镜像就不是同一个系统，而"两套构建 .text 一致"
# 这条基线判据会静默失效。实测曾漏掉 k_dfx / k_base_swt / k_drv_timer，
# 结果 cmake 产品镜像比 make 小 8.5 KB，`task` 命令在 CMake 镜像里根本不存在。
set(OSZ_KERNEL_MODULES
    arch_riscv
    k_startup
    k_base_init
    k_base_task
    k_base_hook
    k_base_sche
    k_base_mem
    k_base_ipc
    k_shell
    k_debug
    k_drv_uart
    k_drv_timer
    k_base_trap
    k_base_swt
    k_dfx
    k_comm
)

set(COMPILER_GLOBAL_INCLUDE 
    ${OSZ_PLATFORM_DIR}/qemu_virt/include
    ${OSZ_TARGETS_DIR}/platform/include
    ${OSZ_KERNEL_COMM_DIR}/include
    ${OSZ_KERNEL_DEBUG_DIR}/include
)
# ==============================================================================