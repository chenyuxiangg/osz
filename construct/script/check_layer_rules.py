#!/usr/bin/env python3
"""check_layer_rules.py —— 分层红线的机器可查部分（S3.2）

为什么需要它
------------
架构文档 §4.1 的规则是"文字约束"：L2 的调度器不得 include 上层头文件、不得
直接读写任务的私有结构。这类约束靠 code review 保不住 —— S3.2 之前
`preemption.c` 里就有 6 处 `tsk_` 直访，它们能编译、能跑、测试全绿，只有
"下一次改 TCB 布局"时才会以最难查的方式爆出来。

所以把规则写成可执行的检查，并把失败信息写成"该怎么改"，而不是只报个行号。

规则（当前只覆盖 S3.2 声明的那条）
----------------------------------
目标：`kernel/base/schedule/` 是调度策略（L2），它只允许经 L1 视图
`kernel/comm/include/sched_view.h` 看任务。

  R1  C 源码不得 `#include "task.h"`（也不许 `<task.h>`）；
  R2  C 源码不得出现 `tsk_` 标识符 —— 即不得直访 TCB 字段；
  R3  C 源码不得出现 `osz_task_t` / `g_tasks` / `gp_new_task` / `gp_current_task`
      —— 这些是任务模块的私有符号，调度器一律走视图访问器；
  R4  C 源码不得出现 `mepc` / `mstatus` —— 架构寄存器属于 arch 层；
  R5  .S 源码同样不得 `#include "task.h"`、不得出现 `tsk_`/`g_tasks`；
      但 **允许** `mepc` / `mstatus`：`schedule.S` 就是 arch 约定的上下文
      切换点，保存/恢复 CSRs 是它的本职。这是唯一一处显式豁免，
      豁免理由写在这里，避免以后有人"顺手"把规则改成全目录一刀切。

注释先剥掉再查（`/* */`、`//`、`.S` 的 `#` 与 `/* */`），否则解释性注释里
提到 `tsk_state` 就会被误判 —— 规则针对的是代码，不是文字。

用法
----
    python3 construct/script/check_layer_rules.py            # 查全部规则
    python3 construct/script/check_layer_rules.py -v         # 打印扫描范围

退出码：0 通过；1 有违规（逐条打印文件:行 + 规则 + 修复建议）。
"""

import argparse
import os
import re
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

# 扫描范围。只列目录，文件名后缀决定适用哪组规则。
SCAN_DIRS = [os.path.join("kernel", "base", "schedule")]

C_SUFFIXES = (".c", ".h")
ASM_SUFFIXES = (".S", ".s", ".asm")

# 规则表： (规则名, 正则, 适用后缀, 修复建议)
# 正则用 \b 卡边界，避免 `tsk_list` 之类被 `tsk_` 之外的词误伤。
RULES_C = [
    ("R1", re.compile(r'^\s*#\s*include\s*[<"]task\.h[>"]', re.M),
     "改为 #include \"sched_view.h\"，经 L1 视图访问任务"),
    ("R2", re.compile(r'\btsk_[A-Za-z0-9_]*'),
     "改用 sched_view 访问器：优先级 osz_sched_priority_of()、"
     "状态 osz_sched_state_of()/state_set()/state_clr()、"
     "就绪节点 osz_sched_ready_node()"),
    ("R3", re.compile(r'\b(osz_task_t|g_tasks|gp_new_task|gp_current_task)\b'),
     "任务模块私有符号不得直访：用 osz_sched_ref_by_tid() 取句柄，"
     "切换目标用 osz_sched_set_next()，当前任务用 osz_sched_current_tid()"),
    ("R4", re.compile(r'\b(mepc|mstatus)\b'),
     "架构寄存器属于 arch 层，调度策略不得触碰（CSR 读写只在 arch/riscv 与 *.S）"),
]

RULES_ASM = [
    ("R1", re.compile(r'^\s*#\s*include\s*[<"]task\.h[>"]', re.M),
     "改为 #include \"sched_view.h\"，经 L1 视图访问任务"),
    ("R5", re.compile(r'\b(tsk_[A-Za-z0-9_]*|g_tasks)\b'),
     "汇编只允许经视图交接：请让 C 侧用 osz_sched_set_next() 写好 gp_new_task，"
     "汇编侧只读该符号；TCB 字段偏移不得出现在调度汇编里"),
]

