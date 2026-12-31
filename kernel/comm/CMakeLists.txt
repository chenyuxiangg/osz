define_module(
    NAME k_comm
    TYPE STATIC
    SOURCES 
        src/object.c
        src/sz_obj.c
        src/err.c
        src/err_port.c
        src/strtoul.c
    ASM_SOURCES
        src/assert.S
    PUBLIC_INCLUDES 
        ./include
    PRIVATE_INCLUDES
        ${COMPILER_GLOBAL_INCLUDE}
    PRIVATE_DEFINITIONS
        ${OSZ_CFG_MACRO}
    PRIVATE_DEPENDENCIES
        arch_riscv
    PUBLIC_DEPENDENCIES
        k_struct_dl
)