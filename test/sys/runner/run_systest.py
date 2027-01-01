#!/usr/bin/env python3
"""板上系统级测试的宿主侧 runner。

职责边界（刻意保持很薄）：
  1) 把测试镜像跑起来（本机 wasm 仿真平台 / QEMU virt 二选一）；
  2) 收集 console 字节流，按 `[SZTEST] v1` 行协议解析成结构化结果；
  3) 产出 result.json + junit.xml，并用进程退出码表达结论。

它不认识任何用例，也不做任何断言判断——判定只发生在板上。

用法：
    python3 test/sys/runner/run_systest.py \
        --backend sim \
        --elf build-test/targets/qemu_virt/test/target_qemu_test

    python3 test/sys/runner/run_systest.py --backend qemu --elf <elf> \
        --qemu qemu-system-riscv32

退出码：0 全通过；1 有 FAIL/CRASH/SKIP 之外的不通过；2 runner 自身或环境问题。
"""

from __future__ import annotations

import argparse
import json
import os
import re
import select
import shutil
import subprocess
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import List, Optional

REPO_ROOT = Path(__file__).resolve().parents[3]

SUITE_START = re.compile(r"^\[SZTEST\] v(\d+) suite_start total=(\d+)(?: board=(\S+))?")
CASE_BEGIN = re.compile(r"^\[SZTEST\] case_begin (\S+)")
CASE_END = re.compile(r"^\[SZTEST\] case_end (\S+) (\w+) ms=(\d+) asserts=(\d+)")
ASSERT_FAIL = re.compile(r'^\[SZTEST\] assert_fail (.+?):(\d+) "(.*)"$')
ASSERT_DETAIL = re.compile(
    r"^\[SZTEST\] assert_detail (.+?):(\d+) expect=(0x[0-9a-fA-F]+|\d+) actual=(0x[0-9a-fA-F]+|\d+)"
)
CASE_SKIP = re.compile(r"^\[SZTEST\] case_skip (\S+)(?: \"(.*)\")?")
SUITE_END = re.compile(
    r"^\[SZTEST\] suite_end pass=(\d+) fail=(\d+) crash=(\d+) skip=(\d+) ms=(\d+)"
)
SENTINEL = re.compile(r"^\[SZTEST\] sentinel (OK|FAILED)$")
TAIL_FAILS = re.compile(r"^\[SZTEST\] end fails=(\d+)")


@dataclass
class Failure:
    file: str = ""
    line: int = 0
    expr: str = ""
    expect: Optional[str] = None
    actual: Optional[str] = None


@dataclass
class Case:
    name: str
    status: str = "UNKNOWN"
    ms: int = 0
    asserts: int = 0
    expect_fail: bool = False
    failures: List[Failure] = field(default_factory=list)

    @property
    def xfail(self) -> bool:
        """标了 expect_fail 且确实失败：预期之内，不算门禁失败。"""
        return self.expect_fail and self.status in ("FAIL", "CRASH")

    @property
    def xpass(self) -> bool:
        """标了 expect_fail 却通过：缺陷可能已修，必须回来摘标记。"""
        return self.expect_fail and self.status == "PASS"


@dataclass
class Suite:
    protocol: int = 0
    total: int = 0
    board: str = ""
    pass_: int = 0
    fail: int = 0
    crash: int = 0
    skip: int = 0
    ms: int = 0
    sentinel: str = ""
    cases: List[Case] = field(default_factory=list)


