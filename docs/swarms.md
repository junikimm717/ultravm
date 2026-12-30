# Swarms: many jobs, each in a VM of its own

For people and AI agents who want to try out many things at once, and only care about the results. `ultravm` starts a new VM for
each job, never more than your computer can take, and collects what comes out. It can also use [several machines](#on-several-machines).

    ultravm run --count 100 --results tries -t 60 -i . dev -- ./try.sh {}

This copies the current directory into 100 VMs of the image `dev`, and runs `./try.sh 1` to `./try.sh 100`. The jobs do not
depend on each other. For VMs that stay and in which you work step by step, use [`fvm start`](using.md#a-vm-that-stays).

## What each job gets

| | |
|---|---|
| `--count N` | N jobs. The input of each one is its number, starting with 1 |
| `--each FILE` | A job for each line of the file, which is its input. `-` reads the lines from stdin |
| `-i DIR` | A copy of this directory, in `/work` or where `-w` says. With `-i ideas/{}`, each job gets another one |
| `-o VM_DIR` | Is copied out of the VM at the end, also after a failure |
| `-t SECONDS` | The time limit for each job, 600 if you say nothing |
| `--allow NAME` | Access to this server on the internet, as for `fvm run`; can be repeated |
| `-n user` | Access to all of the internet. Without one of the two there is none |
| `-e NAME=VALUE`, `-q MIB` | As for `fvm run` |

`{}` in the command and in `-i` stands for the input. Inside of a script, use `$ULTRAVM_INPUT` and `$ULTRAVM_JOB` (the number)
instead: with `sh -c "... {}"`, an input with a quote or a semicolon would become a part of the script.

    ultravm run --each ideas.txt --results out -i . -o /work/log dev -- sh -c 'make test IDEA="$ULTRAVM_INPUT"'

All jobs get the same image: the one that the name meant at the start. You can build or save a new `dev` while a swarm runs. On several
machines, those that do not have exactly this image get no jobs.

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
copies it as it is then. It uses the same image as before, and refuses to go on if that has been deleted. This happens if its name got
two newer ones while the swarm was stopped.

The directory with the results may be inside of the one that you copy with `-i`. `fvm` leaves out all directories with results of
swarms, unless you name one directly.

## How many at once

`-j` says how many jobs run at the same time. The default is the number of processor threads, which is best for jobs that compute. If
they mostly wait, for example for an AI model, use more, such as `-j 500`. If you do, or if the image has a lot of memory,
[set limits](many-vms.md#limits) first: they hold for all swarms and other VMs together.

Measured on a laptop with 24 processor threads (Ryzen AI 9 HX 370) and the `playground` image. Each was run once,
except for the third. That took 8.6 s twice, but 15 and 25 s when Linux first had to free memory:

| Swarm | Time |
|---|---|
| 1000 jobs that do nothing | 1.3 s |
| 5000 jobs that do nothing | 5.4 s |
| 1000 jobs that each get a C file, compile it, run it, and copy the program out | 8.6 s |
| 1000 jobs that wait for one second, with `-j 500` | 3.0 s |

## On several machines

    ultravm setup alice@one,two,three dev                     # once, and after changes
    ultravm run --on alice@one,two,three --count 1000 --results tries -i . dev -- ./try.sh {}

The jobs then run on these machines instead of yours. `local` stands for your own. You need `ssh` access to each without a password: `ssh two true`
has to work without a question.

`ultravm setup` copies your installed `fvm` to `~/.local` on each machine, without root, and the image `dev`. Then it starts a VM
there. If something is missing that needs root, such as access to `/dev/kvm`, it says what to do. Run it again after that, or when you have
updated `fvm` or the image: it only copies what differs. Good to know:

- If a machine has another image with that name, the name moves to yours. To go back, run `fvm image undo dev` there
- An older `fvm` in `~/.local` is replaced. While a swarm runs on a machine, this is refused
- If you have built `fvm` yourself, it needs a Linux on the other machines that is as new as yours. That from a release runs on older ones, too

The directory from `-i` is sent along, and results come back as soon as a job ends. Machines that are faster get more jobs. `-j` counts
for each machine. The machines need no open ports besides that of `ssh`, and no contact with each other. The computer that you start
it on is the coordinator: everything goes through it, so it should have a good connection.

### When something breaks

You do not have to do anything if machines crash or the network fails:

| What happens | What `ultravm` does |
|---|---|
| A machine cannot be reached | It goes on for 30 seconds (`--lease`). If there is contact again by then, nothing is lost. Otherwise it ends its VMs by itself, and a moment later others get the jobs |
| A machine or its worker crashes | Others get the jobs as soon as it is back or its time is over |
| A worker hangs | A second process ends it, and its VMs with it |
| VMs fail on a machine | The job is tried again, 5 times in all (`--tries`). If a test VM fails there as well, the machine gets no more jobs |
| Your computer crashes, or `ultravm` is killed | The machines end their VMs when their time is over. `ultravm resume tries` goes on, and takes over what is still running |
| No machine can be reached for 10 minutes | It gives up. `resume` goes on later |

Two things are certain as long as only one `ultravm` runs the swarm: each job has exactly one result, and never runs twice at the
same time. But it can run again after it was interrupted. If your jobs change something outside of their VM, such as a database
on the internet, they have to be prepared for that.

How this works is described in [`swarm/protocol.go`](../swarm/protocol.go). It is tested in two ways:

- `make test-swarm` runs a thousand simulated swarms in which messages get lost, come twice or minutes late, machines and
  coordinators crash, and clocks disagree. Then it runs a real one on 6 pretended machines on your computer, while it
  kills processes and cuts connections. [`tests/swarm_mutants.py`](../tests/swarm_mutants.py) breaks 16 rules, one at a time, to see that
  the simulation notices.
- On 10 small rented machines (AWS `c8i.large` with 2 processor threads, in two data centres, coordinated by a laptop at home) it ran
  6000 jobs. Within 4 minutes, there were 136 faults: connections cut, blocked in one direction or losing packets, workers and VMs
  killed, machines reset without warning. The coordinator was killed 8 times, and one machine deleted for good. Each job
  ended exactly once, with the right result. The logs of the machines, whose clocks agreed to within 0.01 ms, show that no job ever
  ran on two of them at once. The smallest pause between two was 0.5 s. This is not a part of the automatic tests.

Without faults, these 10 machines did 1000 jobs that do nothing in 3.5 s. A single VM took 27 ms there. Nobody has used more than 10
machines yet.

### On rented machines

`fvm` needs `/dev/kvm`, which most rented machines do not have, because they are VMs themselves. At AWS, some types with Intel
processors have it, such as `c8i`, if you start them with the CPU option `NestedVirtualization=enabled`. There, a processor sometimes refuses to run
any VM for up to 0.15 s. `fastvm` then waits and tries again, for at least 2 seconds.

## Before you trust it

- The VMs are locked in like [any other](security.md). But the results come from them: look before you run a program from `files`, and
  do not print `out` to a terminal if the code was hostile. `ultravm show` replaces control codes.
- Of what a job prints, 100 MiB are kept (`--max-output`). What `-o` copies has no size limit except for the time.
- Variables from `-e` are stored in `swarm.json`, for `resume`. Only your user can read it, but delete it if there was a password.
- With `--on`, the other machines see your input and can make up results. Only use machines that you trust.
