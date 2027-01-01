#!/usr/bin/env python3
"""把 kernel_doc 下的 Markdown 转成与既有设计文档同款的 HTML。

仓库里 20 份设计文档都是手写 HTML，视觉规范集中在 <style> 里。本工具从
err 模块设计文档中抽取这份 <style> 复用，保证生成的文档与它们完全一致；
不引入第二套设计语言，也不依赖任何第三方包。

用法：
    python3 doc/kernel_doc/tools/md2html.py <input.md> [-o <output.html>]
    python3 doc/kernel_doc/tools/md2html.py doc/kernel_doc/特性进展与开发计划.md

支持的 Markdown 子集（够写设计文档用）：
    # / ## / ### 标题、段落、有序与无序列表、表格、围栏代码块、
    引用块（> 开头 → note；含 **注意** 或 B0xx 编号 → redline）、
    水平线（丢弃，章节已由 section 卡片分隔）、
    行内 `code`、**bold**、[text](link)。

约定：
    - 位于文件头部的引用块（> 开头）不渲染，由 --hero-* 参数展示在顶部横幅；
    - 表格里 ❌ / ✅ / ⚠ 开头的单元格渲染成 badge；
    - ## 一级章节渲染成独立 section 卡片并自动生成目录。
"""
import argparse
import html
import pathlib
import re
import sys

# <style> 的规范来源：任取一份既有设计文档即可，这里固定用 err 模块
STYLE_SOURCE = "doc/kernel_doc/err/错误管理模块详细设计.html"

VOID_TAGS = {"meta", "br", "hr", "img", "input", "link", "source"}


def repo_root() -> pathlib.Path:
    """从脚本位置向上找仓库根（含 doc/ 目录的那一层）。"""
    here = pathlib.Path(__file__).resolve()
    for p in here.parents:
        if (p / "doc" / "kernel_doc").is_dir():
            return p
    raise SystemExit("找不到仓库根（doc/kernel_doc 不存在）")


def load_style(root: pathlib.Path) -> str:
    ref = (root / STYLE_SOURCE).read_text(encoding="utf-8")
    return ref[ref.index("<style>"):ref.index("</style>") + len("</style>")]


def inline(t: str) -> str:
    t = html.escape(t, quote=False)
    t = re.sub(r"`([^`]+)`", r"<code>\1</code>", t)
    t = re.sub(r"\*\*([^*]+)\*\*", r"<b>\1</b>", t)
    t = re.sub(r"\[([^\]]+)\]\(([^)]+)\)", r'<a href="\2">\1</a>', t)
    return t


def cells(row: str):
    row = row.strip()
    if row.startswith("|"):
        row = row[1:]
    if row.endswith("|"):
        row = row[:-1]
    return [c.strip() for c in row.split("|")]


def render_cell(c: str) -> str:
    """状态单元格上色；其余走普通行内渲染。"""
    t = c.strip()
    if t.startswith("❌"):
        return f'<td><span class="badge b-risk">{inline(t)}</span></td>'
    if t.startswith("✅"):
        return f'<td><span class="badge b-done">{inline(t)}</span></td>'
    if t.startswith("⚠"):
        return f'<td><span class="badge b-open">{inline(t)}</span></td>'
    return f"<td>{inline(c)}</td>"


def render_table(lines) -> str:
    head = cells(lines[0])
    out = ['<div class="tbl-wrap"><table><thead><tr>']
    out.extend(f"<th>{inline(h)}</th>" for h in head)
    out.append("</tr></thead><tbody>")
    for ln in lines[2:]:
        out.append("<tr>" + "".join(render_cell(c) for c in cells(ln)) + "</tr>")
    out.append("</tbody></table></div>")
    return "".join(out)


LIST_RE = re.compile(r"^(\d+\.|[-*])\s+")


