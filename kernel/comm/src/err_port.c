/*
 * err 在**板上**的注入点实现（S1.4）
 *
 * err.c 里那两个接口是弱符号，宿主单测不链接本文件时落到"时间 0 / 归 SYS"的
 * 兜底。板上必须链接本文件，否则错误槽里的 owner 全是 SYS —— 那样"哪个任务
 * 出的错"这条线索就整个丢了，错误槽也就退化成一个大杂烩。
 *
 * 为什么不直接写进 err.c：
 *   err.c 属于 L1 底座，读 g_rt_context 需要知道它的布局。把板上的实现单独
 *   放一个 TU，宿主测试就只链接 err.c、不碰这里 —— 分层和可测性同时成立。
 *
 * 时间戳的现状（如实记录）：
 *   仓库里**没有** tick 计数器（没有 jiffies / tick_count 之类）。唯一的
 *   时间源 drv_timer_get_time_stamp() 会先关 MTIE、读 mtime、再开 MTIE，
 *   在 ISR 里调用会破坏正在处理的中断上下文，所以不能用在 raise 里。
 *   因此这里暂时返回 0，符合《错误管理模块详细设计》§2.2 的规定
 *   （first_ts == 0 表示"时刻 0 或未知"），读取端不得把 0 当成"没记录"。
 *   等 S4 的 dfx/时间服务落地后再接真值，届时只改这一个函数。
 */

#include "err.h"
#include "object.h"

/* 读实时上下文（tid / hwi 由调度器维护）；读它没有副作用，ISR 里也安全 */
int32_t osz_err_cur_owner(void)
{
    uint32_t ctx = object_rt_context();

    /*
     * 与 g_err_slots 的索引对齐：任务占用 [0, OSZ_CFG_TASK_LIMIT)，
     * ISR 占 OSZ_ERR_ISR，其余（含越界、未初始化）归 SYS。
     */
    if (ctx >= OSZ_CFG_TASK_LIMIT) {
        return OSZ_ERR_ISR;
    }
    return (int32_t)ctx;
}

uint32_t osz_err_now_ms(void)
{
    /* 见文件头说明：当前无安全的 tick 源，返回 0 = 未知 */
    return 0u;
}
