# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""Check the Markdown pages, documentation snippets, comments and scripts of the mpcabi tree.

Usage: uv run scripts/check_docs.py [--write] [--review]

Prints `path:line: message` for each problem and exits 1 when there is one. --write copies each region into the block
that shows it. Listed blocks and review lines never fail; --review adds the one-line comments whose words all occur in
the next declaration.

Each fenced block follows one marker line: `<!-- snippet: <path>[#<region>|#L<a>-L<b>] -->`, `<!-- run: ci -->`,
`<!-- message -->`, `<!-- diagram -->` or `<!-- illustrative -->`. A region lies between two `//! [name]` or
`#! [name]` lines. `<!-- test: Suite.Name -->` names a test. In a message block, or in backticked heading text that has
a space, `<placeholder>` stands for text that the code inserts. A limits table row starts with the option or field
name; its Default cell starts with the value of cmake/Config.cmake or tests/docs/defaults.cpp (null for nullptr).
"""

import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass, field

ROOT = pathlib.Path(__file__).resolve().parent.parent
SELF = pathlib.Path(__file__).resolve()
SKIPPED_DIRECTORY = re.compile(r"build.*|install.*|out|\.git|\.venv")
SUFFIXES = {".md", ".hpp", ".h", ".cpp", ".c", ".txt", ".cmake", ".in", ".ps1", ".yml", ".json", ".py", ".sh"}
CODE_SUFFIXES = {".h", ".hpp", ".c", ".cpp"}
MAX_LINE = 120
LYCHEE = "lychee-bin==0.24.2"
HOME = "docs/README.md"
API = "docs/reference/api.md"
C_API = "docs/reference/c-api.md"
CMAKE = "docs/reference/cmake.md"
ERRORS = "docs/reference/errors.md"
LIMITS = "docs/reference/limits.md"
MESSAGE_HEADING_PAGES = {"docs/troubleshooting.md", "docs/sharp-bits.md"}
MARKED_SECTIONS = {"docs/sharp-bits.md": r"\d+\. ", "docs/how-to-corrupt.md": r"(?!Report )"}
TRUST_PAGES = {
    "README.md",
    "docs/getting-started.md",
    "docs/sharp-bits.md",
    "docs/faq.md",
    "docs/migration.md",
    "docs/guides/wrap-a-c-api.md",
    "docs/guides/pass-buffers.md",
    "docs/guides/shared-heap.md",
    "docs/guides/callbacks.md",
    "docs/guides/permissions.md",
    "docs/guides/shared-libraries.md",
    "docs/concepts/architecture.md",
    "docs/concepts/payload-model.md",
    API,
    C_API,
    "examples/minimal/README.md",
    "examples/tutorial/README.md",
    "examples/vector_math/README.md",
    "examples/heap_proxy/README.md",
    "examples/c_facade/README.md",
}

# Words and marks the style excludes.
STYLE = {
    "filler-word": re.compile(
        r"\b(comprehensive|seamless(ly)?|leverag\w*|crucial|robust(ly)?|it is worth|note that|under the hood|"
        r"in other words)\b",
        re.IGNORECASE,
    ),
    "em-dash": re.compile(chr(0x2014) + "|" + chr(0x2013)),
}
REVIEW = {
    "about-the-page": re.compile(r"\b(this|these) (page|document|section|guide)s?\b", re.IGNORECASE),
    "explicitly": re.compile(r"\bexplicitly\b", re.IGNORECASE),
    "returns-the": re.compile(r"^\W*Returns the [^.]{1,60}\.\s*$"),
}
STOP_WORDS = set("a an and are as at be by for from in is it its of on or the this that to with return get set".split())

FENCE = re.compile(r"^(\s*)(`{3,}|~{3,})(.*)$")
MARKER = re.compile(r"^\s*<!--\s*(snippet|run|message|diagram|illustrative)(?::\s*(.*?))?\s*-->\s*$")
TEST_MARKER = re.compile(r"<!--\s*test:\s*([^\s>]*)\s*-->")
REGION_MARKER = re.compile(r"^\s*(?://|#)!\s*\[([^\]]+)\]\s*$")
LINK = re.compile(r"\[[^\]]*\]\(([^)\s]+)\)|^\s*\[[^\]]+\]:\s*(\S+)")
TEST_DEFINITION = re.compile(r"^\s*TEST(?:_F|_P)?\(\s*(\w+)\s*,\s*(\w+)\s*\)", re.MULTILINE)
PLACEHOLDER = re.compile(r"<[^<>\n]+>")
LITERAL = re.compile(r'//[^\n]*|/\*.*?\*/|\'(?:\\.|[^\'\\\n])*\'|"((?:\\.|[^"\\\n])*)"', re.DOTALL)


@dataclass
class Problem:
    path: str
    line: int
    text: str


@dataclass
class Block:
    line: int  # of the opening fence, from 1
    end: int  # of the closing fence
    indent: str
    fence: str
    info: str
    body: list
    marker: tuple = None  # (kind, argument, line)


@dataclass
class Page:
    rel: str
    lines: list
    blocks: list = field(default_factory=list)


def read_lines(path):
    return [line.rstrip("\r") for line in path.read_bytes().decode("utf-8", errors="replace").split("\n")]


def walk():
    for directory, subdirectories, names in os.walk(ROOT):
        subdirectories[:] = sorted(name for name in subdirectories if not SKIPPED_DIRECTORY.fullmatch(name))
        for name in sorted(names):
            path = pathlib.Path(directory, name)
            if path != SELF:
                yield path


def previous_text_line(lines, number):
    """Index of the last non-blank line above line `number`, or None."""
    index = number - 2
    while index >= 0 and not lines[index].strip():
        index -= 1
    return index if index >= 0 else None


def parse_page(rel, lines):
    page = Page(rel, lines)
    block = None
    for index, line in enumerate(lines):
        match = FENCE.match(line)
        if block is None:
            if match:
                block = Block(index + 1, len(lines) + 1, match.group(1), match.group(2), match.group(3).strip(), [])
        elif (
            match
            and match.group(2)[0] == block.fence[0]
            and len(match.group(2)) >= len(block.fence)
            and not match.group(3).strip()
        ):
            block.end = index + 1
            page.blocks.append(block)
            block = None
        else:
            block.body.append(line[len(block.indent) :] if line.startswith(block.indent) else line.lstrip())
    if block is not None:
        page.blocks.append(block)
    for block in page.blocks:
        previous = previous_text_line(lines, block.line)
        match = MARKER.match(lines[previous]) if previous is not None else None
        if match:
            block.marker = (match.group(1), match.group(2) or "", previous + 1)
    return page


def prose_lines(page):
    """(line, text) of the page outside fenced blocks, HTML comments blanked."""
    inside = {number for block in page.blocks for number in range(block.line, block.end + 1)}
    text = "\n".join("" if number in inside else line for number, line in enumerate(page.lines, 1))
    text = re.sub(r"<!--.*?-->", lambda match: "\n" * match.group(0).count("\n"), text, flags=re.DOTALL)
    return list(enumerate(text.split("\n"), 1))


def sections(page):
    """(line, heading, [(line, text)]) of each `##` section, fenced blocks included in the body."""
    inside = {number for block in page.blocks for number in range(block.line, block.end + 1)}
    result = []
    for number, line in enumerate(page.lines, 1):
        if line.startswith("## ") and number not in inside:
            result.append((number, line[3:].strip(), []))
        elif result:
            result[-1][2].append((number, line))
    return result


def strip_code(text):
    return text.replace("`", "").strip()


def tables(page):
    """(header cells, [(line, cells)]) of each table."""
    result = []
    current = None
    for number, line in enumerate(page.lines, 1):
        if not line.lstrip().startswith("|"):
            current = None
            continue
        cells = [cell.strip().replace("\0", "|") for cell in line.strip().strip("|").replace("\\|", "\0").split("|")]
        if current is None:
            current = (cells, [])
            result.append(current)
        elif not all(re.fullmatch(r":?-+:?", cell) for cell in cells):
            current[1].append((number, cells))
    return result


# a: snippets


def region(rel, name):
    """The lines of region `name` of file `rel` (the whole file for None), dedented, other markers dropped; or the
    reason they cannot be read."""
    path = ROOT / rel
    if not path.is_file():
        return f"{rel} does not exist"
    lines = read_lines(path)
    if lines and not lines[-1]:
        lines.pop()
    if name is None:
        return lines
    span = re.fullmatch(r"L(\d+)-L(\d+)", name)
    if span:
        first, last = int(span.group(1)), int(span.group(2))
        return lines[first - 1 : last] if 1 <= first <= last <= len(lines) else f"{rel} has no lines {first}-{last}"
    marks = [index for index, line in enumerate(lines) if (match := REGION_MARKER.match(line)) and match[1] == name]
    if len(marks) != 2:
        return f"region {name} occurs {len(marks)} times in {rel}, not twice"
    body = [line for line in lines[marks[0] + 1 : marks[1]] if not REGION_MARKER.match(line)]
    indent = min((len(line) - len(line.lstrip()) for line in body if line.strip()), default=0)
    return [line[indent:].rstrip() for line in body]


def check_snippets(page, problems, write):
    rewritten = list(page.lines)
    for block in reversed(page.blocks):
        if not block.marker or block.marker[0] != "snippet":
            continue
        target = block.marker[1]
        rel, _, name = target.partition("#")
        expected = region(rel, name or None)
        if isinstance(expected, str):
            problems.append(Problem(page.rel, block.marker[2], f"snippet: {expected}"))
            continue
        if not block.info:
            problems.append(Problem(page.rel, block.line, "snippet block without a language"))
        if [line.rstrip() for line in block.body] == expected:
            continue
        if write:
            rewritten[block.line : block.end - 1] = [(block.indent + line).rstrip() for line in expected]
        else:
            problems.append(Problem(page.rel, block.line, f"block differs from {target}; run with --write"))
    if rewritten != page.lines:
        (ROOT / page.rel).write_text("\n".join(rewritten), encoding="utf-8", newline="\n")
        page.lines[:] = rewritten
        page.blocks[:] = parse_page(page.rel, rewritten).blocks


# b: markers


def check_markers(page, problems, listed):
    for block in page.blocks:
        if block.end > len(page.lines):
            problems.append(Problem(page.rel, block.line, "fenced block is not closed"))
        if block.marker is None:
            problems.append(Problem(page.rel, block.line, "fenced block without a marker line"))
            continue
        kind, argument, line = block.marker
        before = previous_text_line(page.lines, line)
        if before is not None and MARKER.match(page.lines[before]):
            problems.append(Problem(page.rel, block.line, "fenced block after two marker lines"))
        if kind == "run" and argument != "ci":
            problems.append(Problem(page.rel, line, f"run marker `{argument}`: only `run: ci` exists"))
        if kind in ("illustrative", "diagram"):
            listed.append(f"{page.rel}:{block.line}: {kind} block")


# c: commands that CI runs


def workflow_commands():
    """The command lines of every workflow, each `$LEG` replaced by every leg of its job's matrix."""
    commands = set()
    directory = ROOT / ".github" / "workflows"
    for path in sorted(directory.glob("*.yml")):
        lines = read_lines(path)
        legs, runs, job, index = {}, [], None, 0
        while index < len(lines):
            line = lines[index]
            if match := re.match(r"^  ([\w-]+):\s*$", line):
                job = match[1]
            if match := re.match(r"^\s*leg:\s*\[(.*)$", line):
                text = match[1]
                while "]" not in text and index + 1 < len(lines):
                    index += 1
                    text += " " + lines[index]
                legs[job] = [value.strip(" '\"") for value in text.split("]")[0].split(",") if value.strip()]
            if match := re.match(r"^(\s*)(-\s+)?run:\s*(.*)$", line):
                column = len(match[1]) + len(match[2] or "")
                value = match[3].strip()
                if value.startswith(("|", ">")):
                    while index + 1 < len(lines) and (
                        not lines[index + 1].strip() or len(lines[index + 1]) - len(lines[index + 1].lstrip()) > column
                    ):
                        index += 1
                        runs.append((job, lines[index].strip()))
                else:
                    runs.append((job, value.strip("'\"") if value[:1] in ("'", '"') else value))
            index += 1
        for job, command in runs:
            variants = [command]
            if legs.get(job) and re.search(r"\$(env:)?LEG", command):
                variants = [
                    command.replace('"$LEG"', leg).replace("$env:LEG", leg).replace("$LEG", leg) for leg in legs[job]
                ]
            commands.update(without_background(variant) for variant in variants if variant)
    return commands


