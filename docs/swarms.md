# Swarms: many jobs, each in a VM of its own

For people and AI agents who want to try out many things at once, and only care about the results. `ultravm` starts a new VM for
each job, never more than your computer can take, and collects what comes out.

    ultravm run --count 100 --results tries -t 60 -i . dev -- ./try.sh {}

This copies the current directory into 100 VMs of the image `dev`, and runs `./try.sh 1` to `./try.sh 100`. The jobs do not
depend on each other. For VMs that stay and in which you work step by step, use [`fvm start`](../README.md#everyday-use).

## What each job gets

| | |
|---|---|
| `--count N` | N jobs. The input of each one is its number, starting with 1 |
| `--each FILE` | A job for each line of the file, which is its input. `-` reads the lines from stdin |
| `-i DIR` | A copy of this directory, in `/work` or where `-w` says. With `-i ideas/{}`, each job gets another one |
| `-o VM_DIR` | Is copied out of the VM at the end, also after a failure |
| `-t SECONDS` | The time limit for each job, 600 if you say nothing |
| `-n user` | Internet access. Without this there is none |
| `-e NAME=VALUE`, `-q MIB` | As for `fvm run` |

`{}` in the command and in `-i` stands for the input. Inside of a script, use `$ULTRAVM_INPUT` and `$ULTRAVM_JOB` (the number)
instead: with `sh -c "... {}"`, an input with a quote or a semicolon would become a part of the script.

    ultravm run --each ideas.txt --results out -i . -o /work/log dev -- sh -c 'make test IDEA="$ULTRAVM_INPUT"'

## The results

Everything about a swarm is in the directory that you gave with `--results`:

    out/0001/out        what job 1 has printed
    out/0001/err        the same for error messages
    out/0001/files/     what -o has copied
    out/jobs.jsonl      a line for each start and end of a job
    out/swarm.json      what was to be done
    out/ultravm.lock    shows whether it is running

`ultravm show out` counts the jobs and lists those that failed, also while the swarm is running. `--json` gives all
details of each job, for programs and agents. A job is in one of these states:

| State | |
|---|---|
| `succeeded`, `failed` | The command ended with 0, or with something else, which is the `exit_status` |
| `timed out` | It took longer than `-t` |
| `could not run` | The VM failed, not the command, for example because its kernel crashed. A command that ends with 125 looks the same |
| `running`, `waiting`, `interrupted` | It has not ended. `interrupted`: the swarm was stopped in the middle of it |

`ultravm run` waits until all have ended. Its exit status is 0 if all succeeded, 1 if not, and 125 if `ultravm` itself failed.

## Stopping and going on

`ultravm stop out`, or Ctrl-C, ends the swarm with all of its VMs. This also happens if `ultravm` is killed or crashes: no VM
is ever left behind, and there is no program in the background. `ultravm resume out` runs the jobs that are missing, and
with `--failed` also those that failed. Each starts from the beginning, in a new VM. The input directory is not stored: resume
copies it as it is then.

The directory with the results may be inside of the one that you copy with `-i`. `fvm` leaves out all directories with results of
swarms, unless you name one directly.

## How many at once

`-j` says how many jobs run at the same time. The default is the number of processor threads, which is best for jobs that compute. If
they mostly wait, for example for an AI model, use more, such as `-j 500`. If you do, or if the image has a lot of memory,
[set limits](many-vms.md#limits) first: they hold for all swarms and other VMs together.

Measured on a laptop with 24 processor threads (Ryzen AI 9 HX 370) and the `playground` image. Each was run once:

| Swarm | Time |
|---|---|
| 1000 jobs that do nothing | 1.5 s |
| 5000 jobs that do nothing | 7.7 s |
| 1000 jobs that each get a C file, compile it, run it, and copy the program out | 9.5 s |
| 1000 jobs that wait for one second, with `-j 500` | 3.1 s |

## Before you trust it

- The VMs are locked in like [any other](security.md). But the results come from them: look before you run a program from `files`, and
  do not print `out` to a terminal if the code was hostile. `ultravm show` replaces control codes.
- Of what a job prints, 100 MiB are kept (`--max-output`). What `-o` copies has no size limit except for the time.
- Variables from `-e` are stored in `swarm.json`, for `resume`. Only your user can read it, but delete it if there was a password.
- All VMs run on this computer.