def render_blocks(lines) -> str:
    out, i, n = [], 0, len(lines)
    while i < n:
        s = lines[i].strip()
        if not s:
            i += 1
            continue
        if re.fullmatch(r"-{3,}", s):
            i += 1
            continue
        # 表格：当前行以 | 开头且下一行是分隔行
        if s.startswith("|") and i + 1 < n and re.match(r"^\|[\s:|-]+\|", lines[i + 1].strip()):
            tbl = []
            while i < n and lines[i].strip().startswith("|"):
                tbl.append(lines[i])
                i += 1
            out.append(render_table(tbl))
            continue
        # 围栏代码块
        if s.startswith("```"):
            i += 1
            buf = []
            while i < n and not lines[i].strip().startswith("```"):
                buf.append(lines[i])
                i += 1
            i += 1
            out.append(f"<pre><code>{html.escape(chr(10).join(buf), quote=False)}</code></pre>")
            continue
        # 引用块 → note / redline
        if s.startswith(">"):
            buf, cls = [], "note"
            while i < n and lines[i].strip().startswith(">"):
                txt = lines[i].strip()[1:].strip()
                if txt.startswith("**注意**") or re.match(r"^\*\*B0\d\d", txt):
                    cls = "redline"
                buf.append(txt)
                i += 1
            out.append(f'<div class="{cls}">{inline(" ".join(buf))}</div>')
            continue
        # 列表
        if LIST_RE.match(s):
            tag = "ol" if re.match(r"^\d+\.", s) else "ul"
            items = []
            while i < n and LIST_RE.match(lines[i].strip()):
                items.append(LIST_RE.sub("", lines[i].strip()))
                i += 1
            out.append(f"<{tag}>" + "".join(f"<li>{inline(x)}</li>" for x in items) + f"</{tag}>")
            continue
        # 段落
        buf = []
        while i < n:
            t = lines[i].strip()
            if not t or t.startswith(("|", "```", ">")) or LIST_RE.match(t) or re.fullmatch(r"-{3,}", t):
                break
            buf.append(t)
            i += 1
        out.append(f"<p>{inline(' '.join(buf))}</p>")
    return "\n".join(out)


def split_sections(text: str):
    """按 ## 切章节；每个章节再按 ### 切子节，返回 [(title, [(chunk, h3title)])]。"""
    lines = text.split("\n")
    start = next((i for i, l in enumerate(lines) if l.startswith("## ")), None)
    if start is None:
        return []
    raw, cur = [], None
    for l in lines[start:]:
        if l.startswith("## "):
            if cur:
                raw.append(cur)
            cur = {"title": l[3:].strip(), "lines": []}
        elif cur is not None:
            cur["lines"].append(l)
    if cur:
        raw.append(cur)

    out = []
    for sec in raw:
        h3s, buf = [], []
        for l in sec["lines"]:
            if l.startswith("### "):
                h3s.append(("".join(buf), l[4:].strip()))
                buf = []
            else:
                buf.append(l + "\n")
        h3s.append(("".join(buf), None))
        out.append((sec["title"], h3s))
    return out


