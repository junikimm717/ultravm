#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the rules of CONTRIBUTING.md that no other tool checks.

check-layout.py                  check everything
check-layout.py --places-only    only check that every file is in a place where it belongs
"""

import ast
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent

# Every file must match one of these. "*" does not match "/". Change CONTRIBUTING.md as well.
PLACES = """
.clang-format .editorconfig .gitignore AGENTS.md CONTRIBUTING.md
LICENSE Makefile README.md VERSION
.github/workflows/*.yml
bench/*.c bench/*.py bench/*.sh
docs/*.md
examples/*/*
images/*/recipe images/*/setup.sh images/*/warm.sh
kernel/config kernel/patches/*.patch
release/*.sh release/Containerfile release/date release/sources.sha256
scripts/*.py scripts/*.sh scripts/lint-requirements.txt scripts/ci/*.sh
src/agent/*.c src/agent/*.h
src/cli/*.c src/cli/*.h src/cli/*.py src/cli/*.sh src/cli/fvm-image
src/completion/fvm.*
src/vmm/*.c src/vmm/*.h
tests/*.c tests/*.py tests/*.sh
tests/fuzz/*.c tests/fuzz/*.h tests/fuzz/*.py tests/fuzz/*.sh
tests/guests/*.c tests/guests/*.py tests/guests/*.sh
tests/sandbox/*.c tests/sandbox/*.h tests/sandbox/*.py tests/sandbox/*.sh
swarm/*.go swarm/setup.sh swarm/go.mod
web/*.go web/go.mod web/go.sum web/static/* web/testdata/*
""".split()

# Symbolic links to AGENTS.md, for coding agents that look for another name
AGENT_LINKS = """
CLAUDE.md GEMINI.md QWEN.md .clinerules .cursorrules .goosehints .windsurfrules
.github/copilot-instructions.md .junie/guidelines.md
""".split()

# Code of others, unchanged: a library for WebSockets, and the terminal for the page
THIRD_PARTY = {ROOT / "web/vendor", ROOT / "web/static/xterm"}

# Files without a comment syntax, or whose format somebody else defines
NO_LICENCE = {".clang-format", ".editorconfig", ".gitignore", "LICENSE", "VERSION"}
NO_LICENCE |= {"release/date", "release/sources.sha256", "web/go.sum"}
NO_LICENCE_SUFFIXES = {".md", ".patch"}
FREE_LINE_LENGTH_SUFFIXES = {".md", ".patch"}
# The name of a base image with its checksum is longer than a line, and cannot be split.
FREE_LINE_LENGTH_NAMES = {"LICENSE", "recipe"}

LICENCE = "SPDX-License-Identifier: GPL-2.0-only"
MAX_COLUMNS = 100
TAB_WIDTH = 8
GO_TAB_WIDTH = 4
# CONTRIBUTING.md says "about 500" and "about 60". These are the points where it is no longer about.
MAX_FILE_LINES = 550
MAX_FUNCTION_LINES = 70

# A release is this repository plus these. It has to pass the check too, as one can build from it.
RELEASE_FILES = {ROOT / name for name in ("lib", "install.sh", "SHA256SUMS")}


class Checker:
    def __init__(self):
        self.problems = 0

    def report(self, path, line, message):
        print(f"{path.relative_to(ROOT)}:{line}: {message}")
        self.problems += 1


def ignored_directories():
    lines = (ROOT / ".gitignore").read_text().split()
    return {".git"} | {line.rstrip("/") for line in lines}


def repository_files(directory, ignored):
    for path in sorted(directory.iterdir()):
        if path.name in ignored or path in RELEASE_FILES or path in THIRD_PARTY:
            continue
        if path.is_dir() and not path.is_symlink():
            yield from repository_files(path, ignored)
        else:
            yield path


def language(path, lines):
    """Return "c", "python", "bash", "sh" or None."""
    by_suffix = {".c": "c", ".h": "c", ".py": "python", ".go": "go"}
    if path.suffix in by_suffix:
        return by_suffix[path.suffix]
    first = lines[0] if lines else ""
    if first.startswith("#!"):
        for name in ("python", "bash", "sh"):
            if re.search(rf"\b{name}[0-9.]*$", first):
                return name
    return "bash" if path.suffix == ".sh" else None


def matches_place(name, pattern):
    regex = re.escape(pattern).replace(r"\*", "[^/]+")
    return re.fullmatch(regex, name) is not None


def check_agent_links(checker):
    for name in AGENT_LINKS:
        path = ROOT / name
        if not path.is_symlink() or path.resolve() != ROOT / "AGENTS.md":
            checker.report(path, 1, "must be a symbolic link to AGENTS.md")


def check_place(checker, path):
    name = path.relative_to(ROOT).as_posix()
    if path.is_symlink() and name in AGENT_LINKS:
        return
    if not any(matches_place(name, pattern) for pattern in PLACES):
        checker.report(path, 1, "does not belong here. CONTRIBUTING.md lists the places")


def check_licence(checker, path, lines):
    name = path.relative_to(ROOT).as_posix()
    if name in NO_LICENCE or path.suffix in NO_LICENCE_SUFFIXES:
        return
    at = 1 if lines and lines[0].startswith(("#!", "<!DOCTYPE", "#compdef")) else 0
    if len(lines) <= at or LICENCE not in lines[at]:
        checker.report(path, at + 1, f"this line must be a comment with {LICENCE}")
        return
    description = lines[at + 1] if len(lines) > at + 1 else ""
    if not description.startswith(("#", "//", "/*", " *", "<!--", '"""')):
        checker.report(path, at + 2, "this line must be a comment that says what the file is")


def check_length(checker, path, lines, is_code):
    if path.name in FREE_LINE_LENGTH_NAMES or path.suffix in FREE_LINE_LENGTH_SUFFIXES:
        return
    tab_width = GO_TAB_WIDTH if path.suffix == ".go" else TAB_WIDTH
    for number, line in enumerate(lines, 1):
        columns = len(line.expandtabs(tab_width))
        if columns > MAX_COLUMNS:
            checker.report(path, number, f"{columns} columns, the limit is {MAX_COLUMNS}")
    if is_code and len(lines) > MAX_FILE_LINES:
        checker.report(path, 1, f"{len(lines)} lines. Split it: about 500 is the limit")


def python_functions(lines):
    for node in ast.walk(ast.parse("\n".join(lines))):
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            yield node.name, node.lineno, node.end_lineno


def c_functions(lines):
    """In formatted code only the braces of functions have a line for themselves, at its start."""
    name, start = "?", 0
    for number, line in enumerate(lines, 1):
        if match := re.match(r"\w[^;=]*?(\w+)\(", line):
            name = match[1]
        elif line == "{":
            start = number
        elif line == "}" and start:
            yield name, start, number
            start = 0


def go_functions(lines):
    name = None
    for number, line in enumerate(lines, 1):
        if match := re.match(r"func (?:\([^)]*\) )?(\w+)", line):
            name, start = match[1], number
        elif line == "}" and name:
            yield name, start, number
            name = None


def shell_functions(lines):
    name = None
    for number, line in enumerate(lines, 1):
        if match := re.match(r"(\w+)\(\) \{$", line):
            name, start = match[1], number
        elif line == "}" and name:
            yield name, start, number
            name = None


def check_functions(checker, path, lines, kind):
    if kind == "python":
        try:
            functions = list(python_functions(lines))
        except SyntaxError as error:
            checker.report(path, error.lineno or 1, f"syntax error: {error.msg}")
            return
    elif kind == "c":
        functions = c_functions(lines)
    elif kind == "go":
        functions = go_functions(lines)
    else:
        functions = shell_functions(lines)
    for name, start, end in functions:
        length = end - start + 1
        if length > MAX_FUNCTION_LINES:
            message = f"{name}() has {length} lines. Split it: about 60 is the limit"
            checker.report(path, start, message)


def check_shell_options(checker, path, lines, kind):
    wanted = "set -euo pipefail" if kind == "bash" else "set -eu"
    for number, line in enumerate(lines, 1):
        if line and not line.startswith("#"):
            if line != wanted:
                checker.report(path, number, f"the first command must be: {wanted}")
            return


def check_links(checker, path, lines):
    for number, line in enumerate(lines, 1):
        for target in re.findall(r"\]\(([^)\s]+)", line):
            if re.match(r"[a-z]+:|#", target):
                continue
            if not (path.parent / target.split("#")[0]).exists():
                checker.report(path, number, f"the link goes nowhere: {target}")


def check_workflow(checker, path, lines):
    for number, line in enumerate(lines, 1):
        match = re.match(r"\s*(?:- )?uses:\s*([^\s#]+)", line)
        if match and not re.search(r"@[0-9a-f]{40}$", match[1]) and not match[1].startswith("./"):
            checker.report(path, number, f"pin the action by its commit hash: {match[1]}")


def check_contents(checker, path):
    lines = path.read_text().splitlines()
    kind = language(path, lines)
    check_licence(checker, path, lines)
    check_length(checker, path, lines, kind is not None)
    if kind:
        check_functions(checker, path, lines, kind)
    if kind in ("bash", "sh"):
        check_shell_options(checker, path, lines, kind)
    if path.suffix == ".md":
        check_links(checker, path, lines)
    if path.suffix in (".yml", ".yaml"):
        check_workflow(checker, path, lines)


def main():
    places_only = sys.argv[1:] == ["--places-only"]
    if sys.argv[1:] and not places_only:
        sys.exit(__doc__)
    checker = Checker()
    check_agent_links(checker)
    for path in repository_files(ROOT, ignored_directories()):
        check_place(checker, path)
        if not places_only and path.is_file() and not path.is_symlink():
            check_contents(checker, path)
    if checker.problems:
        sys.exit(f"check-layout.py: {checker.problems} problems")


if __name__ == "__main__":
    main()
