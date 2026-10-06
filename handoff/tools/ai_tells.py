"""Count machine-written filler in the mpcabi tree.

Usage: python ai_tells.py <project-root> [--list]
"""

import pathlib
import re
import sys

PATTERNS = {
    "boilerplate-file-brief": re.compile(
        r"\\brief (Declares the public mpcabi API from|Implements [\w./]+\.(cpp|hpp)\b|Declares the C ABI surface for)"
    ),
    "boilerplate-implements": re.compile(r"///\s*\\brief Implements [\w:~<>]+( assignment operator)?\.\s*$"),
    "filler-word": re.compile(
        r"\b(intentional(ly)?|deliberate(ly)?|robust(ly)?|comprehensive|seamless(ly)?|leverag\w*|crucial|"
        r"critical invariant|it is worth|note that|normative|hardening|audited|publication gate|scaffold|"
        r"disclaimer|under the hood|in other words)\b",
        re.IGNORECASE,
    ),
    "em-dash": re.compile("—|–"),
    "banner": re.compile(r"ALL .* PASSED"),
}

SUFFIXES = {".md", ".hpp", ".h", ".cpp", ".c", ".txt", ".cmake", ".in", ".ps1", ".yml", ".json"}


def main() -> int:
    root = pathlib.Path(sys.argv[1])
    show = "--list" in sys.argv
    totals = {name: 0 for name in PATTERNS}
    for path in sorted(root.rglob("*")):
        if not path.is_file() or path.suffix not in SUFFIXES:
            continue
        rel = path.relative_to(root).as_posix()
        if rel.startswith("build/"):
            continue
        for number, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            for name, pattern in PATTERNS.items():
                if pattern.search(line):
                    totals[name] += 1
                    if show:
                        print(f"{rel}:{number}: [{name}] {line.strip()[:140]}")
    for name, count in totals.items():
        print(f"{name:26} {count}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
