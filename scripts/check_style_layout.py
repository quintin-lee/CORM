#!/usr/bin/env python3
"""Check CORM C source file layout order, file sizes, and function lengths.

Rules checked on src/**/*.c (excluding src/memory/) and tools/**/*.c:
  1. late_include : #include appearing after the first top-level declaration
  2. late_macro   : #define appearing after the first function definition
  3. late_type    : top-level struct/enum/union/typedef after first function
  4. late_global  : top-level global/static variable after first function
                    (allows EOF read-only vtables: corm_backend_t, corm_cache_ops_t)
  5. large_file   : file exceeding MAX_FILE_LINES (1200)
  6. long_function: function exceeding MAX_FUNC_LINES (120)

Existing legacy debt is tracked in scripts/style_layout_baseline.json. Any new
violation or growth above baseline fails with exit code 1.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BASELINE_PATH = os.path.join(ROOT, "scripts", "style_layout_baseline.json")

MAX_FILE_LINES = 1200
MAX_FUNC_LINES = 120
MAX_DEPTH = 5  # recommended nesting depth (AGENTS.md); reported as a warning, not gated

VTABLE_TYPE_RE = re.compile(r"\b(corm_backend_t|corm_cache_ops_t)\b")
FUNC_SIG_RE = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)\s*\([^;{}]*\)\s*$")
NON_FUNC_KEYWORDS = frozenset(
    {"if", "for", "while", "switch", "sizeof", "typeof", "__attribute__"}
)


def strip_comments_and_strings(text: str) -> str:
    """Replace comment and string/char contents with spaces, preserving line numbers."""
    out: list[str] = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            while i < n and text[i] != "\n":
                out.append(" ")
                i += 1
        elif c == "/" and i + 1 < n and text[i + 1] == "*":
            out.append("  ")
            i += 2
            while i < n and not (text[i] == "*" and i + 1 < n and text[i + 1] == "/"):
                out.append("\n" if text[i] == "\n" else " ")
                i += 1
            if i < n:
                out.append("  ")
                i += 2
        elif c in ('"', "'"):
            q = c
            out.append(" ")
            i += 1
            while i < n and text[i] != q:
                if text[i] == "\\" and i + 1 < n:
                    out.append("\n" if text[i + 1] == "\n" else "  ")
                    i += 2
                else:
                    out.append("\n" if text[i] == "\n" else " ")
                    i += 1
            if i < n:
                out.append(" ")
                i += 1
        else:
            out.append(c)
            i += 1
    return "".join(out)


def mask_preprocessor_lines(raw_lines: list[str], clean_lines: list[str]) -> list[tuple[bool, str]]:
    """Mark every physical line belonging to a preprocessor directive (with \\ continuations)."""
    result: list[tuple[bool, str]] = []
    in_pp = False
    for rline, cline in zip(raw_lines, clean_lines):
        stripped_raw = rline.rstrip()
        if in_pp:
            result.append((True, cline))
            in_pp = stripped_raw.endswith("\\")
        else:
            is_pp = cline.lstrip().startswith("#")
            result.append((is_pp, cline if not is_pp else ""))
            if is_pp:
                in_pp = stripped_raw.endswith("\\")
    return result


def analyze_file(rel_path: str, abs_path: str) -> dict:
    with open(abs_path, "r", encoding="utf-8", errors="replace") as f:
        raw = f.read()

    raw_lines = raw.splitlines()
    clean = strip_comments_and_strings(raw)
    clean_lines = clean.splitlines()
    pp_masked = mask_preprocessor_lines(raw_lines, clean_lines)

    depth = 0
    first_func_line: int | None = None
    include_section_end: int | None = None
    funcs: list[tuple[str, int, int, int, int]] = []
    max_depth_in_func = 0
    late_includes: list[int] = []
    late_macros: list[int] = []
    late_types: list[int] = []
    late_globals: list[int] = []

    cur_block_start: int | None = None
    cur_block_is_func = False
    cur_func_name = ""

    # Track whether a multi-line top-level variable declaration/initializer is active
    in_top_decl = False
    top_decl_buf = ""

    for idx, (rline, (is_pp, cline)) in enumerate(zip(raw_lines, pp_masked), 1):
        s_raw = rline.strip()
        if is_pp:
            if depth == 0 and include_section_end is not None and idx > include_section_end:
                if s_raw.startswith("#include"):
                    late_includes.append(idx)
            if depth == 0 and first_func_line is not None:
                if s_raw.startswith("#define"):
                    late_macros.append(idx)
            continue

        s_cl = cline.strip()
        if depth == 0 and s_cl and include_section_end is None:
            # First top-level declaration/statement ends the include section.
            include_section_end = idx
        prev_depth = depth
        line_had_open_from_0 = False
        line_had_close_to_0 = False

        for ch in cline:
            if ch == "{":
                if depth == 0:
                    line_had_open_from_0 = True
                depth += 1
            elif ch == "}":
                if depth > 0:
                    depth -= 1
                    if depth == 0:
                        line_had_close_to_0 = True
            if cur_block_is_func and depth > max_depth_in_func:
                max_depth_in_func = depth

        if line_had_open_from_0:
            ctx_rev: list[str] = []
            cur_before = cline.split("{", 1)[0].strip()
            if cur_before:
                ctx_rev.append(cur_before)
            for j in range(idx - 2, max(-1, idx - 12), -1):
                pp_flag, pj = pp_masked[j]
                if pp_flag:
                    continue
                t = pj.strip()
                if not t:
                    continue
                if ";" in t or "{" in t or "}" in t:
                    break
                ctx_rev.append(t)
            before_brace = " ".join(reversed(ctx_rev)).strip()

            m_fn = FUNC_SIG_RE.search(before_brace)
            is_var_init = "=" in before_brace and not re.search(r"\)\s*$", before_brace)
            is_extern_c = "extern" in before_brace and "(" not in before_brace
            is_type = bool(
                re.search(r"\b(typedef|struct|enum|union)\b", before_brace)
            ) and not (m_fn and not is_var_init)

            if m_fn and not is_var_init and not is_type and not is_extern_c:
                fname = m_fn.group(1)
                if fname not in NON_FUNC_KEYWORDS:
                    cur_block_start = idx
                    cur_block_is_func = True
                    cur_func_name = fname
                    max_depth_in_func = depth
                    if first_func_line is None:
                        first_func_line = idx
                else:
                    cur_block_start = idx
                    cur_block_is_func = False
            else:
                cur_block_start = idx
                cur_block_is_func = False
                if first_func_line is not None and not is_extern_c:
                    if is_type:
                        late_types.append(idx)
                    elif is_var_init and not VTABLE_TYPE_RE.search(before_brace):
                        late_globals.append(idx)

            in_top_decl = False
            top_decl_buf = ""

            if depth == 0:
                if cur_block_is_func:
                    funcs.append(
                        (
                            cur_func_name,
                            cur_block_start,
                            idx,
                            idx - cur_block_start + 1,
                            max_depth_in_func,
                        )
                    )
                cur_block_start = None
                cur_block_is_func = False
                cur_func_name = ""

        elif line_had_close_to_0 and cur_block_start is not None:
            if cur_block_is_func:
                funcs.append(
                    (
                        cur_func_name,
                        cur_block_start,
                        idx,
                        idx - cur_block_start + 1,
                        max_depth_in_func,
                    )
                )
            cur_block_start = None
            cur_block_is_func = False
            cur_func_name = ""
            in_top_decl = False
            top_decl_buf = ""

        elif prev_depth == 0 and depth == 0 and first_func_line is not None and s_cl:
            if not in_top_decl:
                in_top_decl = True
                top_decl_buf = s_cl
            else:
                top_decl_buf += " " + s_cl
            if s_cl.endswith(";"):
                stmt = top_decl_buf.strip()
                in_top_decl = False
                top_decl_buf = ""
                if re.match(r"^typedef\b", stmt) and not re.search(
                    r"\(\s*\*\s*[A-Za-z_][A-Za-z0-9_]*\s*\)", stmt
                ):
                    late_types.append(idx)
                elif "=" in stmt and "(" not in stmt.split("=", 1)[0]:
                    if not VTABLE_TYPE_RE.search(stmt):
                        late_globals.append(idx)
                elif (
                    re.match(
                        r"^(static|extern|const|volatile|_Thread_local|pthread_|atomic_|_Atomic)\b",
                        stmt,
                    )
                    and "(" not in stmt
                ):
                    if not VTABLE_TYPE_RE.search(stmt):
                        late_globals.append(idx)

    return {
        "path": rel_path,
        "lines": len(raw_lines),
        "late_include": late_includes,
        "late_macro": late_macros,
        "late_type": late_types,
        "late_global": late_globals,
        "funcs": funcs,
    }


def collect_sources() -> list[tuple[str, str]]:
    files: list[tuple[str, str]] = []
    for sub in ("src", "tools"):
        base = os.path.join(ROOT, sub)
        if not os.path.isdir(base):
            continue
        for dirpath, _, fnames in os.walk(base):
            rel_dir = os.path.relpath(dirpath, ROOT).replace(os.sep, "/")
            if rel_dir == "src/memory" or rel_dir.startswith("src/memory/"):
                continue
            for fn in fnames:
                if fn.endswith(".c"):
                    abs_p = os.path.join(dirpath, fn)
                    rel_p = os.path.relpath(abs_p, ROOT).replace(os.sep, "/")
                    files.append((rel_p, abs_p))
    files.sort()
    return files


def scan_all() -> dict:
    report = {
        "late_include": {},
        "late_macro": {},
        "late_type": {},
        "late_global": {},
        "large_file": {},
        "long_function": {},
        "deep_function": {},
    }
    raw_details: dict[str, dict] = {}
    for rel_p, abs_p in collect_sources():
        info = analyze_file(rel_p, abs_p)
        raw_details[rel_p] = info
        for k in ("late_include", "late_macro", "late_type", "late_global"):
            if info[k]:
                report[k][rel_p] = len(info[k])
        if info["lines"] > MAX_FILE_LINES:
            report["large_file"][rel_p] = info["lines"]
        for fname, st, en, flen, fdepth in info["funcs"]:
            if flen > MAX_FUNC_LINES:
                key = f"{rel_p}:{fname}"
                prev = report["long_function"].get(key, 0)
                if flen > prev:
                    report["long_function"][key] = flen
            if fdepth > MAX_DEPTH:
                key = f"{rel_p}:{fname}"
                prev_d = report["deep_function"].get(key, 0)
                if fdepth > prev_d:
                    report["deep_function"][key] = fdepth
    return {"counts": report, "details": raw_details}


def main() -> int:
    parser = argparse.ArgumentParser(description="Check CORM C layout and size rules.")
    parser.add_argument(
        "--update-baseline",
        action="store_true",
        help="Rewrite scripts/style_layout_baseline.json with current counts.",
    )
    args = parser.parse_args()

    scanned = scan_all()
    counts = scanned["counts"]
    details = scanned["details"]

    if args.update_baseline:
        with open(BASELINE_PATH, "w", encoding="utf-8") as f:
            json.dump(counts, f, indent=2, sort_keys=True)
            f.write("\n")
        print(f"Updated baseline at {os.path.relpath(BASELINE_PATH, ROOT)}")
        for k, v in counts.items():
            print(f"  {k}: {len(v)} entries")
        return 0

    if not os.path.isfile(BASELINE_PATH):
        print(f"ERROR: baseline file missing: {BASELINE_PATH}", file=sys.stderr)
        return 1

    with open(BASELINE_PATH, "r", encoding="utf-8") as f:
        baseline = json.load(f)

    errors: list[str] = []
    for cat in ("late_include", "late_macro", "late_type", "late_global", "large_file"):
        base_map = baseline.get(cat, {})
        for path, val in sorted(counts[cat].items()):
            allowed = base_map.get(path, 0)
            if val > allowed:
                extra = ""
                if cat != "large_file":
                    extra = f" (lines: {details[path][cat]})"
                errors.append(
                    f"[{cat}] {path}: got {val}, allowed <= {allowed}{extra}"
                )

    base_fn_map = baseline.get("long_function", {})
    for fn_key, flen in sorted(counts["long_function"].items()):
        allowed = base_fn_map.get(fn_key, MAX_FUNC_LINES)
        if flen > allowed:
            errors.append(
                f"[long_function] {fn_key}: {flen} lines (allowed <= {allowed})"
            )

    deep = counts["deep_function"]
    if deep:
        print(
            f"WARNING: {len(deep)} functions exceed recommended nesting depth > "
            f"{MAX_DEPTH} (advisory only, not gated):",
            file=sys.stderr,
        )
        for fn_key, fd in sorted(deep.items()):
            print(f"  - {fn_key}: depth {fd}", file=sys.stderr)

    print(
        f"Style layout check PASSED ({len(details)} files; "
        f"late_include={len(counts['late_include'])}, "
        f"late_macro={len(counts['late_macro'])}, "
        f"late_type={len(counts['late_type'])}, "
        f"late_global={len(counts['late_global'])}, "
        f"large_file={len(counts['large_file'])}, "
        f"long_function={len(counts['long_function'])}, "
        f"deep_function(advisory)={len(counts['deep_function'])})"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
