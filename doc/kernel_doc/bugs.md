# 说明

* Bxxx: Bug id
* Dxxx: 设计改进点id
* Qxxx: 待解决的问题（非bug）id

## 2025.11.8

1. [B001]`osz_msleep` 函数延时不准问题，比如 `osz_msleep(20)` 并不是真正的延时20ms;

> a. 已解决。-- 2025.11.12

2. [B002]任务运行结束return时无法正确处理逻辑，比如任务体return时，会进入到`inner_task_exit`函数，该函数处理完逻辑后是否应该调度？

> a. `inner_task_exit`中会调用`osz_task_delete`，该函数中会调度

## 2025.11.9

3. [B003]任务无法销毁

> a. 原因是传入`inner_task_exit`的参数(task_id)不正确，修改为获取当前任务的task_id -- 2025.11.12

5. 吐槽一下：AI写的ST是真的拉胯，还是得自己动手呀...

## 2025.11.12

6. [D001]任务栈应该设计为“自动申请”或者“用户手动传入”;
7. [D002]所有异常分支（直接return的地方）都应该增加调试手段，比如打印；

## 2025.11.13

8. [B004]带延时的`osz_sem_pend`函数处理有异常，函数状态会被置为0xc，且无法被加入就绪队列；

> a. 原因是待延时的`osz_sem_pend`函数既会将任务挂载到sem的pending列表，也会将任务挂载到sortlink的block列表。当超时唤醒时，由于pending链表和ready链表共用同一个结构体（互斥），且pending链表已经被挂载到sem上，所以无法将ready链表加入就绪队列，导致任务状态虽然被置为ready，但是无法被调度。-- 2025.11.14
> b. 该bug并未完全解决，当时仅考虑到超时后通过定时器唤醒的场景，并没有考虑`osz_sem_post`优先唤醒任务的场景，因此解决该问题的方法应该是将任务的状态置位为`TSK_FLAG_PENDING` | `TSK_FLAG_BLOCKING`。 -- 2025.11.15

## 2025.11.15

9. [B005]在osz_task_wake函数中增加一行printf打印后出现死机，问题所指的mepc为0；
    
> a. 原因是printf需要占用1024B的栈空间，当任务栈过小时，会导致越界飞踩，通过增大任务栈空间解决该问题；-- 2025.11.15

10.  [Q001]任务栈越界如何检测？场景：顺序越界踩 | 飞踩（比如使用prinf）

## 2025.11.16

11. [B006]为什么sem ST "Test_4_2" 的测试结果会与 "Test_4_1"有差异？

> a. 原因是Test_4_2中使用了`osz_sem_create`接口，接口并未对`osz_ipc_t`结构体首字段`supper`进行初始化，导致调用`osz_sem_pend`接口时返回`SEM_PEND_OBJ_NOT_SEM_ERR`从而跳过等待。-- 2025.11.17

## 2025.11.18

12. [B007]适配时钟后，`test_st_sem_g1.c`中的`Test_1_1: Single Task Semaphore Acquire and Release`用例概率性卡住，卡住时，app_main任务的状态一直为`RUNNING`。

> 该问题由两个异常引起： -- 2025.11.23
> a. 每个中断会执行`is_need_preemp`函数，该函数会从就绪队列取出一个就绪任务进行判定，当取出的任务不是当前任务时就调度，但这存在的问题是所有任务均会被抢占，而无关优先级；
> b. `osz_msleep`函数中主动调度的函数调用`os_schedule`未放置在关中断中，导致概率出现一种情况：当执行完`TASK_INT_UNLOCK(intSave);`后系统如果产生中断并调度走之后，如果该任务超时唤醒了，那它就会继续执行主动调度，而此时任务的状态是`RUNNING`态，`os_schedule`调度时并不会将当前任务置为`READY`态，因此导致当前任务脱离系统的管控，再也无法得到调度，下述为问题代码：

