#!/usr/bin/env python3
"""Generate the derivable tables in docs/ from their single source of truth.

Each block lives between the markers

    <!-- BEGIN GENERATED: <name> (tools/gen_docs.py) -->
    ...
    <!-- END GENERATED -->

and each has exactly one source:

  * ``device_error_codes`` -- the ``IOLINK_DEVICE_*`` enums in
    ``include/iolinki/device.h`` (verbatim C, so item order and comments match).
  * ``dll_stats`` -- ``iolink_dll_stats_t`` in ``include/iolinki/dll.h``; the
    meaning column is the member's trailing ``/**< ... */`` comment.
  * ``public_api`` -- every function declared in ``include/iolinki/*.h``
    (``internal/`` excluded), including ``static inline`` definitions, which
    are part of the public API as well. Typedefs, macro constants, struct
    members and function-pointer types are not functions and are skipped.
  * ``shared_ownership`` -- ``tools/shared_fields.csv``
    (``struct,field,category,writer,reader,note``). The CSV is required: a
    missing file is an error, because an empty ownership table would read as
    "nothing is shared" instead of "the data is missing".
  * ``spec_constants`` -- ``tests/spec_constants.csv`` (``clause,symbol,...``),
    grouped by clause in first-appearance order.
  * ``conformance_counts`` / ``conformance_counts_readme`` -- the ``status``
    column of ``tests/conformance_audit.csv``; the same numbers in
    ``docs/SPEC_CONFORMANCE.md`` and ``README.md``.
  * ``direct_visibility`` -- ``tests/conformance_audit.csv``: the ``direct``
    rows that no other part of ``docs/SPEC_CONFORMANCE.md`` names by case ID,
    test file or test function. The block itself is excluded from that search,
    so the table stays stable across regenerations.

Prose is never generated. The block itself must already exist in the document:
``--write`` rewrites its contents, ``--check`` compares them byte for byte. A
missing block, a duplicate BEGIN/END pair or an unknown block name is a hard
failure -- there is no fallback that silently appends or drops a table.

Usage:
    tools/gen_docs.py --check              # verify every committed block
    tools/gen_docs.py --write              # regenerate every block
    tools/gen_docs.py --selftest           # verify the check itself
    tools/gen_docs.py --check --block dll_stats
"""

from __future__ import annotations

import argparse
import csv
import re
import shutil
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FIXTURE = ROOT / "tools" / "fixtures" / "docs" / "gen"
DEVICE_HEADER = Path("include/iolinki/device.h")
DLL_HEADER = Path("include/iolinki/dll.h")
SHARED_FIELDS = Path("tools/shared_fields.csv")
SPEC_CONSTANTS = Path("tests/spec_constants.csv")
CONFORMANCE_AUDIT = Path("tests/conformance_audit.csv")
CONFORMANCE_DOC = Path("docs/SPEC_CONFORMANCE.md")
README = Path("README.md")


class DocsError(Exception):
    """A generated block cannot be produced; the message says why."""


@dataclass(frozen=True)
class BlockLocation:
    """Where a block belongs in the prose (used for reports and --check)."""

    path: str
    anchor: str


BLOCKS = {
    "device_error_codes": BlockLocation(
        "docs/API_INTEGRATION.md",
        "「### 3.3 初始化错误码」小节，替换现有的 ```c 枚举块",
    ),
    "dll_stats": BlockLocation(
        "docs/API_INTEGRATION.md",
        "「### 3.4 DLL 统计（裸 DLL 集成）」小节，表体",
    ),
    "public_api": BlockLocation(
        "docs/API_INTEGRATION.md",
        "「## 11. 其他公开头文件与适配器」小节，清单之前",
    ),
    "shared_ownership": BlockLocation(
        "docs/CODE_FLOW.md",
        "「## 3. 上下文拓扑与所有权」末尾，生命周期段落之后",
    ),
    "spec_constants": BlockLocation(
        "docs/SPEC_CONFORMANCE.md",
        "「## Spec constants」小节，条款表表体",
    ),
    "conformance_counts": BlockLocation(
        "docs/SPEC_CONFORMANCE.md",
        "开头「Final audit disposition ...」段落的计数句",
    ),
    "conformance_counts_readme": BlockLocation(
        "README.md",
        "「## IO-Link V1.1.5 Conformance」小节，当前统计段落",
    ),
    "direct_visibility": BlockLocation(
        "docs/SPEC_CONFORMANCE.md",
        "「## Direct case visibility index」小节，表体",
    ),
}

BLOCK_NAMES = tuple(BLOCKS)

BEGIN_RE = re.compile(r"<!-- BEGIN GENERATED: (\S+) \(tools/gen_docs\.py\) -->")
END_MARKER = "<!-- END GENERATED -->"
MARKER_RE = re.compile(r"<!-- BEGIN GENERATED: .*? -->|" + re.escape(END_MARKER))

