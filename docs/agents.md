# For AI agents

You have been asked to run or build something with `fvm`, for example because the code is not trusted, or because it must not
change the user's computer. This page is all that you need for that.

## Rules

- Install packages and run the project **in a VM**, not on the user's computer.
- Run `fvm init` in the project's directory first. It keeps all images in `.fvm` there, and git ignores them. Otherwise they
  end up in the user's home directory.
- Do not delete images or stop VMs that you did not make. `fvm image ls` and `fvm ls` also show those of others.
- Always give a time limit (`-t SECONDS`).
- Do not put passwords or keys into images, nor into the directory with the recipe.
- Allow internet access only for commands that need it, and only to the servers they need: `--allow pypi.org`. If `fvm` says that it
  blocked another one, ask the user before you allow it, unless it obviously belongs to what you were asked to do. The code in the VM
  can send away what it sees. `-n user` allows all of the internet.

## Use the project's settings

If there is an `fvm.toml`, `fvm show` lists its setups, and `fvm show NAME` what they contain. Use them like an image:
`fvm run NAME -- COMMAND`. Otherwise make one instead of repeating options ([more](setups.md)):

    fvm new build IMAGE
    fvm set build copy .
    fvm set build time 10m

## Run something

    fvm run -t 60 -i . -w /work IMAGE -- make test

This copies the current directory into a new VM, runs one command, and throws the VM away. Output and exit status are those of
the command. Changes do not come back. To get files out at the end, also after a failure, add `-o /work/dist=./result`; `./result`
must not exist yet. For several steps, use a VM that stays:

    fvm start IMAGE NAME
    fvm push NAME . /work
    fvm exec -t 600 -w /work NAME -- make
    fvm pull NAME /work/dist ./result          # ./result must not exist yet
    fvm stop NAME                              # always, also after a failure

Everything in it is lost when it is stopped. If the work has to go on another day, use `fvm start --keep IMAGE NAME`: its disk
then stays after `fvm stop NAME`, and `fvm start NAME` continues. Tell the user that it exists, and that `fvm rm NAME` deletes
it. Do not delete it yourself unless you made it and nobody needs it any more.

Commands do not wait for each other, so you can run a long one and look around at the same time. Choose a NAME that nobody else
uses, such as the project's name with a number.

To let the user see a web page or another server that runs in the VM, tell them this command, or run it in the background:

    fvm forward NAME 8080                      # 127.0.0.1:8080 of the computer leads to port 8080 of the VM

It works without `-n user`. End it when it is not needed any more.

## Try many things at once

    ultravm run --each ideas.txt --results DIR -t 300 -i . -o /work/log IMAGE -- sh -c 'make test IDEA="$ULTRAVM_INPUT"'
    ultravm show --json DIR                    # state, exit status and seconds of each job; also while it runs

This runs one job for each line of `ideas.txt`, each in a new VM. DIR must not exist yet. The output of job 7 is in `DIR/0007/out` and
`DIR/0007/err`, its files from `-o` in `DIR/0007/files`. The exit status is 0 if all succeeded and 1 if not. Nothing has to be
cleaned up except for DIR. To end it early: `ultravm stop DIR`. [More](swarms.md).

## Go back, or try several ways from one point

Before you do something that may break what works, or that has several ways, keep the point where you are. It takes milliseconds, and
includes the memory and the programs that are running:

    fvm checkpoint NAME before-upgrade         # NAME goes on
    fvm start before-upgrade NAME-2            # as often as you like: a VM that is exactly there again
    fvm fork NAME try-a try-b                  # or two copies that go on from now, without a name for the point
    fvm tree                                   # what comes from what

Commands that are running with `fvm exec` at that moment end in the copies. The copies share all random numbers, keys and logins that
programs already had in memory. Delete checkpoints with `fvm rm` and stop the copies when nobody needs them any more.

## Make an image

Do this if you need packages more than once: a VM starts in milliseconds with everything installed. Create a directory with two
files, for example `vm/`, that can be committed together with the project.

`vm/recipe`:

    base   = debian:12        # any public container image
    size   = 4G               # disk; only what is used takes space
    memory = 2048             # MiB
    cpus   = 2

`vm/setup.sh`, which runs once, as root, in a VM with internet access. It stops at the first command that fails:

    export DEBIAN_FRONTEND=noninteractive
    apt-get update -qq
    apt-get install -y -qq --no-install-recommends python3-pip >/dev/null
    pip install --break-system-packages -q -r requirements.txt

It runs in a copy of `vm/`, so put files that it needs there. The copy is deleted afterwards. Then:

    fvm init
    fvm image build NAME vm
    fvm run NAME -- python3 --version

To change the image, edit the files and build again. The old one stays if the build fails.

## Hand over a VM

To let others continue from what you have set up, but with fewer permissions:

    fvm save -t 300 NAME IMAGE                 # what is on the disk becomes an image; the VM goes on running
    fvm run -t 60 IMAGE -- ...                 # a copy, without internet unless there is -n user

- Set up services so that they start at boot. There is no systemd. What Debian packages install does so by itself. For
  everything else create `/etc/rc.local`, executable, starting with `#!/bin/sh`. It may run a server in the foreground.
- Files in `/tmp`, `/run` and `/dev/shm` are lost.
- Delete passwords, keys and logins before you save, for example in `~/.config`, `~/.netrc` and the history of the shell.
- Check the result: `fvm run IMAGE -- cat /var/log/fvm-boot.log`, and try the services.

## When something goes wrong

| Exit status or message | Meaning |
|---|---|
| 123 | No place was free within the time of `-W`. Others are using the computer, so try again later |
| 124 | The time limit was reached |
| 125 | `fvm` failed. The reason is on stderr |
| "blocked, because the VM may not connect there" | Add `--allow NAME` to `fvm run` or `fvm start`, with the name from the message |
| Name lookups fail in the VM, after some seconds | It has no internet access. Add `--allow NAME`, or `-n user` for all of it |
| A server takes seconds to start in a VM without network | It looks up a name first. Have it listen on `localhost`; for Python: `python3 -m http.server --bind localhost 8080` |
| "No space left on device" | With `--keep`, the computer has no space left, or the limit from `-q` is reached: delete something. Otherwise raise `size` in the recipe, or allow more disk writes with `-q MIB` |
| A process is killed without a message | Probably out of memory. Raise `memory` in the recipe, and build again |

## Clean up

    fvm image clean                            # deletes downloads that only building needs
    rm -r .fvm                                 # deletes all images of this project, and its VMs from start --keep

More: [images](images.md), [many VMs at once](many-vms.md), [security](security.md).