def without_background(command):
    command = command.strip()
    return command[:-2].rstrip() if command.endswith(" &") else command


def check_ci_commands(page, problems, commands):
    for block in page.blocks:
        if block.marker and block.marker[:2] == ("run", "ci"):
            for number, line in enumerate(block.body, block.line + 1):
                command = line.strip()
                if command and not command.startswith("#") and without_background(command) not in commands:
                    problems.append(Problem(page.rel, number, f"`{command}` is not a command of .github/workflows"))


# d: reference tables


def macro_arguments(text, name):
    """(line, [arguments]) of each use of macro `name` outside its #define."""
    result = []
    for match in re.finditer(r"\b" + name + r"\s*\(", text):
        if text[text.rfind("\n", 0, match.start()) + 1 : match.start()].strip().startswith("#define"):
            continue
        arguments, current, depth, quote, index = [], "", 1, None, match.end()
        while index < len(text) and depth:
            character = text[index]
            index += 1
            if quote:
                if character == "\\":
                    character += text[index]
                    index += 1
                elif character == quote:
                    quote = None
            elif character in "\"'":
                quote = character
            elif character in "([{":
                depth += 1
            elif character in ")]}":
                depth -= 1
                if not depth:
                    break
            elif character == "," and depth == 1:
                arguments.append(current.strip())
                current = ""
                continue
            current += character
        arguments.append(current.strip())
        result.append((text.count("\n", 0, match.start()) + 1, arguments))
    return result


