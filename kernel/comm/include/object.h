#ifndef __OBJECT_H__
#define __OBJECT_H__
#include "err.h"
#include "ztype.h"
#include "dlink.h"
#include "qualifer.h"
#include "menuconfig.h"

typedef struct __osz_rt_context_t {
    uint32_t is_on_int: 1;
    uint32_t tid: 8;
    uint32_t hwi: 8;
    uint32_t reserv: 15;
} osz_rt_context_t;

typedef enum __osz_module_enum {
#ifdef OSZ_CFG_INTERRUPT
    OSZ_MOD_INTERRUPT,
#endif
#ifdef OSZ_CFG_MEM
    OSZ_MOD_MEMORY,
#endif
#ifdef OSZ_CFG_TASK
    OSZ_MOD_TASK,
#endif
#ifdef OSZ_CFG_EVENT
    OSZ_MOD_EVENTS,
#endif
#ifdef OSZ_CFG_SEM
    OSZ_MOD_SEM,
#endif
#ifdef OSZ_CFG_MUTEX
    OSZ_MOD_MUTEX,
#endif
#ifdef OSZ_CFG_SOFTTIMER
    OSZ_MOD_SWT,
#endif
    OSZ_MOD_MAX
} osz_module_enum_t;

typedef struct __osz_module_t {
    uint32_t id: 8;
    uint32_t reserv: 24;
    osz_list_t used_obj_list;
    osz_list_t free_obj_list;
    /* 静态对象池的边界，由各模块在静态池初始化时登记。
     * 用来判断「这个对象是不是池里的」——删除时据此决定要不要 osz_free。
     * 不能用 obj_list.next 是否为 NULL 来猜：那依赖 dlink 删除后的具体形态，
     * 一旦 dlink 改成自环（struct v2.0.1 的计划），判断就会静默失效。 */
    uintptr_t pool_base;
    uint32_t  pool_stride;
    uint32_t  pool_count;
} osz_module_t;

typedef struct __osz_obj_t {
    osz_list_t obj_list;              // 挂载到used_obj_list或者free_static_obj_list_head
    uint8_t owner;                    // 中断上下文，记录中断号；任务上下文，记录任务ID；启动阶段，记录MAX_TASK_NUM + 1
    osz_module_t *module;
    uint8_t name[OSZ_CFG_OBJ_NAME_MAX_LENS];
} osz_obj_t;

#define OBJECT_BASE_ERR                          (OSZ_E(OSZ_SS_OBJECT, 0))   /* 子系统 OBJECT；低位基址改由编码宏生成，只剩低位空位，子码仍可直接 | */
#define OBJECT_MOD_EMPTY_ERR                        (OBJECT_BASE_ERR | 0x1)
#define OBJECT_MOD_ID_OVER_ERR                      (OBJECT_BASE_ERR | 0x2)
#define OBJECT_IS_NULL_ERR                          (OBJECT_BASE_ERR | 0x3)
#define OBJECT_FREE_OBJ_OUTTER_NOT_NULL_ERR         (OBJECT_BASE_ERR | 0x4)
#define OBJECT_FREE_OBJ_ALL_USED_ERR                (OBJECT_BASE_ERR | 0x5)

/*
 * 下面三个宏原先直接引用 object.c 里的 STATIC 变量（g_modules / g_rt_context）。
 * 这等于让公开头文件依赖内部符号：任何一个 .c 想用它们都编不过，只是此前
 * 恰好只有 object.c 自己在用，所以从没暴露。err_port.c 是第一个外部使用者，
 * 一编译就炸（'g_rt_context' undeclared）。
 *
 * 改成访问器：内部变量继续留在 object.c 里，外部只经由函数拿值。顺带把
 * FREE_OBJ_NODE / MODULE_FREE_LIST_HEAD 的越界索引也收进函数里判掉。
 */
uint32_t     object_rt_context(void);
osz_list_t *object_free_obj_node(osz_module_enum_t module_id);
osz_list_t *object_module_free_list_head(osz_module_enum_t module_id);

uint32_t object_init(osz_obj_t *obj, osz_module_enum_t module_id);
uint32_t get_free_obj(osz_module_enum_t module_id, osz_obj_t **outter_obj);

/* 登记某模块静态对象池的范围（在池初始化时调用一次） */
void_t   object_register_pool(osz_module_enum_t module_id, void *base,
                              uint32_t stride, uint32_t count);
/* 判断对象是否落在该模块登记的静态池里 */
BOOL     object_is_static(osz_obj_t *obj);

/*
 * 遗忘一个对象：静态对象回挂模块 free 链表（不再 osz_free），动态对象交给调用方释放。
 * *need_heap_free 返回调用方是否仍需 osz_free。见 object.c 的说明。
 */
uint32_t object_retire(osz_obj_t *obj, BOOL *need_heap_free);

extern osz_module_t g_modules[OSZ_MOD_MAX];

#endif