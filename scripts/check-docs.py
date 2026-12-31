#!/usr/bin/env python3
"""Automated verification suite for repository user documentation.

Enforces the five automated checks for the docs site:
  1. Examples: compiles every C++ code block and verifies every Reference signature
     against the real C++17 public headers using clang++.
  2. Coverage: two-way check between Clang AST public exports (+ demo CLI flags)
     and hand-written Reference entries under docs/api/.
  3. Cross-links: every inline-code export/flag mention in Quick Start, Learn,
     and Guides links to its Reference entry; every Reference entry links to Learn.
  4. Links: every internal Markdown file link and heading anchor resolves.
  5. Redirects: compares regenerated published URLs/anchors against docs/urls.txt
     and validates docs/redirects.json for any removed page or anchor.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import glob
import json
import os
import posixpath
import re
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Set, Tuple

REPO_ROOT = Path(__file__).resolve().parent.parent

DOC_DIRS = [
    "docs/quick-start",
    "docs/learn",
    "docs/guides",
    "docs/api",
]

CROSSLINK_SOURCE_DIRS = [
    "docs/quick-start",
    "docs/learn",
    "docs/guides",
]

URLS_FILE = REPO_ROOT / "docs/urls.txt"
REDIRECTS_FILE = REPO_ROOT / "docs/redirects.json"
DEMO_MAIN_FILE = REPO_ROOT / "examples/demo_server/main.cpp"

ALLOWED_NON_CODE_LANGS = {
    "bash",
    "sh",
    "console",
    "text",
    "http",
    "json",
    "cmake",
    "prometheus",
    "pseudo",
}


@dataclass
class ExportInfo:
    name: str
    kind: str  # CXXRecordDecl, EnumDecl, TypeAliasDecl, VarDecl, FunctionDecl, CliFlag
    header: str  # relative path like include/httpserver/net/server.h or examples/demo_server/main.cpp
    ast_node: Optional[dict] = None


@dataclass
class CodeBlock:
    file: str
    start_line: int
    info: str
    code: str


@dataclass
class SectionHeading:
    level: int
    text: str
    slug: str
    line: int


def gfm_slugify(text: str) -> str:
    """Replicates GitHub Flavored Markdown heading slugification."""
    # Strip inline markdown links [label](url) -> label
    s = re.sub(r"\[([^\]]+)\]\([^)]*\)", r"\1", text)
    # Strip inline code backticks and HTML tags
    s = re.sub(r"<[^>]+>", "", s)
    s = s.replace("`", "")
    s = s.strip().lower()
    # Keep Unicode word chars, ASCII letters/digits, spaces, and hyphens; drop other punctuation.
    out_chars: List[str] = []
    for ch in s:
        if ch == " ":
            out_chars.append("-")
        elif ch == "-" or ch == "_" or ch.isalnum():
            out_chars.append(ch)
    return "".join(out_chars)


def discover_doc_files() -> List[Path]:
    files: List[Path] = []
    readme = REPO_ROOT / "README.md"
    if readme.exists():
        files.append(readme)
    for rel_dir in DOC_DIRS:
        d = REPO_ROOT / rel_dir
        if d.exists():
            files.extend(sorted(d.glob("*.md")))
    return files


def rel_posix(path: Path) -> str:
    return path.relative_to(REPO_ROOT).as_posix()


def extract_cpp_exports(clang_bin: str) -> Dict[str, ExportInfo]:
    """Uses clang++ -Xclang -ast-dump=json to list all public exports in namespace httpserver."""
    headers = sorted(
        Path(p).relative_to(REPO_ROOT).as_posix()
        for p in glob.glob(str(REPO_ROOT / "include/httpserver/**/*.h"), recursive=True)
    )
    if not headers:
        raise RuntimeError("No public headers found under include/httpserver/")

    umbrella_src = "".join(f'#include "{h[len("include/"):]}"\n' for h in headers)
    with tempfile.NamedTemporaryFile("w", suffix=".cpp", delete=False) as tmp:
        tmp.write(umbrella_src)
        tmp_path = tmp.name

    try:
        res = subprocess.run(
            [
                clang_bin,
                "-std=c++17",
                f"-I{REPO_ROOT / 'include'}",
                "-fsyntax-only",
                "-Xclang",
                "-ast-dump=json",
                tmp_path,
            ],
            capture_output=True,
            text=True,
            check=False,
        )
    finally:
        os.unlink(tmp_path)

    if res.returncode != 0:
        raise RuntimeError(f"clang++ AST dump failed:\n{res.stderr}")

    ast = json.loads(res.stdout)
    cur_file = ""
    exports: Dict[str, ExportInfo] = {}

    def track_file(node: dict) -> None:
        nonlocal cur_file
        loc = node.get("loc")
        if isinstance(loc, dict) and "file" in loc:
            cur_file = loc["file"]
        rng = node.get("range")
        if isinstance(rng, dict):
            beg = rng.get("begin")
            if isinstance(beg, dict) and "file" in beg:
                cur_file = beg["file"]

    for node in ast.get("inner", []):
        track_file(node)
        if node.get("kind") != "NamespaceDecl" or node.get("name") != "httpserver":
            continue
        for child in node.get("inner", []):
            track_file(child)
            norm_file = cur_file.replace("\\", "/")
            idx = norm_file.find("include/httpserver/")
            if idx == -1:
                continue
            rel_header = norm_file[idx:]
            kind = child.get("kind", "")
            name = child.get("name", "")
            if not name or kind == "NamespaceDecl":
                continue
            if kind == "CXXRecordDecl" and not child.get("completeDefinition"):
                continue
            if kind in ("CXXRecordDecl", "EnumDecl", "TypeAliasDecl", "VarDecl", "FunctionDecl"):
                if name not in exports:
                    exports[name] = ExportInfo(
                        name=name,
                        kind=kind,
                        header=rel_header,
                        ast_node=child,
                    )
    return exports


def extract_cli_flags() -> Dict[str, ExportInfo]:
    """Extracts CLI flags defined in examples/demo_server/main.cpp parseCli()."""
    if not DEMO_MAIN_FILE.exists():
        raise RuntimeError(f"Missing {DEMO_MAIN_FILE}")
    text = DEMO_MAIN_FILE.read_text(encoding="utf-8")
    m = re.search(r"bool\s+parseCli\s*\(.*?\n\}\s*$", text, re.DOTALL | re.MULTILINE)
    if not m:
        raise RuntimeError("Could not locate parseCli() in examples/demo_server/main.cpp")
    body = m.group(0)

    flags: Dict[str, ExportInfo] = {}
    for fm in re.finditer(r'"(--[a-z0-9-]+)"', body):
        flag = fm.group(1)
        if flag not in flags:
            flags[flag] = ExportInfo(
                name=flag,
                kind="CliFlag",
                header=rel_posix(DEMO_MAIN_FILE),
            )
    return flags


def parse_markdown_structure(path: Path) -> Tuple[List[SectionHeading], Set[str], List[CodeBlock]]:
    """Extracts headings (with GFM duplicate-anchor disambiguation), HTML anchor IDs, and fenced code blocks."""
    lines = path.read_text(encoding="utf-8").splitlines()
    headings: List[SectionHeading] = []
    explicit_ids: Set[str] = set()
    code_blocks: List[CodeBlock] = []
    slug_counts: Dict[str, int] = {}

    in_fence = False
    fence_marker = ""
    fence_info = ""
    fence_start = 0
    fence_lines: List[str] = []

    for idx, line in enumerate(lines, start=1):
        if not in_fence:
            fm = re.match(r"^(\s*)(`{3,}|~{3,})(.*)$", line)
            if fm:
                in_fence = True
                fence_marker = fm.group(2)
                fence_info = fm.group(3).strip()
                fence_start = idx
                fence_lines = []
                continue

            for aid in re.finditer(r'<a\s+id="([^"]+)"\s*>\s*</a>', line):
                explicit_ids.add(aid.group(1))

            hm = re.match(r"^(#{1,6})\s+(.+?)\s*#*$", line)
            if hm:
                level = len(hm.group(1))
                text = hm.group(2).strip()
                base = gfm_slugify(text)
                count = slug_counts.get(base, 0)
                slug_counts[base] = count + 1
                slug = base if count == 0 else f"{base}-{count}"
                headings.append(SectionHeading(level=level, text=text, slug=slug, line=idx))
        else:
            close_pat = rf"^\s*{re.escape(fence_marker[0])}{{{len(fence_marker)},}}\s*$"
            if re.match(close_pat, line):
                code_blocks.append(
                    CodeBlock(
                        file=rel_posix(path),
                        start_line=fence_start,
                        info=fence_info,
                        code="\n".join(fence_lines) + "\n",
                    )
                )
                in_fence = False
            else:
                fence_lines.append(line)

    if in_fence:
        raise RuntimeError(f"{rel_posix(path)}:{fence_start}: unclosed fenced code block")

    return headings, explicit_ids, code_blocks


def parse_reference_entries(
    api_files: Sequence[Path],
) -> Tuple[Dict[str, Tuple[str, str, int, int, int]], List[str]]:
    """Returns map export_name -> (rel_file, slug, heading_line, start_line, end_line) and errors."""
    entries: Dict[str, Tuple[str, str, int, int, int]] = {}
    errors: List[str] = []

    for path in api_files:
        rel = rel_posix(path)
        lines = path.read_text(encoding="utf-8").splitlines()
        headings, _, _ = parse_markdown_structure(path)
        h2_indices = [i for i, h in enumerate(headings) if h.level == 2]
        for pos, hi in enumerate(h2_indices):
            h = headings[hi]
            # Strip optional <a id="..."></a> aliases and backticks from heading text
            raw_name = re.sub(r"<[^>]+>", "", h.text).replace("`", "").strip()
            end_line = (
                headings[h2_indices[pos + 1]].line - 1
                if pos + 1 < len(h2_indices)
                else len(lines)
            )
            if raw_name in entries:
                prev_file, _, prev_line, _, _ = entries[raw_name]
                errors.append(
                    f"[coverage] Duplicate Reference entry '{raw_name}' in {rel}:{h.line} "
                    f"(already defined in {prev_file}:{prev_line})"
                )
                continue
            entries[raw_name] = (rel, h.slug, h.line, h.line, end_line)

    return entries, errors


def check_coverage(
    all_exports: Dict[str, ExportInfo],
    ref_entries: Dict[str, Tuple[str, str, int, int, int]],
) -> List[str]:
    errors: List[str] = []
    missing = sorted(set(all_exports.keys()) - set(ref_entries.keys()))
    extra = sorted(set(ref_entries.keys()) - set(all_exports.keys()))

    for name in missing:
        info = all_exports[name]
        errors.append(
            f"[coverage] Public export '{name}' ({info.kind} in {info.header}) has no Reference entry in docs/api/"
        )
    for name in extra:
        rel, _, line, _, _ = ref_entries[name]
        errors.append(
            f"[coverage] Reference entry '{name}' at {rel}:{line} does not match any public export or CLI flag"
        )
    return errors


def extract_ast_members(ast_node: dict) -> Tuple[Set[str], Set[str], Set[str]]:
    """Returns (enum_values, public_fields, public_methods) from a Clang AST node."""
    enum_vals: Set[str] = set()
    fields: Set[str] = set()
    methods: Set[str] = set()

    kind = ast_node.get("kind")
    if kind == "EnumDecl":
        for c in ast_node.get("inner", []):
            if c.get("kind") == "EnumConstantDecl" and c.get("name"):
                enum_vals.add(c["name"])
        return enum_vals, fields, methods

    if kind == "CXXRecordDecl":
        tag = ast_node.get("tagUsed", "class")
        access = "public" if tag == "struct" else "private"
        for c in ast_node.get("inner", []):
            ck = c.get("kind")
            if ck == "AccessSpecDecl":
                access = c.get("access", access)
                continue
            if access != "public":
                continue
            cname = c.get("name", "")
            if not cname or c.get("isImplicit"):
                continue
            if ck in ("FieldDecl", "VarDecl"):
                fields.add(cname)
            elif ck == "CXXMethodDecl":
                methods.add(cname)
    return enum_vals, fields, methods


def build_signature_verification_snippet(
    entry_name: str,
    export: ExportInfo,
    sig_code: str,
    file_rel: str,
    line_no: int,
) -> Tuple[Optional[str], List[str]]:
    """Validates a Reference `cpp signature` block against the AST and emits C++ verification code."""
    errors: List[str] = []
    inc_match = re.search(r'#include\s+"(httpserver/[^"]+)"', sig_code)
    if not inc_match:
        errors.append(
            f"[examples] {file_rel}:{line_no}: signature block for '{entry_name}' must include its header "
            f'(#include "httpserver/...")'
        )
        return None, errors

    inc_header = "include/" + inc_match.group(1)
    if inc_header != export.header:
        errors.append(
            f"[examples] {file_rel}:{line_no}: signature block for '{entry_name}' includes "
            f'"{inc_match.group(1)}" but actual header is "{export.header[len("include/"):]}"'
        )

    if entry_name not in sig_code:
        errors.append(
            f"[examples] {file_rel}:{line_no}: signature block does not mention '{entry_name}'"
        )

    checks: List[str] = []
    if export.kind == "CXXRecordDecl":
        checks.append(f"  static_assert(sizeof(::httpserver::{entry_name}) > 0);")
        if export.ast_node:
            _, ast_fields, ast_methods = extract_ast_members(export.ast_node)
            # Extract the body inside the outermost { ... }; and parse semicolon-terminated
            # member declarations so multi-line function parameter lists are never misread as fields.
            body_m = re.search(r"\{(.*)\}\s*;", sig_code, re.DOTALL)
            if body_m:
                body_text = re.sub(r"//[^\n]*", "", body_m.group(1))
                # Strip access specifiers like "public:"
                body_text = re.sub(r"\b(?:public|protected|private)\s*:", "", body_text)
                for raw_stmt in body_text.split(";"):
                    stmt = " ".join(raw_stmt.split())
                    if (
                        not stmt
                        or stmt.startswith("using ")
                        or stmt.startswith("~")
                        or stmt.startswith("virtual ~")
                    ):
                        continue
                    # Method / constructor / operator declaration
                    if "(" in stmt:
                        op_m = re.search(r"\b(operator\s*(?:\(\)|=))\s*\(", stmt)
                        if op_m:
                            op_name = re.sub(r"\s+", "", op_m.group(1))
                            if "= delete" in stmt:
                                continue
                            if op_name not in ast_methods:
                                errors.append(
                                    f"[examples] {file_rel}:{line_no}: operator '{op_name}' in signature for "
                                    f"'{entry_name}' not found among public members in {export.header}"
                                )
                            continue
                        head_before_paren = stmt.split("(", 1)[0].strip()
                        mm = re.search(r"([A-Za-z_][A-Za-z0-9_]*)$", head_before_paren)
                        if mm:
                            mname = mm.group(1)
                            if mname == entry_name:
                                continue  # constructor
                            if mname not in ast_methods and mname not in ast_fields:
                                errors.append(
                                    f"[examples] {file_rel}:{line_no}: method/member '{mname}' in signature for "
                                    f"'{entry_name}' not found among public members in {export.header}"
                                )
                        continue
                    # Data field or static constexpr declaration (e.g. "std::size_t ioThreads = 0")
                    lhs = re.split(r"[={]", stmt, maxsplit=1)[0].strip()
                    fm = re.search(r"([A-Za-z_][A-Za-z0-9_]*)$", lhs)
                    if fm:
                        fname = fm.group(1)
                        if fname not in ast_fields and fname not in ast_methods:
                            errors.append(
                                f"[examples] {file_rel}:{line_no}: field '{fname}' in signature for "
                                f"'{entry_name}' not found among public fields in {export.header}"
                            )
                        else:
                            checks.append(f"  (void)&::httpserver::{entry_name}::{fname};")

    elif export.kind == "EnumDecl":
        checks.append(f"  static_assert(sizeof(::httpserver::{entry_name}) > 0);")
        if export.ast_node:
            ast_enums, _, _ = extract_ast_members(export.ast_node)
            for raw_line in sig_code.splitlines():
                stripped = raw_line.strip()
                em = re.match(r"^(k[A-Z][A-Za-z0-9_]*)\b", stripped)
                if em:
                    ev = em.group(1)
                    if ev not in ast_enums:
                        errors.append(
                            f"[examples] {file_rel}:{line_no}: enumerator '{ev}' in signature for "
                            f"'{entry_name}' not found in {export.header}"
                        )
                    else:
                        checks.append(f"  (void)::httpserver::{entry_name}::{ev};")

    elif export.kind == "TypeAliasDecl":
        checks.append(f"  using CheckedAlias_{entry_name} = ::httpserver::{entry_name};")
        checks.append(f"  static_assert(sizeof(CheckedAlias_{entry_name}) > 0);")

    elif export.kind == "VarDecl":
        checks.append(f"  (void)::httpserver::{entry_name};")

    elif export.kind == "FunctionDecl":
        # Redeclaring the exact function inside namespace httpserver lets clang++ verify
        # exact parameter types, return type, and noexcept specification.
        # Strip default argument values so Clang does not reject duplicate defaults.
        decl_lines = [
            ln
            for ln in sig_code.splitlines()
            if not ln.strip().startswith("#include")
            and not ln.strip().startswith("//")
            and ln.strip()
        ]
        decl_text = re.sub(r"\s*=\s*[^,)]+", "", "\n".join(decl_lines))
        if "namespace httpserver" in decl_text:
            snippet = f'#include "{inc_match.group(1)}"\n{decl_text}\n'
        else:
            snippet = f'#include "{inc_match.group(1)}"\nnamespace httpserver {{\n{decl_text}\n}}\n'
        return snippet, errors

    snippet = (
        f'#include "{inc_match.group(1)}"\n'
        f"namespace doc_sig_check {{\n"
        f"void check_{entry_name}() {{\n"
        + "\n".join(checks)
        + "\n}\n}\n"
    )
    return snippet, errors


def check_examples(
    doc_files: Sequence[Path],
    all_exports: Dict[str, ExportInfo],
    ref_entries: Dict[str, Tuple[str, str, int, int, int]],
    clang_bin: str,
) -> List[str]:
    """Compiles every C++ example block and verifies every Reference signature block."""
    errors: List[str] = []

    # Map (rel_file, line) -> reference entry name for docs/api/*.md
    api_ranges: Dict[str, List[Tuple[int, int, str]]] = {}
    for ename, (rel, _, _, sline, eline) in ref_entries.items():
        api_ranges.setdefault(rel, []).append((sline, eline, ename))

    def entry_at(rel: str, line: int) -> Optional[str]:
        for sline, eline, ename in api_ranges.get(rel, []):
            if sline <= line <= eline:
                return ename
        return None

    checked_blocks = 0
    compile_jobs: List[Tuple[str, int, Path]] = []

    with tempfile.TemporaryDirectory(prefix="httpserver-doc-check-") as tmpdir:
        tu_idx = 0
        for path in doc_files:
            rel = rel_posix(path)
            _, _, blocks = parse_markdown_structure(path)
            pending_preamble: Optional[CodeBlock] = None

            for blk in blocks:
                checked_blocks += 1
                if not blk.info:
                    errors.append(
                        f"[examples] {rel}:{blk.start_line}: fenced code block has no language tag; "
                        f"use 'cpp' or an explicit non-code tag ({', '.join(sorted(ALLOWED_NON_CODE_LANGS))})"
                    )
                    pending_preamble = None
                    continue

                tokens = blk.info.split()
                lang = tokens[0].lower()
                modifiers = set(t.lower() for t in tokens[1:])

                if lang in ALLOWED_NON_CODE_LANGS:
                    if pending_preamble is not None:
                        errors.append(
                            f"[examples] {rel}:{pending_preamble.start_line}: 'cpp fold-preamble' "
                            f"must be immediately followed by a 'cpp' code block"
                        )
                        pending_preamble = None
                    continue

                if lang != "cpp":
                    errors.append(
                        f"[examples] {rel}:{blk.start_line}: unknown code fence language '{blk.info}'"
                    )
                    pending_preamble = None
                    continue

                if "fold-preamble" in modifiers:
                    if pending_preamble is not None:
                        errors.append(
                            f"[examples] {rel}:{pending_preamble.start_line}: consecutive 'cpp fold-preamble' blocks"
                        )
                    pending_preamble = blk
                    continue

                if "signature" in modifiers:
                    if pending_preamble is not None:
                        errors.append(
                            f"[examples] {rel}:{pending_preamble.start_line}: 'cpp fold-preamble' "
                            f"cannot precede a 'cpp signature' block"
                        )
                        pending_preamble = None
                    ename = entry_at(rel, blk.start_line)
                    if not ename or ename not in all_exports:
                        errors.append(
                            f"[examples] {rel}:{blk.start_line}: 'cpp signature' block outside a known Reference entry"
                        )
                        continue
                    exp = all_exports[ename]
                    snippet, sig_errs = build_signature_verification_snippet(
                        ename, exp, blk.code, rel, blk.start_line
                    )
                    errors.extend(sig_errs)
                    if snippet is None:
                        continue
                    src_to_compile = snippet
                else:
                    if pending_preamble is not None:
                        src_to_compile = pending_preamble.code + "\n" + blk.code
                        pending_preamble = None
                    else:
                        src_to_compile = blk.code

                tu_idx += 1
                tu_path = Path(tmpdir) / f"doc_block_{tu_idx}.cpp"
                tu_path.write_text(src_to_compile, encoding="utf-8")
                compile_jobs.append((rel, blk.start_line, tu_path))

            if pending_preamble is not None:
                errors.append(
                    f"[examples] {rel}:{pending_preamble.start_line}: trailing 'cpp fold-preamble' with no following 'cpp' block"
                )

        def run_compile(job: Tuple[str, int, Path]) -> Optional[str]:
            j_rel, j_line, j_path = job
            res = subprocess.run(
                [
                    clang_bin,
                    "-std=c++17",
                    f"-I{REPO_ROOT / 'include'}",
                    "-fsyntax-only",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    str(j_path),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            if res.returncode != 0:
                return f"[examples] {j_rel}:{j_line}: C++ compile check failed:\n{res.stderr.strip()}"
            return None

        max_workers = min(8, (os.cpu_count() or 4))
        with concurrent.futures.ThreadPoolExecutor(max_workers=max_workers) as pool:
            for err_msg in pool.map(run_compile, compile_jobs):
                if err_msg:
                    errors.append(err_msg)

        # Ensure every C++ Reference entry has at least one `cpp signature` block.
        for ename, (rel, _, hline, sline, eline) in ref_entries.items():
            exp = all_exports.get(ename)
            if not exp or exp.kind == "CliFlag":
                continue
            _, _, blocks = parse_markdown_structure(REPO_ROOT / rel)
            has_sig = any(
                sline <= b.start_line <= eline and b.info.lower() == "cpp signature"
                for b in blocks
            )
            if not has_sig:
                errors.append(
                    f"[examples] {rel}:{hline}: Reference entry '{ename}' is missing a checked 'cpp signature' block"
                )

    print(f"  examples: inspected {checked_blocks} code blocks, compiled {len(compile_jobs)} C++ blocks/signatures")
    return errors


def strip_fenced_blocks(lines: Sequence[str]) -> List[Tuple[int, str]]:
    """Returns (line_no, line) outside fenced code blocks."""
    out: List[Tuple[int, str]] = []
    in_fence = False
    fence_marker = ""
    for idx, line in enumerate(lines, start=1):
        if not in_fence:
            fm = re.match(r"^(\s*)(`{3,}|~{3,})", line)
            if fm:
                in_fence = True
                fence_marker = fm.group(2)
                continue
            out.append((idx, line))
        else:
            close_pat = rf"^\s*{re.escape(fence_marker[0])}{{{len(fence_marker)},}}\s*$"
            if re.match(close_pat, line):
                in_fence = False
    return out


def check_links(
    doc_files: Sequence[Path],
) -> Tuple[List[str], Dict[str, Set[str]]]:
    """Validates all internal Markdown links and heading anchors. Returns (errors, page_anchors)."""
    errors: List[str] = []
    page_anchors: Dict[str, Set[str]] = {}

    for path in doc_files:
        rel = rel_posix(path)
        headings, explicit_ids, _ = parse_markdown_structure(path)
        page_anchors[rel] = {h.slug for h in headings} | explicit_ids

    link_re = re.compile(r"(?<!!)\[([^\]]*)\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")

    for path in doc_files:
        rel = rel_posix(path)
        lines = path.read_text(encoding="utf-8").splitlines()
        for line_no, line in strip_fenced_blocks(lines):
            # Ignore inline code spans when scanning for links
            line_no_code = re.sub(r"`[^`]*`", lambda m: " " * len(m.group(0)), line)
            # Actually links often have inline code in label: [`Server`](../api/net.md#server)
            # So scan original line, skipping links inside backtick spans only.
            # Find code span ranges first.
            code_ranges: List[Tuple[int, int]] = []
            for cm in re.finditer(r"`[^`]+`", line):
                code_ranges.append((cm.start(), cm.end()))

            for lm in link_re.finditer(line):
                # Skip if the '(' of the URL falls inside a backtick span
                paren_pos = lm.start(2)
                if any(s <= paren_pos < e for s, e in code_ranges):
                    continue
                target = lm.group(2)
                if target.startswith(("http://", "https://", "mailto:")):
                    continue
                if target.startswith("#"):
                    target_rel = rel
                    anchor = target[1:]
                else:
                    if "#" in target:
                        path_part, anchor = target.split("#", 1)
                    else:
                        path_part, anchor = target, ""
                    resolved = posixpath.normpath(
                        posixpath.join(posixpath.dirname(rel), path_part)
                    )
                    target_rel = resolved
                    target_path = REPO_ROOT / target_rel
                    if not target_path.exists():
                        errors.append(
                            f"[links] {rel}:{line_no}: broken link target '{target}' (resolved '{target_rel}')"
                        )
                        continue
                    if anchor and target_rel not in page_anchors:
                        # Non-docs markdown file (e.g. GLOSSARY.md, docs/adr/...)
                        if target_path.suffix == ".md":
                            th, tids, _ = parse_markdown_structure(target_path)
                            page_anchors[target_rel] = {h.slug for h in th} | tids
                        else:
                            errors.append(
                                f"[links] {rel}:{line_no}: anchor '#{anchor}' on non-markdown target '{target_rel}'"
                            )
                            continue

                if anchor:
                    anchors = page_anchors.get(target_rel, set())
                    if anchor not in anchors:
                        errors.append(
                            f"[links] {rel}:{line_no}: broken anchor '#{anchor}' in '{target_rel}'"
                        )

    return errors, page_anchors


def check_cross_links(
    all_exports: Dict[str, ExportInfo],
    ref_entries: Dict[str, Tuple[str, str, int, int, int]],
) -> List[str]:
    """Enforces cross-link rules from links.md."""
    errors: List[str] = []
    export_names = set(all_exports.keys())

    # 1. In Quick Start, Learn, and Guides: every inline-code mention of a public export
    #    or CLI flag MUST link to its Reference entry.
    # Pattern matches either a linked code span [`...`](url) or a bare code span `...`
    token_re = re.compile(r"\[`([^`]+)`\]\(([^)\s]+)\)|`([^`]+)`")

    for rel_dir in CROSSLINK_SOURCE_DIRS:
        d = REPO_ROOT / rel_dir
        if not d.exists():
            continue
        for path in sorted(d.glob("*.md")):
            rel = rel_posix(path)
            lines = path.read_text(encoding="utf-8").splitlines()
            for line_no, line in strip_fenced_blocks(lines):
                # Skip headings themselves (headings shouldn't contain links unless desired)
                if re.match(r"^\s*#{1,6}\s+", line):
                    continue
                for m in token_re.finditer(line):
                    if m.group(1) is not None:
                        # Linked inline code: [`code`](target)
                        code_text = m.group(1).strip()
                        target = m.group(2).strip()
                        matched_export = _match_export_token(code_text, export_names)
                        if matched_export and matched_export in ref_entries:
                            exp_file, exp_slug, _, _, _ = ref_entries[matched_export]
                            if "#" in target:
                                tp, ta = target.split("#", 1)
                            else:
                                tp, ta = target, ""
                            resolved = posixpath.normpath(
                                posixpath.join(posixpath.dirname(rel), tp)
                            )
                            if resolved != exp_file or ta != exp_slug:
                                errors.append(
                                    f"[cross-links] {rel}:{line_no}: mention of '{matched_export}' "
                                    f"links to '{target}', expected '{exp_file}#{exp_slug}'"
                                )
                    else:
                        # Bare inline code: `code`
                        code_text = m.group(3).strip()
                        matched_export = _match_export_token(code_text, export_names)
                        if matched_export:
                            exp_file, exp_slug, _, _, _ = ref_entries.get(
                                matched_export, ("docs/api/...", gfm_slugify(matched_export), 0, 0, 0)
                            )
                            errors.append(
                                f"[cross-links] {rel}:{line_no}: unlinked mention `{code_text}` "
                                f"of public export '{matched_export}' (link to {exp_file}#{exp_slug})"
                            )

    # 2. Every Reference entry in docs/api/*.md MUST link to at least one Learn heading.
    learn_link_re = re.compile(r"\[[^\]]+\]\(\.\./learn/[^)#\s]+\.md#[^)\s]+\)")
    for ename, (rel, _, hline, sline, eline) in sorted(ref_entries.items()):
        lines = (REPO_ROOT / rel).read_text(encoding="utf-8").splitlines()
        section_text = "\n".join(lines[sline - 1 : eline])
        if not learn_link_re.search(section_text):
            errors.append(
                f"[cross-links] {rel}:{hline}: Reference entry '{ename}' has no link to a Learn heading (../learn/*.md#...)"
            )

    # 3. Every Guide in docs/guides/*.md MUST link to at least one Learn heading.
    guides_dir = REPO_ROOT / "docs/guides"
    if guides_dir.exists():
        for path in sorted(guides_dir.glob("*.md")):
            rel = rel_posix(path)
            text = path.read_text(encoding="utf-8")
            if not learn_link_re.search(text):
                errors.append(
                    f"[cross-links] {rel}: Guide has no link to any Learn heading (../learn/*.md#...)"
                )

    return errors


def _match_export_token(code_text: str, export_names: Set[str]) -> Optional[str]:
    """Identifies if an inline-code token names a public export or CLI flag."""
    # Exact match (e.g. `Server`, `--io-threads`)
    if code_text in export_names:
        return code_text
    # CLI flag with value (e.g. `--slow-mode=worker` or `--port=8080`)
    if code_text.startswith("--"):
        flag = code_text.split("=", 1)[0].split(" ", 1)[0]
        if flag in export_names:
            return flag
        return None
    # Strip trailing () for function mentions like `buildInfo()`
    bare = code_text[:-2] if code_text.endswith("()") else code_text
    if bare in export_names:
        return bare
    # Qualified `httpserver::Export` or `Export::member` or `Export::member()`
    cleaned = bare[len("httpserver::") :] if bare.startswith("httpserver::") else bare
    head = cleaned.split("::", 1)[0]
    if head in export_names:
        return head
    return None


def generate_url_list(doc_files: Sequence[Path]) -> List[str]:
    """Generates sorted canonical list of published pages and page#anchor entries."""
    urls: List[str] = []
    for path in sorted(doc_files, key=rel_posix):
        rel = rel_posix(path)
        urls.append(rel)
        headings, explicit_ids, _ = parse_markdown_structure(path)
        seen_anchors: Set[str] = set()
        for h in headings:
            seen_anchors.add(h.slug)
            urls.append(f"{rel}#{h.slug}")
        for aid in sorted(explicit_ids):
            if aid not in seen_anchors:
                urls.append(f"{rel}#{aid}")
    return urls