def normalized(value):
    if value.strip() in ("nullptr", "NULL"):
        return "null"
    number = re.fullmatch(r"(0[xX][0-9a-fA-F]+|0[0-7]*|[1-9][0-9]*)[uUlL]*", value.strip())
    return number[1] if number else value.strip().rsplit("::", 1)[-1]


def first_word(cell):
    words = strip_code(cell).split()
    return words[0] if words else ""


def rows_by_name(page):
    """First cell without code marks -> (line, cells, lower-case header) over every table of the page."""
    rows = {}
    for header, body in tables(page):
        for number, cells in body:
            rows.setdefault(strip_code(cells[0]), (number, cells, [cell.lower() for cell in header]))
    return rows


def cell(row, word):
    """The cell of `row` under the first header that contains `word`, or None."""
    _, cells, header = row
    index = next((index for index, title in enumerate(header) if word in title), None)
    return cells[index] if index is not None and index < len(cells) else None


def check_limits(page, problems):
    rows = rows_by_name(page)
    for number, line in enumerate(read_lines(ROOT / "cmake/Config.cmake"), 1):
        if match := re.match(r"\s*mpcabi_integer_option\((\w+)\s+(\d+)\s+(\d+)\s+(\d+)", line):
            name, default, minimum, maximum = match.groups()
            row = rows.get(name)
            if row is None:
                problems.append(Problem(page.rel, 1, f"no row for {name} (cmake/Config.cmake:{number})"))
                continue
            if first_word(cell(row, "default") or "") != default:
                problems.append(Problem(page.rel, row[0], f"{name} defaults to {default} (cmake/Config.cmake)"))
            if strip_code(cell(row, "range") or "").replace(" ", "") != f"{minimum}..{maximum}":
                problems.append(Problem(page.rel, row[0], f"{name} takes {minimum}..{maximum}"))
    defaults = (ROOT / "tests/docs/defaults.cpp").read_text(encoding="utf-8")
    for number, arguments in macro_arguments(defaults, "MPCABI_DOC_DEFAULT"):
        name, value = arguments[0].strip('"'), normalized(arguments[-1])
        row = rows.get(name)
        if row is None:
            problems.append(Problem(page.rel, 1, f"no row for {name} (tests/docs/defaults.cpp:{number})"))
        elif first_word(cell(row, "default") or "") != value:
            problems.append(Problem(page.rel, row[0], f"{name} defaults to {value} (tests/docs/defaults.cpp)"))


