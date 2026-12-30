# Setups: settings with a name

A project's VMs usually need the same options every time: an image, a directory to copy in, some servers they may reach. A setup is a
name for these.

    fvm new build dev                                 # a setup named build, with the image dev
    fvm run build -- pip download requests

The name works wherever `fvm run` and `fvm start` want an image. A new setup allows no internet access, and `fvm` says what is missing:

    fvm: blocked, because the VM may not connect there:
      pypi.org
    To allow this: fvm allow build pypi.org

So you do not have to know in advance what a program needs. Run it, read what was blocked, and decide.

## See and change the settings

`fvm show build` lists all settings, also those that you have not touched, with an example command for each. There are seven:

| Setting | Meaning | Instead of |
|---|---|---|
| `image` | What is installed in the VM | |
| `network` | Servers on the internet it may reach. `*` for all | `--allow`, `-n user` |
| `copy` | A directory to copy into it first | `-i` |
| `directory` | Where commands run | `-w` |
| `time` | When to end a command, such as `90s`, `10m` or `2h` | `-t` |
| `disk` | How much it may write, such as `500M` or `8G` | `-q` |
| `env` | Environment variables | `-e` |

    fvm set build copy .
    fvm set build time 10m
    fvm set build time none                           # remove it again
    fvm allow build '*.npmjs.org' github.com:22       # add to the servers

Options on the command line win over the setup; `--allow` adds to its servers. With `fvm start`, only `image`, `network` and `disk`
matter. Changes hold for VMs that are started afterwards. `ultravm` does not know setups yet, so give it an image and options.

## The file

All this is in `fvm.toml`, which `fvm new` creates in the current directory. `fvm` finds it from every directory below. Commit it with
your project, or edit it yourself: the commands leave your comments alone.

    [build]
    image = "dev"
    network = [
        "pypi.org",
        "files.pythonhosted.org",
    ]

This is ordinary [TOML](https://toml.io), of which `fvm` accepts only texts in quotes and lists of them. A setting that does not exist is an
error, never ignored.

If you did not write the file yourself, look at it with `fvm show` before you use it: it decides which servers the VM can reach.
[It cannot](security.md#files) copy anything into the VM from outside the directory it is in.