CATEGORIES = {"c_", "m_", "i_", "b_"}
SHARED_HEADER = ["struct", "field", "category", "writer", "reader", "note"]
SPEC_HEADER = ["clause", "symbol", "expected", "note"]
AUDIT_COLUMNS = [
    "case_id",
    "title",
    "status",
    "unit_test_file",
    "unit_test_function",
    "scope",
]
AUDIT_STATUSES = ("direct", "n/a", "out-of-scope")
STATS_MEMBER_RE = re.compile(
    r"([A-Za-z_]\w*(?:\s+[A-Za-z_]\w*)*\s*\*?)\s+([A-Za-z_]\w*)\s*;"
    r"\s*/\*\*<(?P<doc>.*?)\*/",
    re.DOTALL,
)
ENUM_RE = re.compile(r"typedef\s+enum\s*\{(?P<body>[^{}]*)\}\s*(?P<name>\w+)\s*;")
STATS_END_RE = re.compile(r"\}\s*iolink_dll_stats_t\s*;")
FUNCTION_RE = re.compile(r"(?<![*\w])([a-z_]\w*)\s*\(")
FUNCTION_POINTER_RETURN_RE = re.compile(
    r"^[A-Za-z_][A-Za-z0-9_ \t*]*\(\s*\*\s*([a-z_]\w*)\s*\("
)
FUNCTION_KEYWORDS = {
    "void",
    "const",
    "char",
    "short",
    "int",
    "long",
    "float",
    "double",
    "signed",
    "unsigned",
    "struct",
    "enum",
    "union",
    "bool",
    "size_t",
    "if",
    "for",
    "while",
    "switch",
    "return",
    "sizeof",
}


# --- C source scanning ------------------------------------------------------


@dataclass(frozen=True)
class Comment:
    start: int
    end: int
    text: str


def mask_comments(text: str) -> tuple[str, list[Comment]]:
    """Blank C comments while preserving every offset, and collect them."""
    out: list[str] = []
    comments: list[Comment] = []
    index = 0
    length = len(text)
    state = "code"
    comment_start = 0
    while index < length:
        char = text[index]
        following = text[index + 1] if index + 1 < length else ""
        if state == "line":
            if char == "\\" and following == "\n":
                out.append("  ")
                index += 2
                continue
            if char == "\n":
                out.append("\n")
                comments.append(Comment(comment_start, index, text[comment_start:index]))
                state = "code"
            else:
                out.append(" ")
            index += 1
            continue
        if state == "block":
            if char == "*" and following == "/":
                out.append("  ")
                index += 2
                comments.append(Comment(comment_start, index, text[comment_start:index]))
                state = "code"
                continue
            out.append("\n" if char == "\n" else " ")
            index += 1
            continue
        if char == "/" and following == "/":
            comment_start = index
            out.append("  ")
            index += 2
            state = "line"
            continue
        if char == "/" and following == "*":
            comment_start = index
            out.append("  ")
            index += 2
            state = "block"
            continue
        if char in {'"', "'"}:
            # Literals are data, never declarations: blank them so a parenthesis
            # or brace inside a string cannot corrupt statement scanning.
            quote = char
            out.append(" ")
            index += 1
            while index < length:
                current = text[index]
                if current == "\\" and index + 1 < length:
                    out.append("\n" if current == "\n" else " ")
                    out.append("\n" if text[index + 1] == "\n" else " ")
                    index += 2
                    continue
                out.append("\n" if current == "\n" else " ")
                index += 1
                if current == quote:
                    break
            continue
        out.append(char)
        index += 1
    if state in {"line", "block"}:
        comments.append(Comment(comment_start, length, text[comment_start:length]))
    return "".join(out), comments


def mask_preprocessor(text: str) -> str:
    """Blank preprocessor directives (including continuation lines)."""
    lines = text.split("\n")
    out: list[str] = []
    in_directive = False
    for line in lines:
        if in_directive or line.lstrip().startswith("#"):
            out.append(" " * len(line))
            in_directive = line.rstrip().endswith("\\")
        else:
            out.append(line)
    return "\n".join(out)


def iter_statements(masked: str):
    """Yield (start, end) spans of top-level statements and brace blocks."""
    start = 0
    brace = 0
    paren = 0
    bracket = 0
    for index, char in enumerate(masked):
        if char == "{":
            brace += 1
        elif char == "}":
            brace = max(0, brace - 1)
            if brace == 0:
                yield start, index + 1
                start = index + 1
        elif char == "(":
            paren += 1
        elif char == ")":
            paren = max(0, paren - 1)
        elif char == "[":
            bracket += 1
        elif char == "]":
            bracket = max(0, bracket - 1)
        elif char == ";" and brace == 0 and paren == 0 and bracket == 0:
            yield start, index + 1
            start = index + 1


def normalize_comment(comment: str) -> str:
    """Strip comment delimiters and leading asterisks; keep the prose."""
    body = comment.strip()
    body = re.sub(r"^/\*+!?<?", "", body)
    body = re.sub(r"\*+/\s*$", "", body)
    lines = [re.sub(r"^\s*\*+ ?", "", line).strip() for line in body.split("\n")]
    return "\n".join(lines).strip()


def is_cjk(char: str) -> bool:
    return "\u3000" <= char <= "\u9fff" or "\uff00" <= char <= "\uffef"


def flatten(text: str) -> str:
    """Join wrapped comment lines, without a space next to CJK characters."""
    joined = ""
    for line in text.split("\n"):
        line = line.strip()
        if not line:
            continue
        if joined and not is_cjk(joined[-1]) and not is_cjk(line[0]):
            joined += " "
        joined += line
    return joined


