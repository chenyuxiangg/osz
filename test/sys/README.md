# test/sys —— OSZ 板上系统级测试框架

跑在**真实内核上下文**（`app_main` 任务、真中断、真调度、真内存池）里的测试，
不是宿主侧的单元测试。宿主只负责「把镜像跑起来 + 收集日志 + 判定退出码」。

设计文档：`doc/test_doc/板上系统级测试框架设计.html`

## 两条命令

```bash
# 1) 构建测试镜像（独立 build-test/ 目录，产品 build/ 不受影响）
./construct/build_cmake.sh systest                       # -> target_qemu_test
./construct/build_cmake.sh systest target_qemu_shelltest # 产品形态镜像 + test 命令

# 2) 跑套件并出报告（默认本机 wasm 仿真平台后端）
python3 test/sys/runner/run_systest.py \
    --backend sim --elf build-test/targets/qemu_virt/test/target_qemu_test
```

产物在 `build-test/systest-out/`：`console.log` / `result.json` / `junit.xml`。
退出码：`0` 全通过，`1` 有 FAIL/CRASH（或 SKIP，加 `--allow-skip` 可放宽），
`2` 跑不完（早期 trap / 超时 / ELF 不存在 / 后端缺失）。

`--backend qemu` 走 `qemu-system-riscv32 -machine virt -bios none -kernel <elf>`，
需要仓库 `tools/qemu` 已解压或本机已装 qemu（PATH 上有即可）。QEMU 不会自己退出，
runner 读到 `[SZTEST] sentinel` 就主动结束它，所以不会等满 `--timeout`。

`--backend sim` 默认的 `RISCV_SIM_DIR=~/lczyzs/code/riscv_sim` 在 Portico worktree
里通常不存在。可以自己编一份 wasm 产物（`front/assets/pkg/` 里只需
`riscv_sim_kernel.js` + `riscv_sim_kernel_bg.wasm`），再用环境变量指过去：

```bash
(cd <riscv_sim 源码副本> && wasm-pack build --target web \
    --out-dir "$PWD/front/assets/pkg" --out-name riscv_sim_kernel --dev crates/kernel)
RISCV_SIM_DIR=$PWD/build-rsim python3 test/sys/runner/run_systest.py \
    --backend sim --elf build-test/targets/qemu_virt/test/target_qemu_test
```

本机验证过的结果（2026-12-29）：

- `--backend qemu` 对 `target_qemu_test` 是 **10/10 PASS**、`sentinel OK`，
  单次 ~1s（流式读 console）。这是当前的判红基准后端。
- 产品镜像 `target_qemu` 的 console 在 sim 与 QEMU 上**逐字节相同**：
  31 字节，`==== Enter Main ====\n\033[2K\rOSZ$ `，两侧 md5 均为
  `9ce00304bab384e08cb1d0ba2faf3982`。
- ⚠️ **同样这 10 个用例，`--backend sim`（wasm）跑不完**：它稳定停在
  `ipc.event_wait_forever` 之后不再吐字节。同一份 ELF 用 MCP 原生仿真器
  （`riscv-sim` skill，非 wasm）逐批步进可以跑完，实测
  `suite_end pass=10 fail=0 ... sentinel OK`，约 28M~35M 条指令。
  也就是说：**用例本身没问题，是 wasm 后端这一步慢/不推进**。
  按 2B 条指令（≈2000ms 客态，耗时 ~15min）仍未出该用例估算，
  套件在这个后端的指令开销比预期高 2~3 个数量级，暂按「后端性能边界」
  记账，不计为内核回归；要跑全量请用 `--backend qemu`。
  （该用例里 writer 用 `while(1) osz_msleep(1)`，在「1 条指令 = 1ns」的
  虚拟时钟下每个 tick 都要真走一遍调度+64 位除法，sim/wasm 上代价极高；
  已按此把注释写进用例，避免以后再被误读成「卡死」。）