def parse_console(text: str) -> Suite:
    suite = Suite()
    current: Optional[Case] = None
    for raw in text.splitlines():
        line = raw.strip().replace("\r", "")
        # shell 提示符会和日志挤在同一行（"OSZ$ [SZTEST] ..."），先切到协议起点
        idx = line.find("[SZTEST]")
        if idx < 0:
            continue
        line = line[idx:]
        m = SUITE_START.match(line)
        if m:
            suite.protocol = int(m.group(1))
            suite.total = int(m.group(2))
            suite.board = m.group(3) or ""
            continue
        m = CASE_BEGIN.match(line)
        if m:
            current = Case(name=m.group(1))
            rest = line[m.end():].strip()
            current.expect_fail = rest.startswith("expect_fail")
            suite.cases.append(current)
            continue
        m = CASE_END.match(line)
        if m:
            name, status, ms, asserts = m.group(1), m.group(2), int(m.group(3)), int(m.group(4))
            if current is None or current.name != name:
                current = Case(name=name)
                suite.cases.append(current)
            current.status = status
            current.ms = ms
            current.asserts = asserts
            continue
        m = ASSERT_FAIL.match(line)
        if m and current is not None:
            current.failures.append(Failure(file=m.group(1), line=int(m.group(2)), expr=m.group(3)))
            continue
        m = ASSERT_DETAIL.match(line)
        if m and current is not None and current.failures:
            current.failures[-1].expect = m.group(3)
            current.failures[-1].actual = m.group(4)
            continue
        m = CASE_SKIP.match(line)
        if m and current is not None:
            current.status = "SKIP"
            continue
        m = SUITE_END.match(line)
        if m:
            suite.pass_ = int(m.group(1))
            suite.fail = int(m.group(2))
            suite.crash = int(m.group(3))
            suite.skip = int(m.group(4))
            suite.ms = int(m.group(5))
            continue
        m = SENTINEL.match(line)
        if m:
            suite.sentinel = m.group(1)
            continue
    return suite


# ----------------------------- backends -------------------------------------

def run_sim(elf: Path, timeout: int, extra_env: dict, budget: int) -> tuple[int, str, str]:
    runner = REPO_ROOT / "tools/sim/run_on_platform.mjs"
    if not runner.exists():
        raise RuntimeError(f"找不到仿真平台 runner: {runner}")
    env = dict(os.environ)
    env.setdefault("RISCV_PREFIX", "[SZTEST] end")
    env.update(extra_env)
    # 第二个位置参数是指令预算。sim 的虚拟时钟按「1 条指令 = 1ns」推进
    # （build-rsim crates/kernel/src/m12_engine: INSTRUCTION_COST_PS =
    # TIME_QUANTUM_PS / QUANTUM_INSTR_QUOTA = 1ns），所以客态每 1ms 睡眠
    # 就要烧掉 100 万条指令。默认 30M 条 ≈ 30ms 客态时间，套件一旦超过
    # 这个量就会「预算耗尽」退出，表现和卡死一模一样 —— 必须能调。
    proc = subprocess.run(
        ["node", str(runner), str(elf), str(budget)],
        cwd=str(REPO_ROOT),
        env=env,
        capture_output=True,
        timeout=timeout,
    )
    return proc.returncode, proc.stdout.decode("utf-8", "replace"), proc.stderr.decode("utf-8", "replace")