def first_sentence(text: str) -> str:
    text = flatten(text)
    match = re.match(r"(.+?[。.!?])(?:\s|$)", text)
    return match.group(1) if match else text


def strip_inline_tags(text: str) -> str:
    return re.sub(r"@(?:p|ref|c|a|b|e)\s+", "", text)


def comment_description(comment: Comment) -> str:
    body = normalize_comment(comment.text)
    if not body:
        return ""
    if body.startswith(("@file", "@defgroup", "@name", "@{", "@}")):
        return ""
    for paragraph in re.split(r"\n\s*\n", body):
        brief = re.match(r"\s*@brief\s+(.*)", paragraph, re.DOTALL)
        if brief:
            text = re.split(r"\n\s*@[A-Za-z]+", brief.group(1), maxsplit=1)[0]
            return strip_inline_tags(flatten(text))
    if body.startswith("@"):
        return ""
    prose = re.split(r"\n\s*@[A-Za-z]+", body, maxsplit=1)[0]
    lowered = prose.lower()
    if lowered.lstrip().startswith(
        ("clang-format", "nolint", "cppcheck", "end of", "begin ", "end ")
    ):
        return ""
    prose = re.sub(r"^-+$", "", prose).strip()
    if not prose or not re.search(r"[A-Za-z0-9\u4e00-\u9fff]", prose):
        return ""
    return strip_inline_tags(first_sentence(prose))


def preceding_comment(
    comments: list[Comment], masked: str, original: str, position: int
) -> Comment | None:
    for comment in reversed(comments):
        if comment.end > position:
            continue
        if masked[comment.end:position].strip():
            return None
        # A comment immediately above a macro directive documents the macro,
        # not the declaration below. Conditional wrappers (#if/#endif) are
        # allowed: a feature-gated declaration keeps its documentation.
        tail = original[comment.end:position].lstrip()
        if re.match(r"#\s*(?:define|undef|include)\b", tail):
            return None
        return comment
    return None


def public_functions(source: str) -> list[tuple[str, str]]:
    """Return (function name, description) for public declarations in `source`."""
    masked, comments = mask_comments(source)
    masked = mask_preprocessor(masked)
    # `extern "C" {` is a linkage wrapper, not a scope that hides declarations.
    masked = re.sub(
        r"\bextern\s*\{", lambda match: " " * len(match.group(0)), masked
    )
    found: list[tuple[str, str]] = []
    for start, end in iter_statements(masked):
        chunk = masked[start:end]
        stripped = chunk.lstrip()
        if not stripped:
            continue
        offset = start + (len(chunk) - len(stripped))
        # A bare macro line (IOLINK_ASSUME_NONNULL_BEGIN, ...) can precede the
        # first declaration without a semicolon; it is not part of the type.
        glue = re.match(r"(?:[ \t]*[A-Z_][A-Z0-9_]*[ \t]*\n)+", stripped)
        if glue:
            stripped = stripped[glue.end() :].lstrip()
            offset = start + (len(chunk) - len(stripped))
        if stripped.startswith("typedef"):
            continue
        words = re.findall(r"[A-Za-z_]\w*", stripped)
        if not words:
            continue
        # `static inline` in a public header is public API. A plain `static`
        # definition (data, or a file-local helper) is not.
        if "static" in words and "inline" not in words:
            continue
        name = None
        pointer_match = FUNCTION_POINTER_RETURN_RE.search(stripped)
        match = pointer_match if pointer_match else FUNCTION_RE.search(stripped)
        if match:
            name = match.group(1)
        if not name or name in FUNCTION_KEYWORDS:
            continue
        comment = preceding_comment(comments, masked, source, offset)
        found.append((name, comment_description(comment) if comment else ""))
    return found


# Same label grammar as tools/check_conformance_traceability.py; a clause the
# checker rejects must not reach the table either.
SPEC_CLAUSE_RE = r"(?:Table\s+(?:[A-D]\.)?\d+(?:\.\d+)*|[A-D](?:\.\d+)+|\d+(?:\.\d+)+)"

# --- Markdown helpers -------------------------------------------------------


def md_cell(text: str) -> str:
    return " ".join(text.replace("|", "\\|").split())


def code(text: str) -> str:
    """Wrap text in an inline code span; refuse text that would break the span."""
    if "`" in text or "|" in text or "\n" in text:
        raise DocsError(f"cannot render {text!r} as inline code")
    return f"`{text}`"


# --- Renderers --------------------------------------------------------------


def render_device_error_codes(root: Path) -> str:
    path = root / DEVICE_HEADER
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise DocsError(f"cannot read {DEVICE_HEADER}: {exc}") from exc
    enums: list[str] = []
    matches = list(ENUM_RE.finditer(text))
    declared = len(re.findall(r"\btypedef\s+enum\b", text))
    if len(matches) != declared:
        raise DocsError(
            f"{DEVICE_HEADER}: {declared} typedef enum(s) but {len(matches)} parsed; "
            "an enum body contains a brace in a comment or is not a plain typedef"
        )
    for match in matches:
        body = match.group("body")
        if not re.search(r"^\s*IOLINK_DEVICE_[A-Z0-9_]+\s*=", body, re.MULTILINE):
            continue
        enums.append(text[match.start() : match.end()])
    if not enums:
        raise DocsError(f"{DEVICE_HEADER}: no enum with IOLINK_DEVICE_* values")
    return "```c\n" + "\n\n".join(enums) + "\n```"