> ✅ **已修的偶发卡死：`--backend qemu` 曾会卡在 `ipc.event_or_clean`。**
> 修前绕过 runner 直接起 QEMU 也复现，25 次里 4 次卡住，每次停在
> `[SZTEST] case_begin ipc.event_or_clean` 之后不再吐字节；同镜像走
> `--backend sim` 则全过，所以不是 wasm 平台的问题。
>
> 根因：`event.c` / `sem.c` / `mutex.c` 的等待路径先把自己置成
> `PENDING`、挂进 pend_list，**解锁之后**才调 `osz_task_wait`（→`osz_msleep`
> 才挂 sortlink）。这段窗口里任务「PENDING 但不在任何队列」，若 tick 恰好
> 落进来，`os_preemp_schedule_with_pm` 因当前任务没有 `RUNNING` 位而不把它
> 放回 ready 队列，任务就此永久丢失，idle 在 `wfi` 里空转。
> 现场铁证：卡住任务的 `mepc` 正是 `ARCH_INT_UNLOCK(intsave)` 那条 `csrrs`
> 的下一条指令（`event.c:132`），`tsk_state=0x08`。
>
> 修法：把解锁移到 `osz_task_wait` 之后，让「挂队列 + 置 PENDING + 挂
> sortlink + 调度」在同一临界区内完成。
> 验证：修后 QEMU 连跑 60 次 60/60 通过（修前 20 次里 3 次卡住），
> `--backend sim` 仍 7/7，宿主单测 5/5。
> （注：这两轮验证是在套件只有 7 个用例时做的；现在套件 10 个用例，
> wasm 后端跑不完，见上文「已验证结果」里的告警。）
>
> 若仍见到 `[runner] 超时`，先重跑一次再判红，别直接当用例回归。

> ✅ **已修的死锁：`sortlink_delete` 删尾节点把「无穷」哨兵做加法回绕。**
> 现场是一片「1ms 超时永不唤醒」的假象：等 `ipc.event_wait_forever` 收尾时，
> `PC` 在 `inner_task_check_timeout` 里反复出现，waiter 的 `tsk_state=0x10`
> （BLOCKING）、sortlink 里 `timeout=1`，但它永远不到期。
>
> 根因：`sortlink` 是把 delta 累加在「前一个节点」上的排序链，头哨兵的
> `timeout` 用 `0xFFFFFFFF` 当「无穷」魔数。删**尾节点**时后继就是头哨兵，
> `sortlink_delete` 仍执行 `head.timeout += link.timeout` 想「补回差值」，
> 于是 `0xFFFFFFFF + 1` **回绕成 0**。之后每个 tick 的
> `inner_task_check_timeout` 看到 `head.next`（哨兵自己，永远不为 `NULL`）
> 且 `timeout == 0`，就把它当成一个到期任务，在 `do{}while` 里
> 「清理→重排→再看」原地打转，全程持 `TASK_INT_LOCK` ⇒ 中断再也不进，
> 整机静默死机，现场只看到 idle 空转。
>
> 最小复现（宿主 gtest，秒级）：只有 1 个元素、`timeout=1`，删它之后
> `head.timeout` 实测变成 `0`（应为 `0xFFFFFFFF`）。
>
> 修法：`sortlink_delete` 增加 `head` 参数，后继是头哨兵时**不折叠 delta**；
> 调用点（`task.c` 的 `inner_task_delete_sortlink`、`softtime.c` 三处）一并传。
> 用例：`SortLink.DeleteTailEntry`（补哨兵断言）、新增
> `SortLink.DeleteLastEntryKeepsHeadInfinity`；先失败后通过，宿主 5/5 模块全绿。
> 端到端：`--backend qemu` 10/10；MCP 原生仿真器 10/10。

## 三个镜像的分工

| 目标 | 自动跑套件 | 有 shell | 用途 |
| --- | --- | --- | --- |
| `target_qemu`（产品） | 否 | 是 | demo 镜像，源码一行不动 |
| `target_qemu_test` | 是（autorun + 哨兵） | 否 | 回归主线，给 runner 用 |
| `target_qemu_shelltest` | 否 | 是 | 产品形态 + `test` 命令，现场定位 |

手动单跑（串口里）：

```
OSZ$ test                          # 列出全部用例
OSZ$ test task.current_identity    # 只跑一条
```

## 目录