```c
void_t osz_msleep(uint64_t msec)
{
    uint32_t intSave = 0;
    uint64_t tick = (msec * SYSTEM_BASE_FREQ / MS_PER_SECOND) / CYCLES_PER_TICK;
    uint16_t task_id = osz_get_current_tid();
    TASK_INT_LOCK(&intSave);
    TASK_STATUS_CLEAN(task_id, TSK_FLAG_RUNNING);
    TASK_STATUS_SET(task_id, TSK_FLAG_BLOCKING);
    osz_sortlink_t *sl = STRUCT_ENTRY(osz_sortlink_t, list, TASK_LIST(task_id, blocking));
    if (inner_task_sortlink_is_mounted(task_id)) {
        inner_task_delete_sortlink(sl, task_id);
    }
    PSORTLINK_TIMEOUT(sl) = tick;
    inner_task_insert_sortlink(sl);
    TASK_INT_UNLOCK(intSave);
    os_schedule();              // 异常
}
```

## 2025.11.28

1.  [B008]`osz_events_read`函数在被唤醒场景下无法获取到读取到的事件，导致`outter_events`出参异常。

> a. 原因是`osz_events_read`中未在唤醒后对outter_events赋值。-- 2025.11.28

2. [Q002]如果task指定了`EVENT_FLAG_CLEAN`标志，那`osz_event_write`函数是否应该响应该标志？即是否该支持“写清”功能？如果没有写清功能，那事件只唤醒一个任务是否需要支持？

> a. 写清功能不符合实际场景，用户可能希望在响应事件后能够知晓是何种事件触发了任务唤醒，如果写清了，那么将导致唤醒后事件无法获取；
> b. 【WIP】事件只唤醒一个任务可以通过增加一个`EVENT_FLAG_WRITE_ONCE`标志，并在`osz_events_write`函数中增加相应逻辑实现。

3. [B009]写清功能导致事件读取时无法获取事件。

> a. 删除写清判断即可。-- 2025.11.28

4. [B010]当事件pend并被唤醒后，读清功能失效。

> a. 新增唤醒后读清功能。2025.11.28

## 2026.02.23

1. [B011]idle任务第一次被抢占后直接进入task exit函数，导致系统无背景线程，调度异常。

> a. g_is_positive_schechule被定义为BOOL，读取时只需要使用lb即可，使用lw会导致多读数据。

## 2026.12.29

> 来源：架构梳理（`doc/kernel_doc/特性进展与开发计划.md` §4.2）。均为静态阅读定位、尚未跑出失败用例，修复时需先按 TDD 补用例再改。编号顺延 B012。

1. [B012]【S0 已修】静态创建的 IPC 对象被删除后会泄漏池槽，且错误被静默吞掉。

> a. `osz_sem_delete`/`osz_events_delete`/`osz_mutex_delete` 无条件 `osz_free(obj)`，但 `osz_*_init` 返回的是 `g_static_*_grp[i]` 这类静态池地址；`osz_free` 内部 `inner_validate_ptr` 判越界返回 `MEM_BOUNDARY_OVERFLOW_ERR`，而 `osz_free` 返回 `VOID` 且 `(VOID)` 显式忽略错误（`kernel/base/mem/src/mem.c`）。
> b. 同时 `obj_list` 未从 `used_obj_list` 摘除、也未回挂 `free_obj_list`，连删 `OSZ_*_STATIC_MAX_CNT` 次后该模块 `osz_*_init` 全部返回 `ALL_USED`。
> c. 应修于对象底座阶段：delete 只对 `IPC_DYNAMIC_CREATE` 释放堆，其余走 `object retire`。
> d. **实际修法（S0）**：没有按 c 用 `ipc_create_type` 判断，而是新增"静态池登记"——
>    `object_register_pool()` 在三个模块初始化时登记池范围，`object_is_static()`
>    按地址+步长判断，`object_retire()` 据此决定回挂还是交还堆。理由：判断依据应该是
>    "这块内存在哪"，而不是"调用方是怎么创建的"——后者可以被绕过（静态池地址交给
>    `*_create` 之类），前者是物理事实。回归用例 `ipc.delete_static_no_free`。

