#ifndef __SCHED_VIEW_H__
#define __SCHED_VIEW_H__
#include "comm.h"
#include "dlink.h"

/*
 * sched_view.h —— 调度器看任务的唯一窗口（L1 视图层，S3.2）
 *
 * 为什么要它
 * ----------
 * 架构文档 §4.1 点名的反向依赖：`kernel/base/schedule/preemption/src/preemption.c`
 * 直接 `#include "task.h"`，于是 L2 的调度器读写了 L2 任务模块的 TCB 字段
 * （`tsk_priority` / `tsk_state` / `tsk_list_ready`）。这带来两个后果：
 *   1) 改 TCB 布局必须同时审调度器，ABI 与策略被绑死；
 *   2) 调度器知道「任务」有 20 个字段，实际上它只需要 3 个（优先级、状态位、
 *      就绪链节点），多出来的可见面全是风险面。
 *
 * 为什么是「不透明句柄 + 访问器」而不是「把字段重排成一份视图结构」
 * -----------------------------------------------------------------
 * `schedule.S` 通过 `la gp_current_task` / `la gp_new_task` 直接取这两个全局
 * 符号的地址，再对 `0(tcb)`（`tsk_context_pointer`）做 `lw/sw`。也就是说
 * **TCB 首字段偏移与这两个符号的类型都是架构侧硬依赖**，不是可以顺手改的
 * 实现细节。任何「复制一份视图结构体」的方案都得在切换路径上多做一次
 * 拷贝或间接层，正好落在最热的代码上。
 *
 * 因此本层只暴露**句柄**（内部就是 TCB 指针的强转，零开销、零布局假设），
 * 字段语义全部由 `kernel/base/task/src/task_sched_view.c` 一侧的访问器落实。
 * 收益是：调度器再也不知道 TCB 有 `tsk_name`、`tsk_entry` 这些东西；将来
 * TCB 改布局（S3.3 双帧型、S5 栈四区）只改实现侧，`schedule/` 一行不动。
 *
 * 使用约束
 * --------
 *   · 本头文件只声明接口，不 include 任何 task 侧头文件；实现侧反过来
 *     依赖 task.h。依赖方向恒为 schedule → sched_view ← task。
 *   · 句柄仅在「任务仍存活期间」有效。任务被 delete 后句柄不得再使用
 *     （与直接持有 osz_task_t* 的风险等级相同，本层不引入额外保证）。
 *   · 非法句柄一律安全失败：取值返回 `OSZ_SCHED_TID_NONE` / 0，置位与清位
 *     为空操作。**不做 assert** —— 调度器传入的 tid 全部来自自己的就绪队列，
 *     若真出错，assert 会把「行为异常」升级成「整机停机」，现场更难取证。
 *   · 全部接口在关中断区间内被调用（调用方持 SCHEDULE_LOCK），本层不加锁。
 */

/*
 * 调度状态位。
 *
 * 与 task.h 的 `TSK_FLAG_RUNNING(2)` / `TSK_FLAG_READY(4)` 数值必须一致，
 * 否则调度器置的位与任务模块读的位就是两套语义。这层等价关系由宿主机用例
 * `sched_view_states_match_task_flags` 编译期 + 运行期双重锁定，改任意一侧
 * 都会立刻红。
 *
 * 为什么不用 enum：`tsk_state` 是位组合（见 task.h 的 R1 规则），置位/清位
 * 要按位运算，枚举在这里只会诱导 `switch` 精确匹配。
 */
#define OSZ_SCHED_STATE_RUNNING     (0x02u)
#define OSZ_SCHED_STATE_READY       (0x04u)

/* 非法 / 不存在的任务号。用 0xFFFF 而不是 0，避免与 0 号任务混淆。 */
#define OSZ_SCHED_TID_NONE          ((uint16_t)0xFFFFu)

/* 句柄。定义为不完整类型：调用方可以持有与比较，但看不到任何字段。 */
typedef struct __osz_sched_view_t *osz_sched_ref_t;

/* ---- 取句柄 ---- */

/* tid 越界返回 NULL。 */
osz_sched_ref_t osz_sched_ref_by_tid(uint16_t tid);

/* 就绪队列节点 → 所属任务的句柄（内部即 STRUCT_ENTRY）。node 为 NULL 返回 NULL。 */
osz_sched_ref_t osz_sched_ref_of_ready_node(osz_list_t *ready_node);

/* 「下一个要跑的任务」——schedule.S 的 gp_new_task，只读视图。 */
osz_sched_ref_t osz_sched_next_ref(VOID);

/* ---- 读 ---- */

/* 当前正在跑的任务号；与 osz_get_current_tid 同义，走视图层出去。 */
uint16_t osz_sched_current_tid(VOID);

/*
 * 调度启动所需的两个内置任务（idle / app_main）。
 *
 * 为什么不直接在调度器里调 osz_create_idle_task：那两个接口的参数是
 * `osz_task_params_t`，属于任务模块的私有参数结构。调度器一旦看到它，
 * 「调度器不知道 TCB 长什么样」这个隔离就漏了一个口子 —— 参数结构改字段，
 * 调度器依旧要跟着改。这里只暴露「建哪两个任务」这件事本身。
 */
uint32_t osz_sched_create_idle_task(uint16_t *tid);
uint32_t osz_sched_create_app_task(uint16_t *tid);

/* NULL 或越界句柄返回 OSZ_SCHED_TID_NONE。 */
uint16_t osz_sched_tid_of(osz_sched_ref_t ref);
BOOL     osz_sched_ref_is_valid(osz_sched_ref_t ref);

/* 生效优先级（不是基础优先级）：调度器入队用的键就是它。 */
uint32_t osz_sched_priority_of(osz_sched_ref_t ref);

/* 状态位组合，按位判断，禁止精确匹配。 */
uint32_t osz_sched_state_of(osz_sched_ref_t ref);

/* 就绪链表节点，交给 pri_queue_enqueue / pri_queue_dequeue 使用。 */
osz_list_t *osz_sched_ready_node(osz_sched_ref_t ref);

/* ---- 写 ---- */

VOID osz_sched_state_set(osz_sched_ref_t ref, uint32_t bits);
VOID osz_sched_state_clr(osz_sched_ref_t ref, uint32_t bits);

/*
 * 指定下一个要切进去的任务（写 gp_new_task）。
 *
 * 为什么必须由本层来写而不是把 gp_new_task 暴露给调度器：schedule.S 对它做
 * `la` + `lw + sw`，符号类型必须保持 `osz_task_t *`。调度器只交句柄，符号
 * 形状由任务模块独占维护。
 */
VOID osz_sched_set_next(osz_sched_ref_t ref);

#endif