def render_dll_stats(root: Path) -> str:
    path = root / DLL_HEADER
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise DocsError(f"cannot read {DLL_HEADER}: {exc}") from exc
    struct = STATS_END_RE.search(text)
    if struct is None:
        raise DocsError(f"{DLL_HEADER}: iolink_dll_stats_t struct not found")
    open_brace = text.rfind("{", 0, struct.start())
    typedef = text.rfind("typedef struct", 0, open_brace) if open_brace >= 0 else -1
    if open_brace < 0 or typedef < 0:
        raise DocsError(f"{DLL_HEADER}: iolink_dll_stats_t is not a plain typedef struct")
    if text[typedef:open_brace].strip() != "typedef struct":
        raise DocsError(f"{DLL_HEADER}: iolink_dll_stats_t is not a plain typedef struct")
    body = text[open_brace + 1 : struct.start()]
    if "{" in body or "}" in body:
        raise DocsError(f"{DLL_HEADER}: iolink_dll_stats_t must not contain nested braces")
    rows: list[tuple[str, str, str]] = []
    consumed = 0
    for match in STATS_MEMBER_RE.finditer(body):
        leftover = body[consumed : match.start()].strip()
        if leftover:
            raise DocsError(
                f"{DLL_HEADER}: cannot parse iolink_dll_stats_t member near {leftover!r}"
            )
        member_type = " ".join(match.group(1).split())
        member_name = match.group(2)
        meaning = md_cell(
            strip_inline_tags(flatten(normalize_comment("/**<" + match.group("doc") + "*/")))
        )
        if not meaning:
            raise DocsError(
                f"{DLL_HEADER}: iolink_dll_stats_t::{member_name} has no /**< ... */ comment"
            )
        rows.append((member_name, member_type, meaning))
        consumed = match.end()
    leftover = body[consumed:].strip()
    if leftover:
        raise DocsError(f"{DLL_HEADER}: cannot parse iolink_dll_stats_t member near {leftover!r}")
    if not rows:
        raise DocsError(f"{DLL_HEADER}: iolink_dll_stats_t has no members")
    lines = ["| 字段 | 类型 | 含义 |", "| :--- | :--- | :--- |"]
    lines += [
        f"| {code(name)} | {code(member_type)} | {meaning} |"
        for name, member_type, meaning in rows
    ]
    return "\n".join(lines)


def render_public_api(root: Path) -> str:
    include = root / "include" / "iolinki"
    headers = sorted(include.glob("*.h"))
    if not headers:
        raise DocsError("include/iolinki/*.h: no public headers found")
    rows: list[tuple[str, str, str]] = []
    for header in headers:
        try:
            source = header.read_text(encoding="utf-8")
        except OSError as exc:
            raise DocsError(f"cannot read {header.relative_to(root)}: {exc}") from exc
        for name, description in public_functions(source):
            rows.append((header.relative_to(root).as_posix(), name, description))
    if not rows:
        raise DocsError("include/iolinki/*.h: no public function declarations found")
    lines = ["| 头文件 | 公开函数 | 说明 |", "| :--- | :--- | :--- |"]
    lines += [
        f"| {code(header)} | {code(name + '()')} | {md_cell(description)} |"
        for header, name, description in rows
    ]
    return "\n".join(lines)


def read_shared_fields(root: Path) -> list[dict[str, str]]:
    path = root / SHARED_FIELDS
    if not path.is_file():
        raise DocsError(
            f"{SHARED_FIELDS} is missing; the shared_ownership table has no source of "
            "truth (create the CSV, do not hand-write the table)"
        )
    with path.open(encoding="utf-8", newline="") as stream:
        reader = csv.reader(stream)
        try:
            header = next(reader)
        except StopIteration as exc:
            raise DocsError(f"{SHARED_FIELDS}: empty file") from exc
        if header != SHARED_HEADER:
            raise DocsError(
                f"{SHARED_FIELDS}: expected header {','.join(SHARED_HEADER)}, "
                f"got {','.join(header)}"
            )
        rows: list[dict[str, str]] = []
        for line_number, fields in enumerate(reader, start=2):
            if not fields or all(not field.strip() for field in fields):
                continue
            if len(fields) != len(SHARED_HEADER):
                raise DocsError(
                    f"{SHARED_FIELDS}:{line_number}: expected {len(SHARED_HEADER)} columns, "
                    f"got {len(fields)}"
                )
            row = dict(zip(SHARED_HEADER, (field.strip() for field in fields)))
            if not row["struct"] or not row["field"]:
                raise DocsError(f"{SHARED_FIELDS}:{line_number}: struct and field are required")
            if row["category"] not in CATEGORIES:
                raise DocsError(
                    f"{SHARED_FIELDS}:{line_number}: category {row['category']!r} "
                    f"is not one of {', '.join(sorted(CATEGORIES))}"
                )
            rows.append(row)
    if not rows:
        raise DocsError(f"{SHARED_FIELDS}: no field rows")
    return rows