def check_errors(page, problems):
    text = (ROOT / "include/mpcabi/last_error.hpp").read_text(encoding="utf-8")
    text = text[text.index("enum class LastErrorCode") :]
    codes = {name: int(value) for name, value in re.findall(r"(\w+) = (\d+)", text[: text.index("};")])}
    text = (ROOT / "include/mpcabi/c_api/status.h").read_text(encoding="utf-8")
    statuses = {int(value, 0): name for name, value in re.findall(r"(mpcabi_status_\w+) = (0x\w+|\d+)", text)}
    rows = rows_by_name(page)
    for code, value in codes.items():
        row = rows.get(code)
        if row is None:
            problems.append(Problem(page.rel, 1, f"no row for LastErrorCode::{code}"))
        elif [strip_code(cell(row, word) or "") for word in ("status", "value")] != [statuses.get(value), str(value)]:
            problems.append(Problem(page.rel, row[0], f"{code} is {statuses.get(value)} = {value}"))


def check_c_api(page, problems):
    text = "\n".join(page.lines)
    for path in sorted((ROOT / "include/mpcabi/c_api").glob("*.h")):
        source = path.read_text(encoding="utf-8")
        for match in re.finditer(r"MPCABI_CALL\s+(mpcabi_\w+)\s*\(", source):
            if not re.search(r"\b" + match[1] + r"\b", text):
                where = f"{path.relative_to(ROOT).as_posix()}:{source.count(chr(10), 0, match.start()) + 1}"
                problems.append(Problem(page.rel, 1, f"{match[1]} ({where}) is not named"))


