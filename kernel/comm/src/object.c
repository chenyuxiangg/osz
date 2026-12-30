#include "object.h"
#include "string.h"

osz_module_t g_modules[OSZ_MOD_MAX];
STATIC osz_rt_context_t g_rt_context = { 0 };

STATIC uint32_t module_init(void_t)
{
    uint32_t mod = 0;
    for (; mod < OSZ_MOD_MAX; ++mod) {
        g_modules[mod].id = mod;
        dlink_init(&(g_modules[mod].used_obj_list));
        dlink_init(&(g_modules[mod].free_obj_list));
    }
    if (mod == 0) {
        return OBJECT_MOD_EMPTY_ERR;
    }
    return OS_OK;
}
MODULE_INIT(module_init, l0)

uint32_t object_init(osz_obj_t *obj, osz_module_enum_t module_id)
{
    if (obj == NULL) {
        return OBJECT_IS_NULL_ERR;
    }
    if (module_id >= OSZ_MOD_MAX) {
        return OBJECT_MOD_ID_OVER_ERR;
    }
    dlink_init(&(obj->obj_list));
    obj->owner = CURRENT_RT_CONTEXT;
    obj->module = &(g_modules[module_id]);
    return OS_OK;
}

uint32_t get_free_obj(osz_module_enum_t module_id, osz_obj_t **outter_obj)
{
    /* 先判出参本身，再判它指向的内容。
     * 原先只有 `if (*outter_obj != NULL)`：调用方传 NULL 进来会直接解引用空指针，
     * 落进 exception_handler 的 while(1)，现场没有归因信息（B013）。 */
    if (outter_obj == NULL) {
        return OBJECT_IS_NULL_ERR;
    }
    if (*outter_obj != NULL) {
        return OBJECT_FREE_OBJ_OUTTER_NOT_NULL_ERR;
    }
    if (module_id >= OSZ_MOD_MAX) {
        return OBJECT_MOD_ID_OVER_ERR;
    }
    osz_list_t *node = FREE_OBJ_NODE(module_id);
    if (node == MODULE_FREE_LIST_HEAD(module_id)) {
        *outter_obj = NULL;
        return OBJECT_FREE_OBJ_ALL_USED_ERR;
    }
    *outter_obj = (osz_obj_t *)node;
    dlink_del_node(&((*outter_obj)->obj_list));
    return OS_OK;
}

/*
 * 登记 / 判断 / 归还静态对象池。
 *
 * 背景（B012）：osz_sem_init / osz_events_init / osz_mutex_init 返回的是
 * g_static_*_grp[i] 这类 .bss 里的池地址，而 osz_*_delete 一律 osz_free(obj)。
 * osz_free 的 inner_validate_ptr 会判越界并返回 MEM_BOUNDARY_OVERFLOW_ERR，
 * 但 osz_free 返回 VOID、错误被 (VOID) 显式吞掉；同时 obj_list 没有回挂
 * free_obj_list，于是连删 OSZ_*_STATIC_MAX_CNT 次之后该模块的 osz_*_init
 * 全部返回 ALL_USED —— 槽位永久泄漏，且没有任何报错。
 *
 * 修法是把「这块内存从哪来」变成显式登记的事实，而不是靠指针边界或链表
 * 状态去猜：模块初始化时登记池范围，删除时对象落在池内就只回挂槽位。
 */
void_t object_register_pool(osz_module_enum_t module_id, void *base,
                            uint32_t stride, uint32_t count)
{
    if (module_id >= OSZ_MOD_MAX || base == NULL) {
        return;
    }
    g_modules[module_id].pool_base   = (uintptr_t)base;
    g_modules[module_id].pool_stride = stride;
    g_modules[module_id].pool_count  = count;
}

BOOL object_is_static(osz_obj_t *obj)
{
    if ((obj == NULL) || (obj->module == NULL)) {
        return FALSE;
    }
    osz_module_t *mod = obj->module;
    if ((mod->pool_base == 0) || (mod->pool_stride == 0) || (mod->pool_count == 0)) {
        return FALSE;
    }
    uintptr_t p    = (uintptr_t)obj;
    uintptr_t base = mod->pool_base;
    uintptr_t end  = base + (uintptr_t)mod->pool_stride * mod->pool_count;
    if ((p < base) || (p >= end)) {
        return FALSE;
    }
    /* 必须正好落在某个槽的起点，不能是槽中间 */
    return (((p - base) % mod->pool_stride) == 0);
}

uint32_t object_retire(osz_obj_t *obj, BOOL *need_heap_free)
{
    if (obj == NULL) {
        return OBJECT_IS_NULL_ERR;
    }
    BOOL is_static = object_is_static(obj);
    if (need_heap_free != NULL) {
        *need_heap_free = is_static ? FALSE : TRUE;
    }
    if (!is_static) {
        /* 动态对象：槽位不在池里，堆内存由调用方 osz_free 负责 */
        return OS_OK;
    }
    /* 静态对象：只回挂 free 链表。
     * 复用前必须先 dlink_init，把 obj_list 复位成自环；否则 insert_tail 会拿
     * 已被 dlink_del_node 置 NULL 的 next/pre 去做写操作。 */
    dlink_init(&(obj->obj_list));
    obj->owner = 0;
    dlink_insert_tail(&(obj->module->free_obj_list), &(obj->obj_list));
    return OS_OK;
}