def render_shared_ownership(root: Path) -> str:
    rows = read_shared_fields(root)
    lines = ["| 字段 | 类别 | 写者 | 读者 | 说明 |", "| :--- | :--- | :--- | :--- | :--- |"]
    for row in rows:
        field = code(f"{row['struct']}.{row['field']}")
        lines.append(
            f"| {field} | {code(row['category'])} | {md_cell(row['writer'])} | "
            f"{md_cell(row['reader'])} | {md_cell(row['note'])} |"
        )
    return "\n".join(lines)


def read_spec_constants(root: Path) -> list[tuple[str, str]]:
    """Return (clause, symbol) per data row of tests/spec_constants.csv."""
    path = root / SPEC_CONSTANTS
    if not path.is_file():
        raise DocsError(
            f"{SPEC_CONSTANTS} is missing; the spec constants table has no source of truth"
        )
    with path.open(encoding="utf-8", newline="") as stream:
        reader = csv.reader(stream)
        try:
            header = next(reader)
        except StopIteration as exc:
            raise DocsError(f"{SPEC_CONSTANTS}: empty file") from exc
        if header != SPEC_HEADER:
            raise DocsError(
                f"{SPEC_CONSTANTS}: expected header {','.join(SPEC_HEADER)}, "
                f"got {','.join(header)}"
            )
        rows: list[tuple[str, str]] = []
        for line_number, fields in enumerate(reader, start=2):
            if not fields or all(not field.strip() for field in fields):
                continue
            if fields[0].lstrip().startswith("#"):
                continue
            if len(fields) != len(SPEC_HEADER):
                raise DocsError(
                    f"{SPEC_CONSTANTS}:{line_number}: expected {len(SPEC_HEADER)} columns, "
                    f"got {len(fields)}"
                )
            clause = fields[0].strip()
            symbol = fields[1].strip()
            if not clause or not symbol:
                raise DocsError(f"{SPEC_CONSTANTS}:{line_number}: clause and symbol are required")
            if not re.fullmatch(SPEC_CLAUSE_RE, clause):
                raise DocsError(f"{SPEC_CONSTANTS}:{line_number}: invalid clause label {clause!r}")
            if not re.fullmatch(r"IOLINK_[A-Z0-9_]+", symbol):
                raise DocsError(f"{SPEC_CONSTANTS}:{line_number}: invalid symbol {symbol!r}")
            rows.append((clause, symbol))
    if not rows:
        raise DocsError(f"{SPEC_CONSTANTS}: no data rows")
    return rows


def render_spec_constants(root: Path) -> str:
    by_clause: dict[str, list[str]] = {}
    for clause, symbol in read_spec_constants(root):
        by_clause.setdefault(clause, []).append(symbol)
    lines = ["| Clause | Constants |", "| :--- | :--- |"]
    for clause, symbols in by_clause.items():
        lines.append(f"| {code(clause)} | " + ", ".join(code(s) for s in symbols) + " |")
    return "\n".join(lines)


def read_audit(root: Path) -> list[dict[str, str]]:
    """Return the conformance audit rows, keeping only the columns rendered here."""
    path = root / CONFORMANCE_AUDIT
    if not path.is_file():
        raise DocsError(
            f"{CONFORMANCE_AUDIT} is missing; the conformance counts and the direct "
            "visibility index have no source of truth"
        )
    with path.open(encoding="utf-8", newline="") as stream:
        reader = csv.DictReader(stream)
        columns = reader.fieldnames or []
        missing = [column for column in AUDIT_COLUMNS if column not in columns]
        if missing:
            raise DocsError(f"{CONFORMANCE_AUDIT}: missing column(s) {', '.join(missing)}")
        rows: list[dict[str, str]] = []
        for line_number, raw in enumerate(reader, start=2):
            row = {column: (raw.get(column) or "").strip() for column in AUDIT_COLUMNS}
            if not any(row.values()):
                continue
            if not row["case_id"]:
                raise DocsError(f"{CONFORMANCE_AUDIT}:{line_number}: empty case_id")
            if row["status"] not in AUDIT_STATUSES:
                raise DocsError(
                    f"{CONFORMANCE_AUDIT}:{line_number}: status {row['status']!r} is not one "
                    f"of {', '.join(AUDIT_STATUSES)}"
                )
            rows.append(row)
    if not rows:
        raise DocsError(f"{CONFORMANCE_AUDIT}: no data rows")
    return rows


def audit_counts(rows: list[dict[str, str]]) -> tuple[int, dict[str, int], str]:
    """Return (total, per-status counts, "N direct / M n/a / K out-of-scope")."""
    counts = {status: 0 for status in AUDIT_STATUSES}
    for row in rows:
        counts[row["status"]] += 1
    summary = " / ".join(f"{counts[status]} {status}" for status in AUDIT_STATUSES)
    return len(rows), counts, summary


def render_conformance_counts(root: Path) -> str:
    total, _, summary = audit_counts(read_audit(root))
    return "\n".join(
        [
            f"**{summary}** of {total} case IDs, counted from the `status` column of",
            "[`tests/conformance_audit.csv`](../tests/conformance_audit.csv).",
        ]
    )


