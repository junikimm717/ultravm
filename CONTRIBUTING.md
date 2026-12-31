# Contributing

The rules that keep this repository readable. `make lint` enforces the ones a machine can check, and has to pass.

## Where things go

| Place | What belongs there |
|---|---|
| `src/vmm/` | `fastvm`, the program that runs one virtual machine. One `.c` file per topic, shared declarations in headers |
| `src/cli/` | `fvm`, the command people use, and `fvm-image`, which it calls to manage images |
| `src/agent/` | the program inside the VM that runs commands for `fvm` |
| `src/completion/` | tab completion for bash, zsh and fish. They only ask `fvm` and `ultravm`, which know what can come next |
| `web/` | `fvm-web`, the server and page that give visitors a terminal in a VM. `web/vendor/` and `web/static/xterm/` are the code of others: never edit them |
| `swarm/` | `ultravm`, which runs many jobs at once, each in a VM. It only uses the command `fvm`, and `release/install.sh` to set up other machines |
| `kernel/` | the Linux configuration, and our patches to Linux |
| `images/NAME/` | recipes for VM images |
| `tests/` | everything that answers "does it work?" |
| `tests/guests/` | scripts and programs that tests run inside a VM |
| `tests/fuzz/` | tests that attack the device code and the security filters with generated input |
| `tests/sandbox/` | tests that try to break out of the sandbox |
| `bench/` | everything that answers "how fast is it?" |
| `examples/` | small, complete things a user might copy |
| `scripts/` | helpers for building and checking. People run them through `make` |
| `release/` | how the release is built, and its installer |
| `docs/` | longer explanations. One topic per file, linked from the README |
| `build/`, `dist/` | generated. Never edited, never committed |

Nothing else goes in the top directory. If something fits nowhere, change this table in the same commit.

Notes for coding agents are in `AGENTS.md`. `CLAUDE.md`, `GEMINI.md`, `.cursorrules` and others are symbolic links to it,
because each tool looks for its own name.

## Code

- **One statement per line, one job per function.** Lines have at most 100 characters, functions about 60 lines, files
  about 500. If a function needs a comment to divide it into parts, make the parts functions.
- **Names say what a thing is.** `frame_length`, not `l`. Short names are for loop counters and for terms from a
  specification (`iov`, `lcr`). No abbreviations that only the author knows.
- **Comments say why**, not what: a constraint, a surprise, the reason for an odd choice. A comment that repeats the code
  is noise. So are notes about the history ("v2", "now uses"): that is what the commit log is for.
- **No dead code**, no options nobody uses, no "just in case". Deleting is a contribution.
- **Do not repeat yourself across files.** Compiler flags live in the `Makefile`, pinned versions in one place each.
- **Errors tell the user what to do.** Say what failed, on what, and what helps.
- In C: `#pragma once`, `NULL` for null pointers, `sizeof(x)` with parentheses.
- C is formatted by `clang-format`, Go by `gofmt`, Python by `ruff`, shell by `shfmt`. Shell scripts start with `set -euo pipefail` and pass
  `shellcheck`. If a shell script needs functions with state, arrays of arrays or parsing, write it in Python.
- Every source file starts with a licence line (`SPDX-License-Identifier: GPL-2.0-only`) and one sentence saying what it is.

## Security

The guest is hostile, always. In `src/vmm/`:

- Everything the guest controls is read once, copied, and checked before use. Guest memory is only reached through the
  function that checks its bounds.
- New system calls, file descriptors or network access after the sandbox is up need a reason in the commit message.
- The sandbox fails closed: if a step does not work, the VM does not start.

## Tests

- **A test must be able to fail.** For every "this is blocked", also show the case where it is not. For every new kind of
  bug the fuzzer should find, plant one in `tests/fuzz/mutants.py` and see that it does.
- A fixed bug gets a test that failed before the fix.
- Tests clean up after themselves and need neither root nor a particular machine.
- **Tests have to be quick**, or nobody runs them. Check a rule in the cheapest place where it can break: a function rather than a
  VM, a VM rather than ten. Wait for an event, not for a time. Think twice before adding one that takes over 5 seconds.
- Tests in `tests/` run at the same time. If one changes what others use, such as the test image, register it with `alone=True`.

## Speed

- Measure before and after. Say on which hardware, how often, and whether the numbers vary.
- If a change makes things faster only on some machines, say so. If it did not help, remove it.

## Writing

- Write for someone who has never seen this project. Use ordinary words. Explain a technical term the first time, or do
  without it. Never use a name we made up without saying what it is.
- The README answers: what is this, how do I use it, what should I know before trusting it. The rest goes to `docs/`:
  the README is no manual, and stays at about 100 lines. Its install steps and examples have to work for someone who has nothing yet.
- Claims come with their limits. Untested is called untested.

## What to run, and when

Check your work, but do not run everything after every change. Each line includes only what can break by it.

| When | What | Takes |
|---|---|---|
| While you work | The tests of what you change: `tests/run.sh --only TEXT`, where TEXT is part of their names. `cd web && go test -run NAME .` | seconds |
| Before a commit | `make lint`, and `make test` once | 25 s |
| ... if you changed `web/`, or `src/agent/multiplexer.*` | `make test-web` | 15 s |
| ... if you changed `swarm/`, or how `fvm run` works | `make test-swarm` | 1 min |
| ... if you changed the rules in `swarm/protocol.go`, or the simulation | `tests/swarm_mutants.py` | 2 min |
| ... if you changed how `fastvm` handles data of the guest | `make fuzz` | 1 min |
| ... if you changed its filters or the rules for direct connections | `make test-policy` | 1 min |
| ... if you changed how disks grow, or our patches to ext4 | `make test-crash` | 30 s |
| ... if you changed the fuzzer, or added a device | `tests/fuzz/mutants.py devices` | 2 min |
| Before a release | `make release-check` | minutes |

- Only text changed? `make lint` is enough. But run the commands that you document.
- A test failed once and passes now? Find out why before you go on. Repeating is for finding rare failures, not for being sure.
- Commit only after looking at the results.