# e and f: options and headers that the reference names


def check_options(pages, problems):
    text = "\n".join("\n".join(pages[rel].lines) for rel in (CMAKE, LIMITS) if rel in pages)
    seen = set()
    for path in walk():
        rel = path.relative_to(ROOT).as_posix()
        # tests/config and tests/package_consumer are projects of their own.
        if (path.name != "CMakeLists.txt" and path.suffix != ".cmake") or rel.startswith(
            ("tests/config/", "tests/package_consumer/")
        ):
            continue
        for number, line in enumerate(read_lines(path), 1):
            match = re.match(r"\s*(?:option|mpcabi_integer_option|find_program)\(\s*([A-Z][A-Z0-9_]*)\b", line)
            match = match or re.match(r"\s*set\(\s*([A-Z][A-Z0-9_]*)\s.*\bCACHE\s+(?!INTERNAL)", line)
            if match and match[1] not in seen and not re.search(r"\b" + match[1] + r"\b", text):
                seen.add(match[1])
                problems.append(Problem(CMAKE, 1, f"cache option {match[1]} ({rel}:{number}) is not in cmake.md or "
                                        "limits.md"))


def check_headers(pages, problems):
    text = "\n".join("\n".join(pages[rel].lines) for rel in (API, C_API) if rel in pages)
    for path in sorted((ROOT / "include").rglob("*.h*")):
        rel = path.relative_to(ROOT / "include")
        if path.suffix in (".h", ".hpp") and "detail" not in rel.parts and rel.as_posix() not in text:
            page = C_API if path.suffix == ".h" else API
            problems.append(Problem(page, 1, f"header {rel.as_posix()} is not in api.md or c-api.md"))


# g: tests that markers name


def test_names():
    names = set()
    for directory in ("tests", "examples"):
        for path in (ROOT / directory).rglob("*"):
            if path.suffix in CODE_SUFFIXES:
                names.update(".".join(match) for match in TEST_DEFINITION.findall(path.read_text(encoding="utf-8")))
    return names


def bullets(body):
    """(first line, text) of each list item, its continuation lines joined."""
    result, current = [], None
    for number, line in body:
        if re.match(r"\s*[-*] ", line):
            current = [number, line.strip()]
            result.append(current)
        elif line.strip() and current is not None:
            current[1] += " " + line.strip()
        else:
            current = None
    return result


def check_test_markers(page, problems, reviews, tests):
    for number, line in enumerate(page.lines, 1):
        for match in TEST_MARKER.finditer(line):
            if match[1] not in tests:
                problems.append(Problem(page.rel, number, f"test {match[1]} does not exist"))
    for number, heading, body in sections(page):
        marked = any(TEST_MARKER.search(text) for _, text in body)
        if page.rel == "README.md" and heading == "Features":
            for first, text in bullets(body):
                if not re.search(r"<!--\s*test:[^>]*-->$", text):
                    problems.append(Problem(page.rel, first, "feature bullet without a test marker at its end"))
        if page.rel in MARKED_SECTIONS and re.match(MARKED_SECTIONS[page.rel], heading) and not marked:
            problems.append(Problem(page.rel, number, "section without a test marker"))
        if page.rel == "docs/faq.md" and not marked:
            reviews.append(f"{page.rel}:{number}: review: no test marker; add one if the answer states a behavior")


# h: quoted messages