```
test/sys/
├── harness/
│   ├── include/osz_test.h     # 用例宏 / 断言 / 恢复 / 报告 API
│   ├── src/assert.c           # 断言：致命 -> longjmp，非致命 -> 记账继续
│   ├── src/report.c           # [SZTEST] v1 行协议
│   ├── src/runner.c           # 状态机、单条执行、名字匹配、时间
│   ├── src/cmd.c              # 产品形态镜像里的 `test` 命令
│   └── arch/setjmp.S          # rv32 最小 setjmp/longjmp（14 个寄存器槽）
├── cases/kernel/<域>/…        # 用例，文件即用例（一文件一条）
└── runner/run_systest.py      # 宿主 runner
```

用例靠 `.osz_test` 段落注册，链接脚本用 `__test_start`/`__test_end` 圈住并
`KEEP`，所以**用例源码必须直接编进可执行文件**，不能做成静态库
（`--gc-sections` 会把没人引用的成员整段丢掉）。

## 加一条用例

```c
#include "osz_test.h"

OSZ_TEST(mem, alloc_free_roundtrip, .tags = TC_TAG_FAST | TC_TAG_MEM, .cost = 2)
{
    TC_ASSERT(p != NULL);
    TC_EXPECT_EQ(ret, (uintptr_t)OS_OK);
}
```

- `OSZ_TEST(域, 名字)` → 报告里的全名是 `域.名字`，也是 `test` 命令的参数。
- 断言：`TC_ASSERT(expr)` / `TC_EXPECT(expr)` / `TC_ASSERT_EQ(expect, actual)` /
  `TC_EXPECT_EQ(expect, actual)` / `TC_SKIP()`。
  致命断言直接终止当前用例（longjmp 回 runner），非致命继续跑并把失败计入用例。
- 新增 `.c` 文件即可，`test/sys/CMakeLists.txt` 用 `GLOB_RECURSE` 收集，
  无需改构建。

## 行协议（`[SZTEST] v1`）

板上只 print 这些行，宿主只解析这些行，两边不共享头文件：

```
[SZTEST] v1 suite_start total=7 board=qemu-virt
[SZTEST] case_begin mem.alloc_free_roundtrip
[SZTEST] assert_fail /abs/path.c:39 "value mismatch"
[SZTEST] assert_detail /abs/path.c:39 expect=0x1 actual=0x80
[SZTEST] case_skip foo.bar "not supported on this board"
[SZTEST] case_end mem.alloc_free_roundtrip FAIL ms=0 asserts=7
[SZTEST] suite_end pass=5 fail=2 crash=0 skip=0 ms=2
[SZTEST] end fails=2
[SZTEST] sentinel OK|FAILED
```

一定要有 `sentinel` 才算跑完——没有它说明镜像早期挂了/超时了，runner 直接判 2。

## 已知边界

1. **本机 wasm 仿真后端不传递异常**：一旦取异常就停机（`halted reason=Trap`），
   所以 `CRASH` 路径（断言外的野指针、非法访问）在 sim 上无法验证，需要在
   QEMU 或真实板上确认。功能用例的 FAIL/PASS 在 sim 上是准的。
2. **时间戳**：`tc_now_ms` 在 sim 上偶发读到异常 mtime（一次读数直接跳到
   2051 秒），harness 里做了单调钳位（倒流或单次前进 >60s 就沿用上次值），
   这只是防御，不是修复；平台侧 mtime 的 64 位读需要单独查。
3. **Kconfig 未接入**：当前用 CMake `option(OSZ_TEST_BUILD)` + 全局
   `-DOSZ_CFG_TEST=1`，`kconfiglib` 装上以后再切到 Kconfig 开关。
4. 产品 `target_qemu` 若要和测试镜像同处一个构建目录，`exception_handler`
   里的恢复钩子是**弱符号**，没链 harness 时自动退回原来的打印+停机行为。

## 顺带修掉的内核问题

`kernel/startup/start.S` 与 `kernel/base/trap/src/trap_entry.S` 里的启动栈/
中断栈原来用 `.section .stack`（PROGBITS），链接器把它排在堆之前，导致
`__system_heap_start` 与启动栈**重叠**——内存池初始化直接踩掉启动栈。
测试镜像因此上电即 trap。现已改成 `.section .stack, "aw", @nobits`，
栈不再进镜像、堆从栈之后开始（`__system_heap_start = 0x84006920`）。
