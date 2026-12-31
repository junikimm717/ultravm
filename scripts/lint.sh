#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Check formatting and common mistakes in all source files. The Makefile calls this.
#
#   lint.sh TOOLS          report problems
#   lint.sh TOOLS --fix    correct what can be corrected automatically
#
# TOOLS is the directory with the programs from lint-requirements.txt.
set -euo pipefail

cd "$(dirname "$0")/.."
tools=$1
fix=${2:-}
failed=()

repository_files() {
    find . \( -path ./web/vendor -o -path ./web/static/xterm \
        -o -path ./build -o -path ./dist -o -path ./.git -o -name __pycache__ \) -prune \
        -o -type f "$@" -print0
}

# with_interpreter REGEX: scripts are recognised by their first line, whatever their name
with_interpreter() {
    # shellcheck disable=SC2016 # $0 is for awk
    repository_files ! -name '*.patch' |
        xargs -0 awk -v regex="^#!.*/(env )?($1)$" 'FNR == 1 && $0 ~ regex { print FILENAME }'
}

check() {
    local name=$1
    shift
    echo "== $name"
    "$@" || failed+=("$name")
}

mapfile -d '' -t c_files < <(repository_files -name '*.[ch]')
mapfile -t python_files < <(with_interpreter 'python3')
mapfile -d '' -t python_modules < <(repository_files -name '*.py')
mapfile -t python_files < <(printf '%s\n' "${python_files[@]}" "${python_modules[@]}" | sort -u)
mapfile -t shell_files < <(with_interpreter 'bash|sh')
shell_files+=(src/completion/fvm.bash)

ruff=("$tools/ruff")
ruff_options=(--isolated --no-cache --line-length 100)
# Errors, unused code, import order, likely bugs, outdated syntax
ruff_rules=(--select 'E,F,W,I,B,UP')
shfmt=("$tools/shfmt" -i 4 -ci)

if [ "$fix" = --fix ]; then
    "$tools/clang-format" -i "${c_files[@]}"
    "${ruff[@]}" check "${ruff_options[@]}" "${ruff_rules[@]}" --fix-only "${python_files[@]}"
    "${ruff[@]}" format "${ruff_options[@]}" "${python_files[@]}"
    "${shfmt[@]}" -w "${shell_files[@]}"
    if command -v gofmt >/dev/null; then
        gofmt -w web/*.go swarm/*.go
    fi
    exit
fi

check clang-format "$tools/clang-format" --dry-run --Werror "${c_files[@]}"
check "ruff check" "${ruff[@]}" check "${ruff_options[@]}" "${ruff_rules[@]}" "${python_files[@]}"
check "ruff format" "${ruff[@]}" format "${ruff_options[@]}" --check "${python_files[@]}"
check shfmt "${shfmt[@]}" -d "${shell_files[@]}"
check shellcheck "$tools/shellcheck" "${shell_files[@]}"
if command -v go >/dev/null; then
    # gofmt lists the files that it would change, but always succeeds
    # shellcheck disable=SC2016 # the variables are for the inner shell
    check gofmt bash -c 'changed=$(gofmt -l web/*.go swarm/*.go)
        echo -n "$changed"; [ -z "$changed" ]'
    check "go vet" go vet -C web -mod=vendor .
    check "go vet" go vet -C swarm .
else
    echo "== Go is not installed, so web/ and swarm/ are only partly checked"
fi
check "layout and licences" python3 scripts/check-layout.py

if [ ${#failed[@]} -gt 0 ]; then
    echo "lint failed: ${failed[*]}. 'make format' corrects formatting." >&2
    exit 1
fi