def string_literals():
    """The text of every string literal under include/ and src/, escapes decoded; literals that only whitespace
    separates are joined, as the compiler joins them."""
    literals = []
    for directory in ("include", "src"):
        for path in sorted((ROOT / directory).rglob("*")):
            if path.suffix in CODE_SUFFIXES:
                text = path.read_text(encoding="utf-8")
                end = None
                for match in LITERAL.finditer(text):
                    if match[1] is None:
                        continue
                    value = re.sub(r"\\(.)", lambda m: {"n": "\n", "t": "\t"}.get(m[1], m[1]), match[1])
                    if end is not None and not text[end : match.start()].strip():
                        literals[-1] += value
                    else:
                        literals.append(value)
                    end = match.end()
    return literals


def check_messages(page, problems, literals):
    quotes = []
    for block in page.blocks:
        if block.marker and block.marker[0] == "message":
            quotes += list(enumerate(block.body, block.line + 1))
    if page.rel in MESSAGE_HEADING_PAGES:
        for number, heading, _ in sections(page):
            quotes += [(number, text) for text in re.findall(r"`([^`]+)`", heading) if " " in text]
    for number, text in quotes:
        for fragment in PLACEHOLDER.split(text):
            fragment = fragment.strip()
            if len(fragment) >= 8 and not any(fragment in literal for literal in literals):
                problems.append(Problem(page.rel, number, f"`{fragment}` is in no string literal of include/ or src/"))


# i and j: links


def links(page):
    """(line, target relative to the root or None outside it, fragment) of each relative link."""
    result = []
    for number, line in prose_lines(page):
        for match in LINK.finditer(line):
            target = match[1] or match[2]
            if re.match(r"[a-z]+:", target) or target.startswith("#"):
                continue
            path, _, fragment = target.partition("#")
            resolved = (ROOT / page.rel).parent.joinpath(path).resolve()
            inside = resolved == ROOT or ROOT in resolved.parents
            result.append((number, resolved.relative_to(ROOT).as_posix() if inside else None, fragment))
    return result


def check_trust_link(page, problems):
    if page.rel in TRUST_PAGES and ("SECURITY.md", "trust-model") not in [link[1:] for link in links(page)]:
        problems.append(Problem(page.rel, 1, "no link to SECURITY.md#trust-model"))


def check_reachable(pages, problems):
    seen, queue = {HOME}, [HOME]
    while queue:
        page = pages.get(queue.pop())
        for _, target, _ in links(page) if page else []:
            if target and target.endswith(".md") and target not in seen:
                seen.add(target)
                queue.append(target)
    for rel in sorted(pages):
        if rel.startswith("docs/") and not rel.startswith("docs/doxygen/") and rel not in seen:
            problems.append(Problem(HOME, 1, f"no chain of links reaches {rel}"))


# k: writing


def check_text(path, rel, problems, reviews, review_comments):
    lines = read_lines(path)
    fence = None
    for number, line in enumerate(lines, 1):
        for name, pattern in STYLE.items():
            if match := pattern.search(line):
                problems.append(Problem(rel, number, f"{name}: {match[0]}"))
        for name, pattern in REVIEW.items():
            if match := pattern.search(line):
                reviews.append(f"{rel}:{number}: review {name}: {match[0].strip()}")
        other = next((character for character in line if ord(character) > 127), None)
        if other is not None:
            problems.append(Problem(rel, number, f"non-ASCII character U+{ord(other):04X}"))
        if path.suffix != ".md":
            continue
        # Fenced blocks and table rows cannot wrap; neither can a line whose overflow is one word, such as a URL.
        marker = FENCE.match(line)
        if marker and fence is None:
            fence = marker[2]
        elif marker and marker[2].startswith(fence) and not marker[3].strip():
            fence = None
        elif fence is None and len(line) > MAX_LINE and not line.lstrip().startswith("|") and " " in line[MAX_LINE:]:
            problems.append(Problem(rel, number, f"line longer than {MAX_LINE} characters ({len(line)})"))
    if review_comments and path.suffix in CODE_SUFFIXES:
        for index in range(1, len(lines) - 1):
            comment = re.match(r"\s*//[/!]?\s*(.*)$", lines[index])
            if (
                not comment
                or REGION_MARKER.match(lines[index])
                or re.match(r"\s*//", lines[index - 1])
                or re.match(r"\s*//", lines[index + 1])
            ):
                continue
            words = {word.lower() for word in re.findall(r"[A-Za-z]+", comment[1])} - STOP_WORDS
            words = {word.rstrip("s") for word in words}
            names = re.findall(r"[A-Z]+(?![a-z])|[A-Z]?[a-z]+|\d+", lines[index + 1])
            if words and words <= {name.lower().rstrip("s") for name in names}:
                reviews.append(f"{rel}:{index + 1}: review restating comment: {comment[1]}")