def run_qemu(elf: Path, timeout: int, qemu: str, extra_env: dict) -> tuple[int, str, str]:
    exe = shutil.which(qemu) or (qemu if Path(qemu).is_file() else None)
    if exe is None:
        raise RuntimeError(
            "找不到 qemu-system-riscv32。仓库 tools/qemu 尚未解压，或本机未安装；"
            "可先用 --backend sim 跑同一份 ELF。"
        )
    # QEMU 不会自己退出：测试镜像打完哨兵就空转，直接 subprocess.run(capture_output)
    # 只能等到整体超时（曾经恒超 180s）。这里改成流式读 console，见到哨兵/收尾行
    # 就主动结束 QEMU，剩余字节不再等待。
    proc = subprocess.Popen(
        [str(exe), "-machine", "virt", "-bios", "none", "-kernel", str(elf), "-nographic"],
        cwd=str(REPO_ROOT),
        env={**os.environ, **extra_env},
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        bufsize=0,
    )
    # 关键：不能对 proc.stdout 用阻塞 readline()。裸机镜像偶尔会「哑住」
    # （console 出了最后一行就再也不吐字节，QEMU 进程却还活着），此时
    # readline() 永不返回，deadline 那行检查根本执行不到 —— 这正是
    # --backend qemu 曾经恒超时的真正原因。改成 select 多路等待 + 增量读，
    # 让超时能真正生效，并把「哑住」变成可诊断的信息。
    deadline = time.time() + timeout
    buf = bytearray()
    err_buf = bytearray()
    grace = -1  # 见到 "[SZTEST] end fails=N" 后最多再读几行（哨兵紧随其后）
    stopped_by = ""  # sentinel / grace / eof / timeout
    out_fd = proc.stdout.fileno()
    err_fd = proc.stderr.fileno()
    open_fds = {out_fd, err_fd}
    pending = ""  # 跨 chunk 的半行
    try:
        while True:
            remaining = deadline - time.time()
            if remaining <= 0:
                # 不能在这里直接 raise：跳过 finally 之后的收尾代码，已读到的
                # console 会全部丢失，只剩「超时」两个字无从判断。统一走 break，
                # 由收尾段打印现场后再抛异常。
                stopped_by = "timeout"
                break
            if not open_fds:
                stopped_by = "eof"
                break
            ready, _, _ = select.select(list(open_fds), [], [], min(remaining, 0.5))
            if not ready:
                if proc.poll() is not None:
                    # 子进程已退出但管道里有未清空的数据：下一轮 select 会立刻可读
                    continue
                continue
            for fd in ready:
                try:
                    chunk = os.read(fd, 65536)
                except OSError:
                    chunk = b""
                if not chunk:
                    open_fds.discard(fd)  # 这一路 EOF
                    continue
                if fd == err_fd:
                    err_buf += chunk
                    continue
                buf += chunk
                pending += chunk.decode("utf-8", "replace")
                *lines, pending = pending.split("\n")
                for raw_line in lines:
                    text = raw_line.replace("\r", "").strip()
                    if SENTINEL.match(text):
                        stopped_by = "sentinel"
                        break
                    if grace >= 0:
                        grace -= 1
                        if grace < 0:
                            stopped_by = "grace"
                            break
                    elif TAIL_FAILS.match(text):
                        grace = 2
                if stopped_by:
                    break
            if stopped_by:
                break
    finally:
        if proc.poll() is None:
            proc.kill()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            pass
        for f in (proc.stdout, proc.stderr):
            try:
                if f:
                    f.close()
            except OSError:
                pass
    # 收尾时把最后一段「没有换行符的半行」也当作一行来判哨兵：console 里
    # "[SZTEST] sentinel OK" 之后没有 \n 时，它只会留在 pending 里，永远进不了
    # lines，于是明明跑完了却被判超时（曾出现 30 次里 2 次）。
    # 注意：buf 里已经有这半行的原始字节，这里只做匹配，不要再往 buf 里追加。
    if pending and pending.strip():
        if not stopped_by and SENTINEL.match(pending.replace("\r", "").strip()):
            stopped_by = "sentinel"
        pending = ""
    raw_text = buf.decode("utf-8", "replace")
    if stopped_by == "timeout":
        # 超时也要把现场交出去：以前这里直接抛异常，已读到的 console 全丢，
        # 结果只能看到「超时」两个字，无法判断是跑完没被识别还是真的卡住。
        tail = raw_text.strip().splitlines()[-3:] or [""]
        print("[runner] 超时前的最后几行 console：", file=sys.stderr)
        for line in tail:
            print(f"[runner]   {line[:160]}", file=sys.stderr)
        raise subprocess.TimeoutExpired(str(exe), timeout, output=raw_text.encode("utf-8"))
    tail = raw_text.strip().splitlines()[-1:] or [""]
    if stopped_by == "eof" and not SENTINEL.match(tail[0].strip()):
        # 进程自己退了却没打哨兵：把最后一行留在 stderr，便于判读
        print(
            f"[runner] QEMU 已退出但console 无 sentinel（最后一帧: {tail[0][:120]}）",
            file=sys.stderr,
        )
    return proc.returncode or 0, raw_text, err_buf.decode("utf-8", "replace")


# ----------------------------- reporting ------------------------------------

