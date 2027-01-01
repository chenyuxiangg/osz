#ifndef __OBJECT_H__
#define __OBJECT_H__
#include "ztype.h"
#include "qualifer.h"

/*
 * 运行时上下文（实时身份）
 * ========================
 *
 * 本文件在 S2.7d 之后**只剩这一项职责**：提供"当前在哪个执行体里"的实时
 * 视图（任务 id / 中断号）。它被 err 的板上注入点（err_port.c）用来把错误
 * 记到正确的执行体槽里。
 *
 * 原来的对象池（osz_obj_t / osz_module_t / get_free_obj / object_retire /
 * object_register_pool ...）已整体删除：S2 之后所有对象身份与生命周期都由
 * sz_obj（固定池槽 + 20 bit 代际句柄）负责，那套链表池不再有任何调用方。
 *
 * 为什么保留独立文件而不是并进 sz_obj.h：sz_obj 属对象底座（L1，管身份与
 * 生命周期），而这里描述的是**调度器视图**（谁在跑）。两者分层不同，
 * 合并会让 sz_obj 反向依赖调度概念，而 sz_obj 恰恰要能脱离 task 单独裁剪。
 */

typedef struct __osz_rt_context_t {
    uint32_t is_on_int: 1;
    uint32_t tid: 8;
    uint32_t hwi: 8;
    uint32_t reserv: 15;
} osz_rt_context_t;

/*
 * 读实时上下文：中断上下文返回中断号，任务上下文返回任务 id。
 *
 * 只读、无副作用，ISR 里也安全 —— 这是 err 的 raise 能直接从 ISR 侧调用的前提。
 */
uint32_t object_rt_context(void);

#endif /* __OBJECT_H__ */