# m: sentences in two files


def sentences(page):
    """(line, sentence) of each prose sentence of 12 or more words, link targets dropped."""
    paragraphs = []
    for number, line in prose_lines(page):
        text = line.strip()
        item = re.match(r"([-*]|\d+\.) ", text)
        if not text or text.startswith(("|", "#")) or item:
            paragraphs.append(None)
        if not text or text.startswith(("|", "#")):
            continue
        text = re.sub(r"\[([^\]]*)\]\([^)]*\)", r"\1", text[item.end() :] if item else text)
        if paragraphs and paragraphs[-1] is not None:
            paragraphs[-1][1] += " " + text
        else:
            paragraphs.append([number, text])
    for paragraph in filter(None, paragraphs):
        for sentence in re.split(r"(?<=[.!?])\s+", paragraph[1]):
            if len(sentence.split()) >= 12:
                yield paragraph[0], " ".join(sentence.split())


def check_shared_sentences(pages, problems):
    first = {}
    for rel in sorted(pages):
        for number, sentence in sentences(pages[rel]):
            where = first.setdefault(sentence.lower(), (rel, number))
            if where[0] != rel:
                problems.append(Problem(rel, number, f"sentence also in {where[0]}:{where[1]}: {sentence[:60]}"))


def check_links(rels, problems):
    """Relative links and their anchors, through lychee offline (uvx is `uv tool run`)."""
    uv = os.environ.get("UV") or shutil.which("uv")
    if uv is None:
        problems.append(Problem("scripts/check_docs.py", 1, "uv not found; run `uv run scripts/check_docs.py`"))
        return
    command = [uv, "tool", "run", "--from", LYCHEE, "lychee", "--offline", "--no-progress"]
    command += ["--include-fragments=anchor-only", "--format", "json", *rels]
    result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, encoding="utf-8")
    if result.returncode not in (0, 2):
        problems.append(Problem("scripts/check_docs.py", 1, f"lychee exited with {result.returncode}: "
                                f"{result.stderr.strip()}"))
        return
    root = ROOT.as_uri() + "/"
    for rel, errors in json.loads(result.stdout)["error_map"].items():
        for error in errors:
            line = (error.get("span") or {}).get("line", 0)
            status = error["status"].get("details") or error["status"]["text"]
            target = "" if error["url"] == "error:" else f" {error['url'].removeprefix(root)}"
            problems.append(Problem(rel, line, f"link{target}: {status}"))


def main() -> int:
    sys.stdout.reconfigure(encoding="ascii", errors="backslashreplace")
    problems, reviews, listed = [], [], []
    files = [path for path in walk() if path.suffix in SUFFIXES]
    pages = {}
    for path in files:
        if path.suffix == ".md":
            rel = path.relative_to(ROOT).as_posix()
            pages[rel] = parse_page(rel, read_lines(path))
    commands, tests, literals = workflow_commands(), test_names(), string_literals()
    for page in pages.values():
        check_snippets(page, problems, "--write" in sys.argv[1:])
        check_markers(page, problems, listed)
        check_ci_commands(page, problems, commands)
        check_test_markers(page, problems, reviews, tests)
        check_messages(page, problems, literals)
        check_trust_link(page, problems)
    for path in files:
        check_text(path, path.relative_to(ROOT).as_posix(), problems, reviews, "--review" in sys.argv[1:])
    for rel, check in ((LIMITS, check_limits), (ERRORS, check_errors), (C_API, check_c_api)):
        if rel in pages:
            check(pages[rel], problems)
    check_options(pages, problems)
    check_headers(pages, problems)
    check_reachable(pages, problems)
    check_links(sorted(pages), problems)
    check_shared_sentences(pages, problems)

    for problem in sorted(problems, key=lambda problem: (problem.path, problem.line)):
        print(f"{problem.path}:{problem.line}: {problem.text}")
    for line in listed + reviews:
        print(line)
    print(f"check_docs: {len(files)} files, {len(problems)} problems, {len(reviews)} review lines")
    return 1 if problems else 0


if __name__ == "__main__":
    raise SystemExit(main())