def write_outputs(out_dir: Path, suite: Suite, meta: dict, raw: str) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "console.log").write_text(raw, encoding="utf-8")

    result = {
        "schema": 1,
        "runner": meta,
        "board": suite.board,
        "suite": {
            "total": suite.total,
            "pass": suite.pass_,
            "fail": suite.fail,
            "crash": suite.crash,
            "skip": suite.skip,
            "ms": suite.ms,
            "sentinel": suite.sentinel,
        },
        "cases": [
            {
                "name": c.name,
                "status": c.status,
                "ms": c.ms,
                "asserts": c.asserts,
                "failures": [f.__dict__ for f in c.failures],
            }
            for c in suite.cases
        ],
    }
    (out_dir / "result.json").write_text(json.dumps(result, indent=2, ensure_ascii=False), encoding="utf-8")

    total = suite.total or len(suite.cases)
    bad = suite.fail + suite.crash
    lines = [
        f'<?xml version="1.0" encoding="UTF-8"?>',
        f'<testsuite name="osz-systest-{suite.board or "board"}" tests="{total}" '
        f'failures="{bad}" skipped="{suite.skip}" time="{suite.ms / 1000.0:.3f}">',
    ]
    for c in suite.cases:
        lines.append(f'  <testcase classname="osz.systest" name="{c.name}" time="{c.ms / 1000.0:.3f}">')
        if c.status in ("FAIL", "CRASH"):
            msg = c.failures[0].expr if c.failures else c.status
            body = "\n".join(
                f'{f.file}:{f.line} "{f.expr}" expect={f.expect} actual={f.actual}' for f in c.failures
            )
            lines.append(f'    <failure message="{escape_xml(msg)}">{escape_xml(body)}</failure>')
        elif c.status == "SKIP":
            lines.append("    <skipped />")
        lines.append("  </testcase>")
    lines.append("</testsuite>")
    (out_dir / "junit.xml").write_text("\n".join(lines) + "\n", encoding="utf-8")


def escape_xml(s: str) -> str:
    return (
        s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;").replace('"', "&quot;")
    )


