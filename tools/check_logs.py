#!/usr/bin/env python3
"""日志契约静态检查（规则见 docs/LOGGING.md）。

检查项（命中即失败，历史违规见 tools/log_baseline.txt，只减不增）：
  1. 日志字符串含阶段/轮次编号：[P0] / P1-2b / P2.5b / 修改NNN
  2. 一行两个方括号前缀：[Net] [P4] ...
  3. 首个标签不在固定子系统清单
  4. 日志语句使用 std::endl（按文件计数，不按行号，避免行号漂移）

用法：
  python tools/check_logs.py                 # 检查（失败退出码 1）
  python tools/check_logs.py --write-baseline # 重建基线（仅首次/删除已修条目时）
  python tools/check_logs.py --selftest      # 自检：证明规则能判负
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BASELINE = ROOT / "tools" / "log_baseline.txt"

# docs/LOGGING.md §2 固定子系统标签
TAGS = {
    "Build", "Renderer", "Decoder", "Demuxer", "IoWorker", "Pipeline", "Seek",
    "Audio", "AudioClock", "Net", "HLS", "ABR", "Playlist", "Subtitle", "OSD",
    "Window", "Input", "Config", "MEM", "STARTUP", "SYNCDBG", "Diag", "ERROR",
    "IPC", "Media", "SDK", "VK", "GL", "D3D11", "Sync",
}

STAGE_RULES = [
    ("stage.tag", re.compile(r"\[P\d")),
    ("stage.dash", re.compile(r"\bP\d+-\d+[a-z]?\b")),
    ("stage.dot", re.compile(r"\bP\d+\.\d+[a-z]?\b")),
    ("stage.edit", re.compile(r"修改\d+")),
]
TWO_PREFIX = re.compile(r"^\[[^\]]+\]\s*\[")
TAG_RE = re.compile(r"^\[([^\]]+)\]")
# MNP_LOG*(tag, ...) 的第一个字符串参数也是子系统标签（不是方括号前缀，
# 旧检查完全看不见，例如 "VIDEO SYNC" / "CudaGfx"）。
MACRO_TAG = re.compile(r'MNP_LOG[A-Za-z_]*\s*\(\s*"([^"]*)"')
ENDL_CALL = re.compile(r"\b(cout|cerr|clog|printf|fprintf|puts|LOG_)\b")
# 裸输出（不经 MNP_LOG 宏）ratchet：基线只减不增。规则 2 要求统一走宏，
# 但历史存量较大，先挡住"新增"，再分批迁移。
BARE_CALL = re.compile(r"\b(printf|fprintf|vprintf|vfprintf|std::cout|std::cerr|std::clog|puts|fputs)\b")
SUFFIXES = {".c", ".cc", ".cpp", ".h", ".hpp"}
# 合并原因写法（如 refused/timeout、timeout/refused）：故障原因必须给确定
# 值，禁止用斜杠把两个候选原因并成一个。只拦截原因词表内的组合，避免误伤
# 正常的类型/单位写法（audio/pulse、bytes/s 等）。
_REASON_WORD = (r"(?:refused|timeout|failed|failure|denied|busy|reset|eof|"
                r"unreachable|closed|aborted|unsupported)")
MERGED_REASON = re.compile(
    rf"\b{_REASON_WORD}/{_REASON_WORD}\b", re.IGNORECASE)


def strip_comments(src: str) -> str:
    """去注释（保留字符串与换行，行号不变）。"""
    out = []
    i, n = 0, len(src)
    state = None  # None | line | block | str | chr
    while i < n:
        c = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if state is None:
            if c == "/" and nxt == "/":
                state = "line"; out.append("  "); i += 2; continue
            if c == "/" and nxt == "*":
                state = "block"; out.append("  "); i += 2; continue
            if c == "R" and nxt == '"':  # 原始字符串：内容整体跳过，只保留换行
                j = i + 2
                delim = ""
                while j < n and src[j] != "(" and len(delim) < 16:
                    delim += src[j]; j += 1
                end = src.find(")" + delim + '"', j) if j < n else -1
                end = n if end < 0 else end + len(delim) + 2
                out.append("\n" * src[i:end].count("\n"))
                i = end
                continue
            if c == '"':
                state = "str"; out.append(c); i += 1; continue
            if c == "'":
                state = "chr"; out.append(c); i += 1; continue
            out.append(c); i += 1; continue
        if state == "line":
            out.append("\n" if c == "\n" else " ")
            if c == "\n":
                state = None
            i += 1; continue
        if state == "block":
            if c == "*" and nxt == "/":
                state = None; out.append("  "); i += 2; continue
            out.append("\n" if c == "\n" else " ")
            i += 1; continue
        # str / chr
        out.append(c)
        if c == "\\" and nxt:
            out.append(nxt); i += 2; continue
        if (state == "str" and c == '"') or (state == "chr" and c == "'"):
            state = None
        i += 1
    return "".join(out)


def iter_literals(code: str):
    """产出 (起始行号, 起始偏移, 结束偏移, 字面量内容)。

    同时按 ; { } 跟踪语句起点，供"这是不是日志串"判定使用。
    """
    i, n, line, stmt = 0, len(code), 1, 0
    while i < n:
        c = code[i]
        if c == "\n":
            line += 1; i += 1; continue
        if c in ";{}":
            stmt = i + 1; i += 1; continue
        if c != '"':
            i += 1; continue
        start, start_line, j, buf = i, line, i + 1, []
        while j < n:
            ch = code[j]
            if ch == "\\" and j + 1 < n:
                nxt = code[j + 1]
                buf.append({"n": "\n", "t": "\t"}.get(nxt, nxt))
                if nxt == "\n":
                    line += 1
                j += 2; continue
            if ch == '"':
                j += 1; break
            if ch == "\n":
                line += 1
            buf.append(ch); j += 1
        yield start_line, start, j, stmt, "".join(buf)
        stmt = j
        i = j


# 只有"会被打印"的字面量才算日志：语句前缀里出现日志调用，
# 或字面量本身以 [Tag] 开头（tag 可能先存入变量再打印）。
LOG_SINK = re.compile(
    r"\b(cout|cerr|clog|printf|fprintf|fputs|puts|perror|syslog)\b|<<|"
    r"\b[A-Za-z_]*LOG[A-Za-z_]*\b")
TAG_HEAD = re.compile(r"^\[[A-Za-z][^\]\s]*\]")


def iter_log_literals(code: str):
    """只产出可能进入运行时输出的字面量（排除 GLSL 源码等非日志串）。"""
    for line, _start, _end, stmt, lit in iter_literals(code):
        prefix = code[stmt:_start]
        if LOG_SINK.search(prefix) or TAG_HEAD.match(lit.strip()):
            yield line, lit


def check_file(rel: str, src: str):
    code = strip_comments(src)
    lit_bad = []   # (rel, rule, literal, line)
    for line, lit in iter_log_literals(code):
        stage = None
        for name, rx in STAGE_RULES:
            if rx.search(lit):
                stage = name
                break
        if stage:
            lit_bad.append((rel, stage, lit.strip(), line))
            continue                     # 同一个字面量只报一条阶段违规
        s = lit.strip()
        if MERGED_REASON.search(lit):
            lit_bad.append((rel, "log.merged_reason", lit.strip(), line))
            continue
        if s.startswith("["):
            if TWO_PREFIX.match(s):
                lit_bad.append((rel, "tag.multi", lit.strip(), line)); continue
            m = TAG_RE.match(s)
            if m and m.group(1).strip() not in TAGS:
                lit_bad.append((rel, "tag.unknown", lit.strip(), line))
    endl = 0
    bare = 0
    for ln in code.splitlines():
        if "std::endl" in ln and ENDL_CALL.search(ln):
            endl += 1
        if "MNP_LOG" not in ln and BARE_CALL.search(ln):
            bare += 1
    # 宏标签参数：MNP_LOG*(tag, msg) 的 tag 同样必须在固定清单里
    for m in MACRO_TAG.finditer(code):
        tag = m.group(1)
        if tag.startswith("[") or not tag:
            continue
        line = code.count("\n", 0, m.start()) + 1
        stage = None
        for name, rx in STAGE_RULES:
            if rx.search(tag):
                stage = name
                break
        if stage:
            lit_bad.append((rel, stage, f'"{tag}"', line))
        elif tag not in TAGS:
            lit_bad.append((rel, "tag.unknown", f'"{tag}"', line))
    return lit_bad, endl, bare


def scan(root: Path):
    lit_all, endl_all, bare_all = [], {}, {}
    for d in (root / "src", root / "include"):
        if not d.is_dir():
            continue
        for p in sorted(d.rglob("*")):
            if p.suffix not in SUFFIXES or not p.is_file():
                continue
            rel = p.relative_to(root).as_posix()
            try:
                src = p.read_text(encoding="utf-8", errors="ignore")
            except OSError:
                continue
            bad, endl, bare = check_file(rel, src)
            lit_all.extend(bad)
            if endl:
                endl_all[rel] = endl
            if bare:
                bare_all[rel] = bare
    return lit_all, endl_all, bare_all


def load_baseline(path: Path):
    lits, counts, bare_counts, budget = set(), {}, {}, None
    if not path.exists():
        return lits, counts, bare_counts, budget
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line:
            continue
        if line.startswith("#"):
            m = re.match(r"#\s*budget_unique=(\d+)", line)
            if m:
                budget = int(m.group(1))
            continue
        parts = line.split("|", 2)
        if len(parts) < 3:
            continue
        rel, rule, payload = parts
        if rule == "log.endl":
            m = re.match(r"n=(\d+)", payload)
            if m:
                counts[rel] = int(m.group(1))
        elif rule == "log.bare":
            m = re.match(r"n=(\d+)", payload)
            if m:
                bare_counts[rel] = int(m.group(1))
        else:
            lits.add(f"{rel}|{rule}|{payload}")
    return lits, counts, bare_counts, budget


def write_baseline(path: Path, lit_all, endl_all, bare_all):
    uniq = {f"{rel}|{rule}|{lit}" for rel, rule, lit, _ in lit_all}
    rows = sorted(uniq)
    rows += sorted(f"{rel}|log.endl|n={n}" for rel, n in endl_all.items())
    rows += sorted(f"{rel}|log.bare|n={n}" for rel, n in bare_all.items())
    header = [
        "# 日志契约基线（只减不增）。生成：python tools/check_logs.py --write-baseline",
        "# 修好的条目请删除；新增违规必须改代码，不许追加到本文件。",
        "# 格式：<path>|<rule>|<字面量>   或   <path>|log.endl|n=<计数>"
        "   或   <path>|log.bare|n=<计数>",
        f"# budget_unique={len(uniq)}",
    ]
    path.write_text("\n".join(header + rows) + "\n", encoding="utf-8")
    print(f"LOG|BASELINE|unique={len(uniq)} endl_files={len(endl_all)}")


def prune_baseline(path: Path, lit_all, endl_all, bare_all):
    """扣掉已修好的条目（只减不增的"减"）：保留源里仍存在的违规。

    - 字面量条目：当前扫描仍命中才保留；
    - log.endl / log.bare：计数下调到当前实际值，归零则删除。
    不新增任何条目——新增违规必须改代码。
    """
    if not path.exists():
        return 0, 0
    live = {f"{rel}|{rule}|{lit}" for rel, rule, lit, _ in lit_all}
    lines = path.read_text(encoding="utf-8").splitlines()
    kept, dropped, kept_lits = [], 0, 0
    for raw in lines:
        line = raw.strip()
        if not line or line.startswith("#"):
            if not line.startswith("# budget_unique="):
                kept.append(raw)
            continue
        parts = line.split("|", 2)
        if len(parts) < 3:
            kept.append(raw)
            continue
        rel, rule, payload = parts
        if rule == "log.endl":
            m = re.match(r"n=(\d+)", payload)
            cur = endl_all.get(rel, 0)
            if m and cur > 0:
                new_n = min(int(m.group(1)), cur)
                kept.append(f"{rel}|log.endl|n={new_n}")
                if new_n < int(m.group(1)):
                    dropped += 1
            else:
                dropped += 1
            continue
        if rule == "log.bare":
            m = re.match(r"n=(\d+)", payload)
            cur = bare_all.get(rel, 0)
            if m and cur > 0:
                new_n = min(int(m.group(1)), cur)
                kept.append(f"{rel}|log.bare|n={new_n}")
                if new_n < int(m.group(1)):
                    dropped += 1
            else:
                dropped += 1
            continue
        if line in live:
            kept.append(raw)
            kept_lits += 1
        else:
            dropped += 1
    budget_line = f"# budget_unique={kept_lits}"
    if kept and kept[0].startswith("#"):
        kept.insert(1, budget_line)
    else:
        kept.insert(0, budget_line)
    path.write_text("\n".join(kept) + "\n", encoding="utf-8")
    print(f"LOG|PRUNE|dropped={dropped} budget_unique={kept_lits}")
    return dropped, kept_lits


def new_literal_violations(lit_all, base_lits):
    seen = set()
    new = []
    for item in lit_all:
        key = "|".join(item[:3])
        if key not in base_lits or key in seen:
            new.append(item)
        seen.add(key)
    return new


def selftest() -> int:
    """规则自检：每条规则都必须能判负。"""
    cases = [
        ('std::cout << "[P4.2] reconnect skipped" << std::endl;', True),
        ('printf("[P1-2b] peak estimate");', True),
        ('printf("speed -> P2.5b");', True),
        ('printf("修改423 seek 归因");', True),
        ('std::cout << "[Net] [P4] two prefixes";', True),
        ('printf("[Bogus] unknown tag");', True),
        ('std::cout << "[Net] net.reconnect state=ok" << std::endl;', True),
        ('std::cout << "[Net] net.reconnect state=ok\\n";', False),
        ('printf("[Seek] seek.trim e2e_ms=12\\n");', False),
        ('// [P4.2] 注释里的编号不检查\nprintf("[Net] ok\\n");', False),
        # GLSL 源码串里的 P 编号不是运行时日志，不得计入
        ('const char* vs = "// [P2.2] PQ EOTF\\n"; printf("[Net] ok\\n");', False),
        # 宏标签参数同样要校验（旧检查完全看不见）
        ('MNP_LOGD_OUT("VIDEO SYNC", "x\\n");', True),
        ('MNP_LOGD_OUT("Sync", "x\\n");', False),
        # 合并原因写法必须判负；正常类型/单位斜杠不得误伤
        ('printf("[Net] net.connect state=failed reason=refused/timeout\\n");', True),
        ('printf("[Net] net.connect state=failed reason=timeout/refused\\n");', True),
        ('printf("[Net] net.connect mime=audio/pulse bytes/s=100\\n");', False),
        ('// reason=refused/timeout 注释不检查\nprintf("[Net] net.connect reason=refused\\n");', False),
    ]
    bad = 0
    for src, expect in cases:
        lits, endl, _bare = check_file("t.cpp", src)
        got = bool(lits) or endl > 0
        if got != expect:
            print(f"SELFTEST FAIL expect={expect} got={got}: {src}")
            bad += 1

    # 基线只会减不会增：预算行是锚点，凭空追加白名单必须判负
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "base.txt"
        p.write_text("# budget_unique=1\nsrc/a.cpp|tag.unknown|[Bad]\n", encoding="utf-8")
        base, _, _, budget = load_baseline(p)
        if not (len(base) == 1 and budget == 1):
            print("SELFTEST FAIL 基线预算行解析错误"); bad += 1
        # 追加一条 → 条数超出预算，必须被识别
        p.write_text("# budget_unique=1\nsrc/a.cpp|tag.unknown|[Bad]\n"
                     "src/b.cpp|tag.unknown|[AlsoBad]\n", encoding="utf-8")
        base, _, _, budget = load_baseline(p)
        if not (len(base) == 2 and budget == 1 and len(base) > budget):
            print("SELFTEST FAIL 白名单被追加时预算判据失效"); bad += 1

    duplicate = [
        ("src/a.cpp", "tag.unknown", "[Bad]", 1),
        ("src/a.cpp", "tag.unknown", "[Bad]", 2),
    ]
    if len(new_literal_violations(duplicate, {"src/a.cpp|tag.unknown|[Bad]"})) != 1:
        print("SELFTEST FAIL 重复白名单字面量未判新增"); bad += 1

    print("SELFTEST|" + ("OK" if bad == 0 else f"FAIL({bad})"))
    return 0 if bad == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default=str(ROOT))
    ap.add_argument("--baseline", default=str(BASELINE))
    ap.add_argument("--write-baseline", action="store_true")
    ap.add_argument("--prune", action="store_true",
                    help="扣掉已修好的基线条目（只减不增）")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()
    if args.selftest:
        return selftest()

    root = Path(args.root)
    lit_all, endl_all, bare_all = scan(root)
    if args.write_baseline:
        write_baseline(Path(args.baseline), lit_all, endl_all, bare_all)
        return 0
    if args.prune:
        prune_baseline(Path(args.baseline), lit_all, endl_all, bare_all)

    base_lits, base_counts, base_bare, budget = load_baseline(Path(args.baseline))
    new = new_literal_violations(lit_all, base_lits)
    endl_bad = []
    for rel, n in sorted(endl_all.items()):
        allowed = base_counts.get(rel, 0)
        if n > allowed:
            endl_bad.append((rel, n, allowed))
    bare_bad = []
    for rel, n in sorted(bare_all.items()):
        allowed = base_bare.get(rel, 0)
        if n > allowed:
            bare_bad.append((rel, n, allowed))
    # 基线只减不增：条数超过预算锚点 = 有人往白名单里塞条目
    budget_bad = budget is not None and len(base_lits) > budget

    for rel, rule, lit, line in new[:60]:
        print(f"+ {rel}:{line} {rule} {lit[:110]}")
    if len(new) > 60:
        print(f"+ … 另有 {len(new) - 60} 条字面量违规")
    for rel, n, allowed in endl_bad:
        print(f"+ {rel} log.endl {n} > 基线 {allowed}")
    for rel, n, allowed in bare_bad:
        print(f"+ {rel} log.bare {n} > 基线 {allowed}（新增裸 printf/cout，请改用 MNP_LOG）")
    if budget_bad:
        print(f"+ 白名单增长：基线 {len(base_lits)} 条 > 预算 {budget}（只减不增）")

    uniq = {(v[0], v[1], v[2]) for v in lit_all}
    if new or endl_bad or bare_bad or budget_bad:
        print(f"LOG|FAIL|new_literals={len(new)} occurrences={len(lit_all)} "
              f"endl_files={len(endl_bad)} bare_files={len(bare_bad)}")
        return 1
    print(f"LOG|OK|unique={len(uniq)} occurrences={len(lit_all)} "
          f"endl={sum(endl_all.values())} baseline={len(base_lits)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
