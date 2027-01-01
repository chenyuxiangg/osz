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
7. [B018]【S1 已修】shell 把 32 bit 错误码存进 8 bit 位域，高位静默丢失。

> a. `kernel/shell/include/shell.h` 里 `shell_err_code` 是 `UINT32 shell_err_code : 8`，还与
>    `shell_cur_char` 挤在同一个 8 bit union 里。
> b. 旧约定下所有 `SHELL_*_ERR` 都是 `0x0 | code`（基址为 0，实际只用到低 8 位），所以这个
>    位域**碰巧**够用，缺陷从未显形。
> c. S1.1 把子系统基址改成 `(ss << 16)` 之后立刻暴露：`SHELL_BUFFER_FULL_ERR` 变成
>    `0x000B0001`，存进 8 bit 后截成 `1`，编译器只给 `-Woverflow` 警告，运行期错误码彻底失真。
>    换言之，这个位域一直是个定时炸弹，只是需要一个"错误码变宽"的契机来引爆。
> d. **修法**：把 `shell_err_code` 从 union 里摘出来、改成独立的 `UINT32` 字段；`shell_cur_char`
>    保持 8 bit 且位置不变。两者语义无关，代码里也**从不**同时读取，所以拆开是安全的。
>    比"把位域加宽到 32 bit"更小，也不改变 `shell_cur_char` 的偏移。
> e. **教训**：改错误码宽度这类"看起来只是改常量"的变更，必须全量重编译并**读警告**。
>    `-Woverflow` 是唯一的线索，如果门禁只检查"编译成功"而不看警告，就会带着失真的
>    错误码上线。

8. [B019]【S1 已修】宿主测试框架无法为「纯头文件模块」建目标：链接必失败。

> a. `test/unit/CMakeLists.txt` 的 `add_osz_test` 只在给了 OSZ 源文件时才 `add_osz_host_lib`，
>    但 `target_link_libraries` 无条件链接 `${_lib_name}`，于是纯头文件模块（常量表、宏、
>    只有 inline 的 API）报 `cannot find -losz_host_xxx`。
> b. 这直接卡住了 S1.2 的测法：`OSZ_E` 编解码是纯宏，没有 .c 可测，按旧框架根本编不出用例。
> c. 更隐蔽的一点：`add_osz_test` 的**第一个位置参数是唯一的测试源**，后面全部当 OSZ 源码。
>    把第二个 `.cpp` 传进来会被编进静态库、却**不注册任何用例** —— gtest 照样打印
>    `PASSED`，是彻底静默的假绿。S1.3 一开始就踩了这个坑（`ErrSlot` 全部用例凭空消失）。
> d. **修法**：`_osz_link_libs` 仅在 `_osz_srcs` 非空时包含 `${_lib_name}`；并把这条约束
>    写进 `err/CMakeLists.txt` 的注释，按能力边界拆成两个可执行（`test_err_code` /
>    `test_err_slot`）。
> e. **教训**：gtest 的 `PASSED` 只说明"已注册的用例全过了"，不说明"用例都在"。
>    新增测试后必须核对用例数（`--gtest_list_tests` 或 `RUN` 行数），否则少跑一半也看不出来。

9. [B020]【S1 已修】静态库里的 weak 兜底不按预期被覆盖，导致板上所有错误记在 SYS 名下。

> a. err.c 给注入点（`osz_err_cur_owner` / `osz_err_now_ms`）自带
>    `__attribute__((weak))` 默认实现，板上由 `err_port.c` 提供真实现。
> b. 但两者同属 `libk_comm.a`：链接器拉入 err.o 之后，对这两个符号的引用立刻被
>    **同一个目标文件里的 weak 定义**满足，于是 `err_port.o` 永远不被拉进链接。
> c. 后果极其隐蔽：板上所有错误都记在 SYS 槽，`nm` 显示 `W osz_err_cur_owner`；
>    编译、链接零警告，宿主用例全绿（宿主另有 stub），只有板上行为悄悄错了。
> d. **修法**：err.c **只声明不定义**，产生真正的未定义引用，链接器必须去归档里
>    找 `err_port.o`；宿主测试由 `test/unit/kernel/comm/err/err_host_stub.c` 提供
>    等价实现。修后 `nm` 为 `T osz_err_cur_owner`。
> e. **教训**：静态库里不要把 weak 当"可覆盖的默认实现"。要可覆盖就用函数指针
>    显式注册，或者把兜底放到独立的、不会被同库成员满足的位置。验证手段是
>    `nm` 看符号类型（T/W），不是"能编译能跑"。

