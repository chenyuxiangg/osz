#include "object.h"

/*
 * 实时上下文（S2.7d 之后本文件的全部内容）
 *
 * 原先这里还有一整套链表式对象池（g_modules / get_free_obj / object_retire /
 * object_register_pool / object_is_static），S2 用固定池槽 + 句柄取代之后
 * 已无调用方，整体删除。保留下来的只有"当前执行体是谁"这一件事：err 的
 * 板上注入点（err_port.c）靠它把错误记到正确的槽里。
 */

STATIC osz_rt_context_t g_rt_context = { 0 };

/*
 * 越界一律归零：调用方拿到的要么是真值、要么是明确的无效值，
 * 不会读到结构体外的东西。这一点比"报错"更重要 —— 本函数在 ISR 里调用，
 * 没有返回值通道可以承载错误。
 */
uint32_t object_rt_context(void)
{
    return (g_rt_context.is_on_int == 0) ? g_rt_context.tid : g_rt_context.hwi;
}