def render_conformance_counts_readme(root: Path) -> str:
    total, counts, summary = audit_counts(read_audit(root))
    lines = [f"**{summary}** of {total} Test Spec case IDs."]
    if counts["out-of-scope"]:
        lines.append(
            "The out-of-scope items are physical/HIL or product-IODD work; they are not "
            "claimed as library conformance."
        )
    return "\n".join(lines)


GENERATED_BLOCK_RE = re.compile(
    r"<!-- BEGIN GENERATED: .*? -->.*?<!-- END GENERATED -->", re.DOTALL
)


def render_direct_visibility(root: Path) -> str:
    """Rows no other part of SPEC_CONFORMANCE.md names by ID, file or function."""
    doc_path = root / CONFORMANCE_DOC
    if not doc_path.is_file():
        raise DocsError(f"{CONFORMANCE_DOC} does not exist")
    prose = GENERATED_BLOCK_RE.sub("", doc_path.read_text(encoding="utf-8"))
    lines = ["| Case ID | Case | Test evidence |", "| :--- | :--- | :--- |"]
    for row in read_audit(root):
        if row["status"] != "direct":
            continue
        evidence = {
            row["case_id"],
            row["unit_test_file"],
            row["unit_test_function"],
            Path(row["unit_test_file"]).stem,
        }
        if any(
            item and re.search(rf"(?<![\w-]){re.escape(item)}(?![\w-])", prose)
            for item in evidence
        ):
            continue
        lines.append(
            f"| {code(row['case_id'])} | {md_cell(row['title'])} | "
            f"{code(row['unit_test_function'])} (`{row['unit_test_file']}`) |"
        )
    return "\n".join(lines)


RENDERERS = {
    "device_error_codes": render_device_error_codes,
    "dll_stats": render_dll_stats,
    "public_api": render_public_api,
    "shared_ownership": render_shared_ownership,
    "spec_constants": render_spec_constants,
    "conformance_counts": render_conformance_counts,
    "conformance_counts_readme": render_conformance_counts_readme,
    "direct_visibility": render_direct_visibility,
}


# --- Block bookkeeping ------------------------------------------------------


def block_marker(name: str) -> str:
    return f"<!-- BEGIN GENERATED: {name} (tools/gen_docs.py) -->"


def validate_markers(text: str, path: str) -> None:
    """Pair every BEGIN with one END, including blocks owned by other tools."""
    depth = 0
    for match in MARKER_RE.finditer(text):
        if match.group(0) == END_MARKER:
            if depth == 0:
                raise DocsError(f"{path}: END marker without a preceding BEGIN")
            depth -= 1
        else:
            depth += 1
    if depth:
        raise DocsError(f"{path}: {depth} generated block(s) without an END marker")


def locate_blocks(text: str, path: str) -> dict[str, tuple[int, int, int, int]]:
    """Map name -> (block start, block end, content start, content end)."""
    validate_markers(text, path)
    found: dict[str, tuple[int, int, int, int]] = {}
    for match in BEGIN_RE.finditer(text):
        name = match.group(1)
        if name not in BLOCKS:
            raise DocsError(f"{path}: unknown generated block {name!r}")
        if name in found:
            raise DocsError(f"{path}: duplicate generated block {name!r}")
        if text[match.end() : match.end() + 1] != "\n":
            raise DocsError(f"{path}: BEGIN marker for {name!r} must end its line")
        end = text.find(END_MARKER, match.end())
        if end < 0:
            raise DocsError(f"{path}: generated block {name!r} has no END marker")
        nested = text.find("<!-- BEGIN GENERATED:", match.end(), end)
        if nested >= 0:
            raise DocsError(f"{path}: generated block {name!r} contains another BEGIN marker")
        if text[max(0, end - 1) : end] != "\n":
            raise DocsError(f"{path}: END marker for {name!r} must start its line")
        if text[end + len(END_MARKER) : end + len(END_MARKER) + 1] not in {"", "\n"}:
            raise DocsError(f"{path}: END marker for {name!r} must end its line")
        content_end = end
        found[name] = (match.start(), end + len(END_MARKER), match.end() + 1, content_end)
    return found


def read_doc(root: Path, location: BlockLocation) -> Path:
    path = root / location.path
    if not path.is_file():
        raise DocsError(f"{location.path} does not exist")
    return path


def verify(root: Path, names: tuple[str, ...]) -> list[str]:
    errors: list[str] = []
    for name in names:
        location = BLOCKS[name]
        try:
            content = RENDERERS[name](root)
            path = read_doc(root, location)
            text = path.read_text(encoding="utf-8")
            blocks = locate_blocks(text, location.path)
        except DocsError as exc:
            errors.append(str(exc))
            continue
        if name not in blocks:
            errors.append(
                f"{location.path}: missing generated block {name!r} "
                f"(expected in {location.anchor}); insert the BEGIN/END markers first"
            )
            continue
        _, _, content_start, content_end = blocks[name]
        if text[content_start:content_end] != content + "\n":
            errors.append(
                f"{location.path}: generated block {name!r} is stale; "
                "rerun tools/gen_docs.py --write"
            )
    return errors