10. [B021]【S1 已修】公开头文件的宏引用模块内部 STATIC 变量，任何外部使用者都编不过。

> a. `object.h` 的 `CURRENT_RT_CONTEXT`、`FREE_OBJ_NODE`、`MODULE_FREE_LIST_HEAD`
>    直接引用 `object.c` 里的 `STATIC` 变量 `g_rt_context` / `g_modules`。
> b. 宏在头文件里展开，外部 TU 看不到那些 STATIC 变量 —— 一用就报
>    `'g_rt_context' undeclared`。此前恰好只有 `object.c` 自己在用，所以从未暴露。
> c. `err_port.c` 作为第一个外部使用者立刻踩中。
> d. **修法**：改成访问器函数 `object_rt_context()` / `object_free_obj_node()` /
>    `object_module_free_list_head()`，并把越界索引判在函数里。
> e. **教训**："公开宏"只要引用了非公开符号，它就是**假的公开**。宏没有接口边界，
>    编译器也不会替你检查，只能靠"有没有第二个使用者"来发现 —— 这种缺陷会一直
>    潜伏到第一个外部调用者出现的那天。

11. [B022]【S1 已修】softtimer 同一模块内两个错误子码撞号。

> a. `SOFTTIMER_CHECK_PARAMS_NULL_ERR` 与 `SOFTTIMER_DEL_SWT_NOT_USED_ERR` 都是
>    `SOFTTIMER_BASE_ERR | 0x6`。
> b. 子系统号统一之后，跨模块撞号已消除，但**同模块内**子码撞号同样让错误码失去
>    区分度：排障时无法判断是"参数为空"还是"删除的定时器未使用"。
> c. **修法**：`DEL_SWT_NOT_USED` 改为 0x7，新增 `SOFTTIMER_SWT_ID_OVER_ERR` 用 0x8。
> d. **教训**：S1.1 只解决了"跨模块"这一层；子码唯一性是**模块内**的独立问题，
>    需要单独核对。补一条静态检查思路：同一头文件里 `BASE_ERR | 0xNN` 的 NN 不得重复。

12. [B023]【S1.5 已修】shell 命令的 `argc` 语义被两处实现按"含命令名"理解，
    导致 `err` 从未打印过槽、`test` 无法单跑用例。

> a. shell 的 parse 阶段从**命令名之后**开始计数：裸 `err` 传进来是 `argc==0`，
>    `err foo` 是 1（`cmd_err.c` 已实测核对）。
> b. `cmd_err.c` 第一版写成 `if (argc > 1) usage;` 并让用例调 `cmd_func(1, NULL)`——
>    正好落在 usage 分支，于是 `err` 一个槽都没打过，用例却全绿（它只断言了"不崩"）。
> c. `test/sys/harness/src/cmd.c` 的 `tc_cmd_handler` 写成 `argc<=1` 列列表、取
>    `argv[1]`，按新语义永远走"列列表"分支：现场想单跑一条用例拿 FAIL 证据时，
>    得到的是一张用例清单。
> d. **修法**：两处都改为"`argc==0` 无参 / `argv[0]` 是第一个参数"，并补
>    `argv==NULL`、`argv[0]==NULL` 判空；`err` 的渲染抽出 `shell_err_render_slot`
>    以便对输出**逐字断言**，不再让"格式对不对"依赖人眼看 UART。
> e. **教训**：命令回调的 `(argc, argv)` 是一份**跨模块契约**，但没有任何一处
>    把它写进头文件注释，于是每个命令作者各自猜。已把契约写进 `shell.h` 的
>    `shell_err_render_slot` 附近与各命令实现的首段注释。另一个更贵的教训是：
>    **"调用不崩"不是"功能可用"**——第一版用例正是被这个假判据放过的。

