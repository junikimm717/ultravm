# Notes for coding agents

Before you change anything, read `CONTRIBUTING.md` in the top directory. It says where things go and which rules apply, and
it applies to you in full. Some tools load it from this line by themselves:

@CONTRIBUTING.md

In addition:

- Do not add files outside the places it lists. Do not leave notes, summaries or backup files behind.
- Do not claim that something works unless you ran it. Report what you did not run.
- Benchmarks and VM tests need `/dev/kvm`. Say so if it is missing, and do not skip them silently.

This file is `AGENTS.md`. The files with other names that agents look for are symbolic links to it, so change only this one.