def check_urls_and_redirects(
    doc_files: Sequence[Path],
    page_anchors: Dict[str, Set[str]],
    update_urls: bool,
) -> List[str]:
    errors: List[str] = []
    current_urls = generate_url_list(doc_files)
    current_set = set(current_urls)
    current_pages = {u for u in current_urls if "#" not in u}

    if update_urls:
        URLS_FILE.write_text("\n".join(current_urls) + "\n", encoding="utf-8")
        if not REDIRECTS_FILE.exists():
            REDIRECTS_FILE.write_text(
                json.dumps({"pages": {}, "anchors": {}}, indent=2) + "\n",
                encoding="utf-8",
            )
        print(f"  urls: updated {rel_posix(URLS_FILE)} ({len(current_urls)} URLs)")
        return errors

    if not URLS_FILE.exists():
        errors.append(
            f"[redirects] Missing committed URL list {rel_posix(URLS_FILE)}; "
            f"run 'python3 scripts/check-docs.py --update-urls'"
        )
        return errors

    if not REDIRECTS_FILE.exists():
        errors.append(f"[redirects] Missing {rel_posix(REDIRECTS_FILE)}")
        return errors

    committed_urls = [
        ln.strip() for ln in URLS_FILE.read_text(encoding="utf-8").splitlines() if ln.strip()
    ]
    committed_set = set(committed_urls)

    redirects_data = json.loads(REDIRECTS_FILE.read_text(encoding="utf-8"))
    page_redirects: Dict[str, str] = redirects_data.get("pages", {})
    anchor_redirects: Dict[str, str] = redirects_data.get("anchors", {})

    # Validate all redirect targets exist
    for src, dst in page_redirects.items():
        if dst not in current_pages:
            errors.append(
                f"[redirects] Page redirect '{src}' -> '{dst}' points to a non-existent page"
            )
    for src, dst in anchor_redirects.items():
        if "#" in dst:
            dst_page, dst_anchor = dst.split("#", 1)
            if dst_page not in current_pages or dst_anchor not in page_anchors.get(dst_page, set()):
                errors.append(
                    f"[redirects] Anchor redirect '{src}' -> '{dst}' points to a non-existent anchor"
                )
        elif dst not in current_pages:
            errors.append(
                f"[redirects] Anchor redirect '{src}' -> '{dst}' points to a non-existent fallback page"
            )

    # Check removed pages/anchors have redirects/aliases
    removed = sorted(committed_set - current_set)
    for url in removed:
        if "#" not in url:
            if url not in page_redirects:
                errors.append(
                    f"[redirects] Removed page '{url}' has no redirect in docs/redirects.json['pages']"
                )
        else:
            page, old_anchor = url.split("#", 1)
            # If the whole page moved, page redirect covers it only if anchor redirect is also recorded
            # or the old anchor exists on the redirected page.
            if url in anchor_redirects:
                dst = anchor_redirects[url]
                if "#" in dst:
                    dst_page, _ = dst.split("#", 1)
                    if old_anchor not in page_anchors.get(dst_page, set()):
                        errors.append(
                            f"[redirects] Removed anchor '{url}' redirected to '{dst}', "
                            f'but {dst_page} is missing alias <a id="{old_anchor}"></a>'
                        )
            elif page in page_redirects and old_anchor in page_anchors.get(page_redirects[page], set()):
                continue
            else:
                errors.append(
                    f"[redirects] Removed anchor '{url}' has no alias in docs/redirects.json['anchors']"
                )

    if current_urls != committed_urls:
        added = sorted(current_set - committed_set)
        if added:
            errors.append(
                f"[redirects] {rel_posix(URLS_FILE)} is out of date ({len(added)} new URL(s), "
                f"e.g. '{added[0]}'). Run 'python3 scripts/check-docs.py --update-urls'"
            )
        elif not removed:
            errors.append(
                f"[redirects] {rel_posix(URLS_FILE)} ordering differs from generated list; "
                f"run 'python3 scripts/check-docs.py --update-urls'"
            )

    return errors


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify repository user documentation.")
    parser.add_argument(
        "--update-urls",
        action="store_true",
        help="Regenerate docs/urls.txt from current documentation files.",
    )
    parser.add_argument(
        "--clang",
        default="clang++",
        help="Path to clang++ compiler binary (default: clang++).",
    )
    args = parser.parse_args()

    doc_files = discover_doc_files()
    api_files = sorted((REPO_ROOT / "docs/api").glob("*.md")) if (REPO_ROOT / "docs/api").exists() else []

    print("Checking repository documentation...")
    cpp_exports = extract_cpp_exports(args.clang)
    cli_flags = extract_cli_flags()
    all_exports = {**cpp_exports, **cli_flags}
    print(
        f"  exports: {len(cpp_exports)} C++ public exports + {len(cli_flags)} CLI flags "
        f"= {len(all_exports)} total"
    )

    ref_entries, ref_parse_errors = parse_reference_entries(api_files)

    all_errors: List[str] = []
    all_errors.extend(ref_parse_errors)
    all_errors.extend(check_coverage(all_exports, ref_entries))
    all_errors.extend(check_examples(doc_files, all_exports, ref_entries, args.clang))
    link_errors, page_anchors = check_links(doc_files)
    all_errors.extend(link_errors)
    all_errors.extend(check_cross_links(all_exports, ref_entries))
    all_errors.extend(check_urls_and_redirects(doc_files, page_anchors, args.update_urls))

    if all_errors:
        print(f"\nFAIL: {len(all_errors)} documentation check error(s):", file=sys.stderr)
        for err in all_errors:
            print(f"  - {err}", file=sys.stderr)
        return 1

    print(
        f"PASS: all 5 documentation checks passed across {len(doc_files)} pages "
        f"and {len(ref_entries)} Reference entries."
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