13. [B024]【S1.5 已修】`task` 命令不带参数时解引用 NULL，板上直接 load access fault
    把内核打停。

> a. `dfx_get_task_info` 原有逻辑：`argc > 1` 就 return，然后**无条件**
>    `strtoul((const char *)argv[0], NULL, 16)`。
> b. 裸 `task` 进来是 `argc==0 && argv==NULL`，`strtoul(NULL)` 立刻访存越界。
>    实测 QEMU 上 `mcause=0x5`（load access fault），整个系统停摆，用户只是
>    想看一眼任务列表。
> c. 顺带：头文件签名写成"uint8_t 双星 + argv[]"（即三级指针），注册时靠强转才编过，
>    调用方也得跟着转 —— 类型错一层就是在邀请别人解错指针。
> d. **修法**：无参即 `DFX_TASK_ALL_TASK`（列全部，本来就是设计意图）；有参时
>    先判 `argv`/`argv[0]`；签名统一为 `CHAR *argv[]`，与 `CMD_CALLBACK_FUNC` 对齐，
>    去掉强转。补板上用例 `dfx.task_cmd_no_arg_safe`（覆盖 argc=0/1/2 与越界 id），
>    并用回退法验证**先红后绿**：旧实现 CRASH、新实现 PASS。
> e. **教训**：这条缺陷宿主单测永远抓不到（宿主没有 shell、没有 `.osz_cmd` 段，
>    也没有"argv 可能为 NULL"这个真实契约）。命令类接口必须至少有一条**板上**
>    用例真的把命令调一遍，且要覆盖"参数最少"这个最容易越界的形态。

14. [B025]【S1.5 已修】两套构建装配漂移：CMake 产品镜像比 Make 小 8.5 KB，
    `task` 命令在 CMake 镜像里根本不存在。

> a. `construct/cmake/global_var.cmake` 的 `OSZ_KERNEL_MODULES` 漏了
>    `k_dfx` / `k_base_swt` / `k_drv_timer` / `k_base_trap`，而
>    `construct/make/comm.mk` 的 `MODULES_$(OSZ_CFG_*)` 受 Kconfig 控制、四个都在。
>    两份装配表是同一件事的两种写法，没有任何机制保证它们一致。
> b. CMake 侧还少了 `-ffunction-sections -fdata-sections`（链接时却带
>    `--gc-sections`，于是只能整块丢 `.o`，无法按函数粒度回收），以及
>    `-u cmd_node_task` 的等效物（静态命令靠 `.osz_cmd` 段 + KEEP 被发现，但 KEEP
>    只作用于已进入链接的输入节）。
> c. 后果不是"镜像小一点"，而是**两套构建产出的不是一个系统**，而
>    "两套构建 `.text` 一致"这条基线判据会被静默绕过 —— 前几轮提交信息里
>    写的"一致"就是错的。
> d. **修法**：模块表补齐并注明"必须与 comm.mk 一一对应"；C 编译选项补
>    `-ffunction-sections -fdata-sections`；链接选项补 `-Wl,-u,cmd_node_task`。
>    修后两套构建**符号集完全一致**（385 个已定义符号，仅差 make 独有的
>    `_GLOBAL_OFFSET_TABLE_`，源自 make 的 `-fPIC`），`.text` 仍有 0.3 KB 差异，
>    同源。
> e. **教训**：基线判据不能只用"数字相等"。本次改用 `nm --defined-only | sort`
>    的**符号集比对**才发现真实差距是"缺了一整个模块"，而 `.text` 差 8.5 KB
>    只是它的表象。数字相等也可能是"两边都编错了同样的东西"。
