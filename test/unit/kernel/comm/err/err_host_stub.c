/*
 * 宿主单测用的注入点实现（S1.4）
 *
 * err.c 不再自带兜底定义（详见 err.c 里「注入点」一节的说明：静态库 + weak
 * 会让 err_port.o 永远不被拉进链接）。板上由 kernel/comm/src/err_port.c 提供
 * 真实现，宿主侧则由本文件提供可**控制**的实现。
 *
 * 与板上版的关键差别：板的 osz_err_cur_owner 读调度器上下文，宿主的读一个
 * 可写变量。这样测试就能主动模拟"任务 3 报错"「ISR 报错"这类场景，而不用
 * 真的起一个调度器 —— 这也是把身份做成注入点的主要收益。
 *
 * 时间同样可控：osz_err_test_set_now_ms() 让"first_ts 锁定首错时刻"这条
 * 不变量可以被真正验证，而不是永远比较两个 0。
 */

#include "err.h"
#include "ztype.h"

static int32_t  g_test_owner  = 0;
static uint32_t g_test_now_ms = 0;

uint32_t osz_err_now_ms(void)
{
    return g_test_now_ms;
}

int32_t osz_err_cur_owner(void)
{
    return g_test_owner;
}

/* 测试辅助接口：只在宿主可执行里存在，板上没有 */
void osz_err_test_set_owner(int32_t owner)
{
    g_test_owner = owner;
}

void osz_err_test_set_now_ms(uint32_t ms)
{
    g_test_now_ms = ms;
}