def convert(md_path: pathlib.Path, out_path: pathlib.Path, root: pathlib.Path,
            hero_title: str, hero_sub: str, metas, kpis) -> None:
    text = md_path.read_text(encoding="utf-8")
    sections = split_sections(text)

    toc, body = [], []
    for no, (title, h3s) in enumerate(sections, 1):
        sid = f"m{no}"
        m = re.match(r"^(\d+)\s+(.*)$", title)
        label = m.group(2) if m else title
        toc.append(f'<a href="#{sid}">{no:02d} {html.escape(label)}</a>')

        parts = [f'<section id="{sid}"><h2><span class="no">{no:02d}</span>{html.escape(label)}</h2>']
        first = True
        for chunk, h3title in h3s:
            if h3title:
                parts.append(f"<h3>{inline(h3title)}</h3>")
                first = False
            rendered = render_blocks(chunk.split("\n"))
            if first and rendered.startswith("<p>"):
                rendered = rendered.replace("<p>", '<p class="lead">', 1)
                first = False
            parts.append(rendered)
        parts.append("</section>")
        body.append("\n".join(parts))

    kpi_html = "".join(f'<div class="kpi"><b>{html.escape(a)}</b><span>{html.escape(b)}</span></div>'
                       for a, b in kpis)
    meta_html = "".join(f"<span>{html.escape(x)}</span>" for x in metas)

    doc = f"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{html.escape(hero_title)}</title>
{load_style(root)}
</head>
<body>
<header class="hero"><div class="wrap"><h1>{html.escape(hero_title)}</h1><p class="sub">{html.escape(hero_sub)}</p><div class="meta">{meta_html}</div></div></header>
<div class="wrap">
<div class="kpis">{kpi_html}</div>
<div class="toc"><h3>目录</h3><div class="grid">{"".join(toc)}</div></div>
{"".join(body)}
<p class="foot">由 doc/kernel_doc/tools/md2html.py 从 {md_path.name} 生成，请勿手工编辑本文件。<br>OSZ 内核 · {html.escape(hero_title)}</p>
</div>
</body>
</html>
"""
    out_path.write_text(doc, encoding="utf-8")

    # 自检：标签配对
    bad = check_tags(doc)
    if bad:
        raise SystemExit(f"HTML 标签不配对：{bad[:3]}")
    try:
        shown = out_path.relative_to(root)
    except ValueError:  # 输出到仓库外
        shown = out_path
    print(f"written {shown}  {len(doc)} bytes  {len(sections)} sections")


def check_tags(doc: str):
    from html.parser import HTMLParser

    class V(HTMLParser):
        def __init__(self):
            super().__init__()
            self.stack, self.errs = [], []

        def handle_starttag(self, tag, attrs):
            if tag not in VOID_TAGS:
                self.stack.append((tag, self.getpos()))

        def handle_endtag(self, tag):
            if not self.stack:
                self.errs.append(("多余闭合", tag, self.getpos()))
            elif self.stack[-1][0] != tag:
                self.errs.append(("不匹配", tag, self.getpos(), self.stack[-1]))
            else:
                self.stack.pop()

    v = V()
    v.feed(doc)
    return v.errs + [("未闭合", t) for t, _ in v.stack]


def main(argv=None):
    ap = argparse.ArgumentParser(description="kernel_doc Markdown → HTML")
    ap.add_argument("input", help="输入的 .md 文件")
    ap.add_argument("-o", "--output", help="输出 .html，缺省与输入同名")
    ap.add_argument("--hero-title", help="顶部标题，缺省取第一个 # 标题")
    ap.add_argument("--hero-sub", default="", help="顶部副标题")
    ap.add_argument("--meta", action="append", default=[], help="顶部元信息标签，可重复")
    ap.add_argument("--kpi", action="append", default=[], help="顶部指标，格式 '值:说明'，可重复")
    args = ap.parse_args(argv)

    root = repo_root()
    md_path = pathlib.Path(args.input).resolve()
    if not md_path.is_file():
        raise SystemExit(f"输入不存在：{md_path}")
    if md_path.suffix.lower() not in (".md", ".markdown"):
        raise SystemExit(f"输入必须是 Markdown 文件，收到 {md_path.name}")
    out_path = pathlib.Path(args.output).resolve() if args.output else md_path.with_suffix(".html")
    if out_path == md_path:
        raise SystemExit("输出路径与输入相同，拒绝覆盖输入文件")

    title = args.hero_title
    if not title:
        m = re.search(r"^#\s+(.*)$", md_path.read_text(encoding="utf-8"), re.M)
        title = m.group(1).strip() if m else md_path.stem

    kpis = []
    for k in args.kpi:
        a, _, b = k.partition(":")
        kpis.append((a.strip(), b.strip()))
    if not kpis:
        kpis = [("—", "未设置指标")]

    convert(md_path, out_path, root, title, args.hero_sub, args.meta, kpis)


if __name__ == "__main__":
    sys.exit(main())