2. [B013]`osz_sem_create` 未校验出参指针本身。

> a. `kernel/base/ipc/src/sem/sem.c` 用 `if (*outter_obj != NULL)` 判空，`outter_obj == NULL` 时直接解引用；同类 create 接口一致存在该问题。异常分支进入 `exception_handler` 后 `while(1)`，现场无归因信息。

3. [B014]互斥锁优先级继承条件写反，"继承"分支也不真正加锁。

> a. OSZ 中数值小=优先级高（`OSZ_CFG_TASK_PRI_LOWEST=31`，调度取 `pri_queue_get_bitmap_low_bit`）。`kernel/base/ipc/src/mutex/mutex.c` 中锁已被占时判 `if (origin_pri < cur_task_pri)`，成立意味着 pend 者优先级**更低**（本不需要继承），却把 owner 降级到 pend 者优先级并 `return OS_OK`，调用者并未获得锁。
> b. 真正需要的"高优先级 pend 者提升 owner"（`cur_task_pri < origin_pri`）永远走不到，直接进入阻塞分支，优先级反转从未被消除。

4. [B015]`osz_set_task_priotity_by_tid` 修改优先级后不重排就绪队列。

> a. `kernel/base/task/src/task.c` 仅写 `g_tasks[tid].tsk_priority = new_pri`，未操作 `pri_queue`；任务仍留在旧优先级队列里，调度顺序与 `tsk_priority` 不一致。是 B014（优先级继承）实施的直接前置障碍。

5. [B016]delete/detach 对静态与动态对象一视同仁，且 delete 不摘 `used_obj_list`。

> a. `osz_sem_detach`/`osz_mutex_detach` 无条件 `dlink_insert_tail(&module->free_obj_list, ...)`，动态创建的堆对象会被塞进静态池空闲链，下次 `init` 会把堆地址当池槽发出去。
> b. `osz_sem_delete`/`osz_events_delete`/`osz_mutex_delete` 只 `osz_free`，从不 `dlink_del_node(&obj->supper.obj_list)`，`used_obj_list` 留下指向已释放内存的悬垂节点。

6. [B017]【S0 已修】删除/分离带多个等待者的 IPC 时只唤醒第一个等待者。

> a. `sem.c`/`event.c`/`mutex.c` 的 delete/detach 均用 `DLINK_FOREACH(pos, &pend_list)` 遍历，循环体内 `osz_task_wake(tid)` 会把 `pos` 从同一链表摘下，`dlink_del_node` 随即将 `pos->next` 置 NULL，循环条件读到 NULL 立即退出。
> b. 第 2 个及之后的等待者永远停在 PENDING，既不被唤醒也不超时。
> c. **注意**：当前是靠 `dlink_del_node` 置 NULL 的语义"意外兜住"。若先按 struct v2.0.1 把摘链改成自环而不改遍历方式，此循环会变成死循环（`pos->next == pos`）。两者必须同批修。
> d. **实际修法（S0）**：三个 delete 的遍历改为"先取 next 再摘链"（`pos = x->next; while (pos && pos != head) { next = pos->next; ...; pos = next; }`）。这个写法对"置 NULL"和"自环"两种摘链语义都成立，所以 S2 改 dlink 时这里不用再动。
> e. **取证方式值得一提**：修复前跑 `ipc.delete_wakes_all` 不是断言失败，而是**整机挂死到 runner 180 s 超时**——第二个等待者永远不会醒，它在 `WAIT_FOREVER` 上把系统钉住了。这类缺陷用"等断言失败"的直觉去测是测不出来的，只能靠超时兜底。