def main() -> int:
    ap = argparse.ArgumentParser(description="OSZ 板上系统级测试 runner")
    ap.add_argument("--backend", choices=["sim", "qemu"], default="sim")
    ap.add_argument("--elf", required=True, help="测试镜像 ELF 路径")
    ap.add_argument("--qemu", default="qemu-system-riscv32", help="qemu 可执行文件或绝对路径")
    ap.add_argument("--out", default="build-test/systest-out", help="结果输出目录")
    ap.add_argument("--timeout", type=int, default=180, help="整体超时（秒）")
    ap.add_argument(
        "--sim-budget",
        type=int,
        default=120_000_000,
        help=(
            "sim 后端的指令预算。sim 的虚拟时钟按 1 条指令 = 1ns 推进，"
            "客态每 1ms 睡眠要烧 100 万条指令；默认 120M ≈ 120ms 客态时间。"
        ),
    )
    ap.add_argument("--allow-skip", action="store_true", help="SKIP 不算失败")
    args = ap.parse_args()

    elf = Path(args.elf)
    if not elf.is_absolute():
        elf = (REPO_ROOT / elf).resolve()
    if not elf.exists():
        print(f"[runner] ELF 不存在: {elf}", file=sys.stderr)
        return 2

    out_dir = Path(args.out)
    if not out_dir.is_absolute():
        out_dir = (REPO_ROOT / out_dir).resolve()

    started = time.time()
    try:
        if args.backend == "sim":
            rc, out, err = run_sim(elf, args.timeout, {}, args.sim_budget)
        else:
            rc, out, err = run_qemu(elf, args.timeout, args.qemu, {})
    except subprocess.TimeoutExpired as exc:
        # 超时也把已读到的 console 落盘：不落盘就只能看到「超时」，
        # 无从判断是跑完没被识别、还是真的停在某个用例中间。
        partial = exc.output or b""
        if isinstance(partial, bytes):
            partial = partial.decode("utf-8", "replace")
        if partial:
            out_dir.mkdir(parents=True, exist_ok=True)
            (out_dir / "console.log").write_text(partial, encoding="utf-8")
            print(f"[runner] 超时现场已写 {out_dir / 'console.log'}", file=sys.stderr)
            # 能解析出多少个用例就报多少，便于一眼看出停在哪
            partial_suite = parse_console(partial)
            if partial_suite.cases:
                last = partial_suite.cases[-1]
                print(
                    f"[runner] 已完成 {len(partial_suite.cases)} 个用例，"
                    f"最后一个 {last.name} -> {last.status}",
                    file=sys.stderr,
                )
        print(f"[runner] 超时 {args.timeout}s", file=sys.stderr)
        return 2
    except RuntimeError as exc:
        print(f"[runner] {exc}", file=sys.stderr)
        return 2

    raw = out
    if err:
        print(err, file=sys.stderr, end="")

    suite = parse_console(raw)
    # sim 后端跑完一轮却没有 sentinel，最可能是「指令预算耗尽」而不是真卡死：
    # sim 的虚拟时钟按 1 条指令 = 1ns 推进，预算不够时进程会正常退出、console
    # 停在半行，和第 3 节描述的真卡死长得一模一样。这里把两种情形分开。
    if args.backend == "sim" and suite.sentinel == "":
        m = re.search(r"执行 (\d+) 条", err or "")
        used = int(m.group(1)) if m else None
        if used is not None and used >= args.sim_budget:
            print(
                f"[runner] sim 指令预算耗尽（{used}/{args.sim_budget} 条 ≈ "
                f"{args.sim_budget / 1e6:.0f}ms 客态时间）：这不是卡死，是预算太小。\n"
                f"[runner] 调大预算重跑，例如 --sim-budget {args.sim_budget * 2}",
                file=sys.stderr,
            )
    meta = {
        "backend": args.backend,
        "elf": str(elf),
        "host_rc": rc,
        "host_elapsed_s": round(time.time() - started, 3),
    }
    write_outputs(out_dir, suite, meta, raw)

    # 判定：必须有 sentinel 且失败数为 0，才算这套跑完整了
    if suite.sentinel == "":
        print("[runner] 控制台里没有 sentinel：套件没跑完（可能早期 trap/超时）", file=sys.stderr)
        print(f"[runner] 原始输出已写 {out_dir / 'console.log'}", file=sys.stderr)
        return 2

    # XFAIL/XPASS 折算：
    #   标了 expect_fail 的用例失败 → XFAIL，不计门禁失败（已知缺陷，等阶段修复）
    #   标了 expect_fail 的用例通过 → XPASS，**计门禁失败**（缺陷已修，必须摘标记）
    xfail = [c for c in suite.cases if c.xfail]
    xpass = [c for c in suite.cases if c.xpass]
    real_fail = [c for c in suite.cases if c.status in ("FAIL", "CRASH") and not c.expect_fail]
    bad = (len(real_fail) + len(xpass)
           + (0 if args.allow_skip else suite.skip))

    for c in suite.cases:
        mark = {"PASS": "✓", "FAIL": "✗", "CRASH": "✗", "SKIP": "-"}.get(c.status, "?")
        if c.xfail:
            label, mark = "XFAIL", "x"
        elif c.xpass:
            label, mark = "XPASS", "!"
        else:
            label = c.status
        print(f"  {mark} {c.name:<32} {label:<6} asserts={c.asserts} ms={c.ms}")
        for f in c.failures[:3]:
            print(f"      {f.file}:{f.line} \"{f.expr}\" expect={f.expect} actual={f.actual}")

    print(
        f"[runner] total={suite.total} pass={suite.pass_} fail={suite.fail} "
        f"crash={suite.crash} skip={suite.skip} xfail={len(xfail)} xpass={len(xpass)} "
        f"ms={suite.ms} -> {out_dir}"
    )
    if xfail:
        print(f"[runner] {len(xfail)} 条用例为已知缺陷复现（XFAIL），修复后请移除 "
              f"TC_LIFECYCLE_EXPECTED_FIX 标记：" + ", ".join(c.name for c in xfail))
    for c in xpass:
        print(f"[runner] {c.name} 已通过，但标记仍为 expect_fail —— "
              f"说明缺陷已修复，请移除该用例的 TC_LIFECYCLE_EXPECTED_FIX", file=sys.stderr)

    return 0 if bad == 0 and suite.sentinel == "OK" else 1


if __name__ == "__main__":
    sys.exit(main())