# 这些路径即使落在 SCAN_DIRS 下也必须跳过（产物/备份目录）。
SKIP_DIR_NAMES = {"build", "build-test", "__pycache__", ".git"}


def strip_c_comments(text):
    """剥掉 C/H 的 /* */、// 注释，保留换行数（行号仍然准确）。"""
    out = []
    i, n = 0, len(text)
    while i < n:
        if text.startswith("/*", i):
            end = text.find("*/", i + 2)
            end = n if end < 0 else end + 2
            out.append("\n" * text.count("\n", i, end))
            i = end
        elif text.startswith("//", i):
            end = text.find("\n", i)
            end = n if end < 0 else end
            out.append("")
            i = end
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def strip_asm_comments(text):
    """剥掉 .S 的行注释（# 到行尾，但不误伤 #include/#define）与 /* */ 块注释。

    `#` 在汇编里既是注释符也是预处理指令前缀，因此只在行首（允许前导空白）
    的 `#include` / `#define` / `#if` 等指令处保留，其余 `#` 之后全剥。
    """
    text = strip_c_comments(text)
    out = []
    for line in text.split("\n"):
        stripped = line.lstrip()
        if stripped.startswith("#"):
            # 预处理指令：只认识 include/define/if/ifdef/ifndef/else/endif/undef/error
            if re.match(r'#\s*(include|define|if|ifdef|ifndef|else|endif|elif|undef|error)\b',
                        stripped):
                out.append(line)
            else:
                out.append("")
        else:
            out.append(line)
    return "\n".join(out)


def iter_sources(dirs):
    for d in dirs:
        absdir = os.path.join(REPO_ROOT, d)
        if not os.path.isdir(absdir):
            continue
        for root, subdirs, files in os.walk(absdir):
            subdirs[:] = [s for s in subdirs if s not in SKIP_DIR_NAMES]
            for f in sorted(files):
                if f.endswith(C_SUFFIXES) or f.endswith(ASM_SUFFIXES):
                    yield os.path.join(root, f)


def main():
    ap = argparse.ArgumentParser(description="OSZ 分层红线检查（schedule 去 task.h）")
    ap.add_argument("-v", "--verbose", action="store_true", help="打印扫描到的文件与规则表")
    args = ap.parse_args()

    if args.verbose:
        print(f"[layer-rules] repo={REPO_ROOT}")
        print(f"[layer-rules] 扫描目录: {', '.join(SCAN_DIRS)}")
        print(f"[layer-rules] C  规则: {[r[0] for r in RULES_C]}")
        print(f"[layer-rules] ASM 规则: {[r[0] for r in RULES_ASM]}（mepc/mstatus 显式豁免）")

    violations = []
    scanned = 0
    for path in iter_sources(SCAN_DIRS):
        rel = os.path.relpath(path, REPO_ROOT)
        with open(path, encoding="utf-8", errors="replace") as fh:
            raw = fh.read()

        is_asm = path.endswith(ASM_SUFFIXES)
        code = strip_asm_comments(raw) if is_asm else strip_c_comments(raw)
        rules = RULES_ASM if is_asm else RULES_C
        scanned += 1

        for rule_id, pattern, hint in rules:
            for m in pattern.finditer(code):
                line_no = code.count("\n", 0, m.start()) + 1
                # 取引爆行原文（剥注释后的代码行），便于直接定位
                line_start = code.rfind("\n", 0, m.start()) + 1
                line_end = code.find("\n", m.start())
                snippet = code[line_start:line_end if line_end >= 0 else len(code)].strip()
                violations.append((rel, line_no, rule_id, m.group(0), snippet, hint))

    if violations:
        print("\n\033[31m[layer-rules] FAIL\033[0m — schedule/ 违反分层红线：")
        for rel, line_no, rule_id, token, snippet, hint in violations:
            print(f"\n  {rel}:{line_no}  [{rule_id}] 命中 `{token}`")
            print(f"      代码: {snippet}")
            print(f"      修法: {hint}")
        print(f"\n共 {len(violations)} 处违规（扫描 {scanned} 个文件）。")
        return 1

    print(f"[layer-rules] PASS — {scanned} 个文件未违反 schedule/ 分层红线"
          f"（无 task.h / 无 tsk_ / 无 mepc·mstatus 于 C 侧）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