def rewrite(root: Path, names: tuple[str, ...]) -> list[str]:
    errors: list[str] = []
    for name in names:
        location = BLOCKS[name]
        try:
            content = RENDERERS[name](root)
            path = read_doc(root, location)
            text = path.read_text(encoding="utf-8")
            blocks = locate_blocks(text, location.path)
        except DocsError as exc:
            errors.append(str(exc))
            continue
        if name not in blocks:
            errors.append(
                f"{location.path}: missing generated block {name!r} "
                f"(expected in {location.anchor}); insert the BEGIN/END markers first"
            )
            continue
        block_start, block_end, content_start, _ = blocks[name]
        replacement = text[block_start:content_start] + content + "\n" + END_MARKER
        text = text[:block_start] + replacement + text[block_end:]
        path.write_text(text, encoding="utf-8")
    return errors


# --- Selftest ---------------------------------------------------------------


def selftest() -> int:
    failures: list[str] = []

    def expect(condition: bool, message: str) -> None:
        if not condition:
            failures.append(message)

    with tempfile.TemporaryDirectory(prefix="gen_docs_selftest_") as tmp:
        workspace = Path(tmp) / "gen"
        shutil.copytree(FIXTURE, workspace)

        errors = rewrite(workspace, BLOCK_NAMES)
        expect(not errors, "fixture --write failed: " + "; ".join(errors))
        errors = verify(workspace, BLOCK_NAMES)
        expect(not errors, "fixture --check failed after --write: " + "; ".join(errors))

        integration = (workspace / "docs" / "API_INTEGRATION.md").read_text(encoding="utf-8")
        expect(
            "IOLINK_DEVICE_INIT_ERR_BAD = -7" in integration,
            "device_error_codes block is not the fixture enum",
        )
        expect("| `fixture_count` | `uint32_t` |" in integration, "dll_stats row is missing")
        for name in (
            "iolink_fixture_multiline",
            "iolink_fixture_selector",
            "iolink_fixture_inline",
        ):
            expect(f"`{name}()`" in integration, f"public_api misses {name}")
        expect(
            "内联查询（公开头文件中的实现也是 API）。" in integration,
            "public_api drops the static inline @brief",
        )
        for name in ("iolink_fixture_fn_typedef", "IOLINK_FIXTURE_MAX", "member_cb"):
            expect(name not in integration, f"public_api must not list {name}")
        code_flow = (workspace / "docs" / "CODE_FLOW.md").read_text(encoding="utf-8")
        expect("iolink_dll_shared_t.b_state" in code_flow, "shared_ownership block is empty")
        expect("FOREIGN CONTENT" in code_flow, "a foreign generated block was rewritten")

        conformance = (workspace / CONFORMANCE_DOC).read_text(encoding="utf-8")
        expect(
            "| `Table 10` | `IOLINK_FIXTURE_WU_US` |" in conformance,
            "spec_constants block is not the fixture clause table",
        )
        spec_section = conformance.split("## Spec constants", 1)[1].split("\n## ", 1)[0]
        expect(
            "fixture wake-up" not in spec_section and " 80" not in spec_section,
            "spec_constants block must not render the expected value or the note",
        )
        expect(
            "of 4 case IDs" in conformance
            and "**2 direct / 1 n/a / 1 out-of-scope**" in conformance,
            "conformance_counts block does not summarise the fixture audit CSV",
        )
        expect(
            "| `SDCI_TC_0001` | fixture_inline_case |" in conformance,
            "direct_visibility block misses the unnamed direct row",
        )
        for case_id in ("SDCI_TC_0002", "SDCI_TC_0003", "SDCI_TC_0004"):
            expect(
                case_id not in conformance.split("## Direct case visibility index")[1],
                f"direct_visibility must not list {case_id}",
            )
        fixture_readme = (workspace / README).read_text(encoding="utf-8")
        expect(
            "**2 direct / 1 n/a / 1 out-of-scope** of 4 Test Spec case IDs." in fixture_readme,
            "conformance_counts_readme block does not summarise the fixture audit CSV",
        )

        # Tampering with one number must make --check fail.
        tampered = integration.replace(
            "IOLINK_DEVICE_INIT_ERR_BAD = -7", "IOLINK_DEVICE_INIT_ERR_BAD = -8", 1
        )
        (workspace / "docs" / "API_INTEGRATION.md").write_text(tampered, encoding="utf-8")
        errors = verify(workspace, ("device_error_codes",))
        expect(bool(errors), "tampered enum value passed --check")
        (workspace / "docs" / "API_INTEGRATION.md").write_text(integration, encoding="utf-8")

        tampered_readme = fixture_readme.replace("**2 direct", "**3 direct", 1)
        (workspace / README).write_text(tampered_readme, encoding="utf-8")
        errors = verify(workspace, ("conformance_counts_readme",))
        expect(bool(errors), "tampered audit count passed --check")
        (workspace / README).write_text(fixture_readme, encoding="utf-8")

        # Dropping a CSV row must make the generated table stale.
        spec_csv = workspace / SPEC_CONSTANTS
        spec_text = spec_csv.read_text(encoding="utf-8")
        spec_csv.write_text(
            "\n".join(line for line in spec_text.splitlines() if "IOLINK_FIXTURE_T1_BITS" not in line)
            + "\n",
            encoding="utf-8",
        )
        errors = verify(workspace, ("spec_constants",))
        expect(bool(errors), "removing a spec_constants.csv row passed --check")
        spec_csv.write_text(spec_text, encoding="utf-8")

        # A new clause label needs no registry edit: the CSV is the data source.
        spec_csv.write_text(
            spec_text + "Table 99,IOLINK_FIXTURE_NEW,7,fixture new clause\n", encoding="utf-8"
        )
        errors = rewrite(workspace, ("spec_constants",))
        expect(not errors, "a new clause label broke the spec table: " + "; ".join(errors))
        errors = verify(workspace, ("spec_constants",))
        expect(not errors, "rewritten spec table is stale: " + "; ".join(errors))
        conformance = (workspace / CONFORMANCE_DOC).read_text(encoding="utf-8")
        expect(
            "| `Table 99` | `IOLINK_FIXTURE_NEW` |" in conformance,
            "a new CSV clause did not reach the table",
        )
        spec_csv.write_text(spec_text, encoding="utf-8")
        rewrite(workspace, ("spec_constants",))

        # An unknown status in the audit CSV is a hard failure, not a count.
        audit_csv = workspace / CONFORMANCE_AUDIT
        audit_text = audit_csv.read_text(encoding="utf-8")
        audit_csv.write_text(
            audit_text.replace(",n/a,", ",partial,", 1), encoding="utf-8"
        )
        errors = verify(workspace, ("conformance_counts",))
        expect(
            any("status 'partial'" in error for error in errors),
            "an unknown audit status was not rejected",
        )
        audit_csv.write_text(audit_text, encoding="utf-8")

        # Exercise the hard-failure paths.
        duplicate = workspace / "docs" / "API_INTEGRATION.md"
        original = duplicate.read_text(encoding="utf-8")
        duplicate.write_text(
            original
            + "\n"
            + block_marker("device_error_codes")
            + "\n"
            + "```c\n"
            + "```\n"
            + END_MARKER
            + "\n",
            encoding="utf-8",
        )
        errors = verify(workspace, ("device_error_codes",))
        expect(
            any("duplicate generated block" in error for error in errors),
            "duplicate BEGIN was not rejected",
        )
        duplicate.write_text(original, encoding="utf-8")

        duplicate.write_text(original + "\n" + END_MARKER + "\n", encoding="utf-8")
        errors = verify(workspace, ("device_error_codes",))
        expect(
            any("END marker" in error for error in errors),
            "stray END marker was not rejected",
        )
        duplicate.write_text(original, encoding="utf-8")

        unknown = workspace / "docs" / "CODE_FLOW.md"
        saved = unknown.read_text(encoding="utf-8")
        unknown.write_text(
            saved + "\n" + block_marker("not_a_block") + "\n" + END_MARKER + "\n",
            encoding="utf-8",
        )
        errors = verify(workspace, ("shared_ownership",))
        expect(
            any("unknown generated block" in error for error in errors),
            "unknown block name was not rejected",
        )
        unknown.write_text(saved, encoding="utf-8")

        missing_marker = workspace / "docs" / "API_INTEGRATION.md"
        saved = missing_marker.read_text(encoding="utf-8")
        missing_marker.write_text(
            re.sub(r"(?s)" + re.escape(block_marker("public_api")) + ".*?" + re.escape(END_MARKER),
                   "", saved),
            encoding="utf-8",
        )
        errors = verify(workspace, ("public_api",))
        expect(
            any("missing generated block" in error for error in errors),
            "missing block was not rejected",
        )
        missing_marker.write_text(saved, encoding="utf-8")

        csv_path = workspace / SHARED_FIELDS
        csv_text = csv_path.read_text(encoding="utf-8")
        csv_path.unlink()
        errors = verify(workspace, ("shared_ownership",))
        expect(
            any("is missing" in error for error in errors),
            "missing shared_fields.csv was not rejected",
        )
        csv_path.write_text(csv_text, encoding="utf-8")
        errors = verify(workspace, ("shared_ownership",))
        expect(not errors, "restored fixture CSV still fails: " + "; ".join(errors))

    if failures:
        for failure in failures:
            print(f"gen-docs selftest FAIL: {failure}", file=sys.stderr)
        return 1
    print(f"gen-docs selftest: OK ({len(BLOCK_NAMES)} blocks)")
    return 0


# --- CLI --------------------------------------------------------------------


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--check", action="store_true", help="verify committed blocks")
    mode.add_argument("--write", action="store_true", help="rewrite committed blocks")
    mode.add_argument("--selftest", action="store_true", help="verify the checker itself")
    parser.add_argument(
        "--block",
        choices=BLOCK_NAMES,
        help="only process one block",
    )
    args = parser.parse_args()

    if args.selftest:
        if args.block:
            parser.error("--selftest does not take --block")
        return selftest()

    names: tuple[str, ...] = (args.block,) if args.block else BLOCK_NAMES
    errors = rewrite(ROOT, names) if args.write else verify(ROOT, names)
    if errors:
        for error in errors:
            print(f"gen-docs: {error}", file=sys.stderr)
        return 1
    print(f"gen-docs: OK ({len(names)} block(s) up to date)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
