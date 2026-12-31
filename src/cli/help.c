// SPDX-License-Identifier: GPL-2.0-only
// The help texts of fvm. The first line of each command's text is also shown after a mistake.
#include "help.h"

// clang-format off
#define COMMAND_OPTIONS \
	"  -t SECONDS     kill the command after this time; the exit status is then 124.\n" \
	"                 With fvm run, copying a directory with -i counts as well\n" \
	"  -T             connect the command to this terminal, for shells and editors\n" \
	"  -w DIR         run the command in this directory of the VM\n" \
	"  -e NAME=VALUE  set an environment variable; can be repeated\n"

#define VM_OPTIONS \
	"  -n NETWORK     give the VM a network connection; without this it has none\n" \
	"                   user       the internet, but not this machine or its local network\n" \
	"                   user,lan   the local network and this machine as well\n" \
	"  --allow NAME   let the VM reach this server on the internet, nothing else; can be\n" \
	"                 repeated. pypi.org is one, *.pypi.org are all below it, and with\n" \
	"                 github.com:22 it is another port than 80 and 443. At the end, fvm\n" \
	"                 says what was blocked. Not together with -n\n" \
	"  -q MIB         how much the VM may write to its disk (default: 4096). What it writes\n" \
	"                 is kept in memory. Beyond the limit, writes fail. With --keep: how\n" \
	"                 big the disk may become (default: as long as there is space)\n" \
	"  -W SECONDS     wait at most this long if the limits for all VMs are reached (see:\n" \
	"                 fvm limits). The exit status is then 123. Default: any time\n" \
	"  -v             show the VM's console and the hypervisor's messages on stderr\n"

#define IMAGE_ARGUMENT \
	"IMAGE is the name or ID of an image (see: fvm image ls), the name of a setup (see: fvm\n" \
	"new --help) or of a checkpoint (see: fvm checkpoint --help), or the path of a snapshot\n" \
	"file.\n"

const char help_overview[] =
	"usage: fvm COMMAND ...\n"
	"\n"
	"Runs commands in virtual machines that start in milliseconds from a snapshot.\n"
	"\n"
	"A new VM for one command, thrown away afterwards:\n"
	"  fvm run [OPTIONS] IMAGE -- COMMAND...\n"
	"  fvm run IMAGE                     a shell, to use yourself\n"
	"\n"
	"A VM that stays, for many commands:\n"
	"  fvm start [OPTIONS] IMAGE NAME\n"
	"  fvm exec [OPTIONS] NAME -- COMMAND...\n"
	"  fvm cp PATH NAME:PATH             copy a file or directory into the VM\n"
	"  fvm cp NAME:PATH PATH             or out of it\n"
	"  fvm forward NAME [PORT...]        reach servers in the VM from this computer\n"
	"  fvm save NAME IMAGE               make an image from it, to start others like it\n"
	"  fvm ls                            list these VMs\n"
	"  fvm stop NAME                     throw it away\n"
	"\n"
	"Trying several things from the same point, with all programs still running:\n"
	"  fvm fork NAME NEW_NAME...         more VMs that go on from where this one is\n"
	"  fvm checkpoint NAME NEW_NAME      keep how it is now, to start VMs from it later\n"
	"  fvm start CHECKPOINT NAME         or fvm run CHECKPOINT -- COMMAND...\n"
	"  fvm rm CHECKPOINT                 delete it\n"
	"  fvm tree                          which VMs and checkpoints come from which\n"
	"\n"
	"A VM that also stays after it was stopped:\n"
	"  fvm start --keep [OPTIONS] IMAGE NAME\n"
	"  fvm stop NAME                     switch it off, but keep its disk\n"
	"  fvm start [OPTIONS] NAME          switch it on again\n"
	"  fvm rm NAME                       delete it\n"
	"\n"
	"Settings with a name, for the VMs of a project, kept in its fvm.toml:\n"
	"  fvm new NAME IMAGE                then use NAME like an image: fvm run NAME\n"
	"  fvm show [NAME]                   all settings, and how to change them\n"
	"  fvm allow NAME SERVER...          let its VMs reach servers on the internet\n"
	"  fvm set NAME SETTING VALUE...\n"
	"\n"
	"Other:\n"
	"  fvm image ...                     build, import, export, list and remove images\n"
	"  fvm init                          keep the images of this directory in the directory\n"
	"  fvm limits [vms=N] [memory=MIB]   how many VMs may run at once; more have to wait\n"
	"  fvm version\n"
	"\n"
	"For the options of a command: fvm COMMAND --help\n"
	"\n"
	"Exit status: that of the command in the VM, or\n"
	"  123  the VM had to wait for others for longer than -W allows\n"
	"  124  the command ran into the time limit\n"
	"  125  fvm failed, or the VM ended before the command did\n"
	"  126  the command cannot be run\n"
	"  127  the command was not found in the VM\n";

const char help_run[] =
	"usage: fvm run [OPTIONS] IMAGE [-- COMMAND...]\n"
	"\n"
	"Starts a new VM, runs the command in it, and throws the VM away. Without a command, runs\n"
	"a shell, in your terminal if there is one.\n"
	"\n"
	"At a terminal, it also shows how long the VM took to start, until the command ran:\n"
	"⚡ below 15 ms, 🚀 30, 🐇 100, 🚲 500, 🐢 2000, or 🐌\n"
	"\n"
	IMAGE_ARGUMENT
	"\n"
	COMMAND_OPTIONS
	"  -i HOST_DIR    first copy the contents of this directory into the VM, to the directory\n"
	"                 given with -w (default: /work)\n"
	"  -o VM_DIR=HOST_DIR\n"
	"                 when the command has ended, also with a failure, copy the contents of\n"
	"                 VM_DIR to HOST_DIR, which must not exist yet. Has the time of -t again\n"
	VM_OPTIONS;

const char help_start[] =
	"usage: fvm start [--keep] [OPTIONS] IMAGE NAME, or fvm start [OPTIONS] NAME\n"
	"\n"
	"Starts a VM that runs until 'fvm stop NAME'. Use it with fvm exec and fvm cp.\n"
	IMAGE_ARGUMENT
	"\n"
	"With --keep, the VM gets a disk of its own, and keeps it when it is stopped or the\n"
	"computer is switched off. 'fvm start NAME' starts it again. Choose the options each\n"
	"time: they are not remembered.\n"
	"\n"
	"  --keep         keep the disk, until 'fvm rm NAME'. It is a file that grows when the\n"
	"                 VM needs more, and shrinks when it is stopped. To limit it: -q\n"
	VM_OPTIONS
	"                 (for as long as it runs: whoever captures stderr has to wait for that)\n";

const char help_exec[] =
	"usage: fvm exec [OPTIONS] NAME [-- COMMAND...]\n"
	"\n"
	"Runs a command, or else a shell, in a VM that was started with 'fvm start'. Up\n"
	"to 64 commands and connections can be open in a VM at the same time; more have to wait.\n"
	"\n"
	COMMAND_OPTIONS;

const char help_cp[] =
	"usage: fvm cp [-t SECONDS] FROM TO\n"
	"\n"
	"Copies a file or a directory between this computer and a running VM. One of the two is\n"
	"in the VM: NAME:PATH. Without a / in front, that path is relative to /root.\n"
	"\n"
	"  fvm cp notes.txt job1:/work/      into the VM\n"
	"  fvm cp job1:/work/notes.txt .     out of it\n"
	"  fvm cp project job1:/work         /work, or /work/project if /work already exists\n"
	"  fvm cp project/. job1:/work       always what is in it, without the directory itself\n"
	"\n"
	"In the VM, missing directories are created, and files with the same name are replaced.\n"
	"Here, a file is replaced, but a directory has to be new: the VM decides what is in it,\n"
	"and must not be able to overwrite anything of yours.\n"
	"\n"
	"  -t SECONDS     give up after this time; the exit status is then 124\n";

const char help_forward[] =
	"usage: fvm forward NAME [[HOST_PORT:]PORT...]\n"
	"\n"
	"Makes ports of a VM that was started with 'fvm start' available on this computer, at\n"
	"127.0.0.1, until you end it with Ctrl-C or the VM ends. Without ports, lists those that\n"
	"somebody listens on in the VM.\n"
	"\n"
	"  fvm forward job1 8080             127.0.0.1:8080 leads to port 8080 of the VM\n"
	"  fvm forward job1 9000:80 5432     several at once, and another number here\n"
	"\n"
	"This is no network connection. It works for VMs without -n, and the VM cannot use it to\n"
	"reach anything. Up to 64 connections can be open at once. Everybody who is logged in to\n"
	"this computer can use the ports.\n";

const char help_save[] =
	"usage: fvm save [-t SECONDS] NAME IMAGE\n"
	"\n"
	"Makes an image from what is on the disk of a VM that was started with 'fvm start'. New\n"
	"VMs of it can get other permissions, such as no network. If another image has that\n"
	"name, it is kept as the previous one (see: fvm image undo --help).\n"
	"\n"
	"Running programs do not come along, nor do files in /tmp, /run and /dev/shm. The\n"
	"image is booted once, and starts its services: those in /etc/rc2.d, where Debian's\n"
	"packages put them, and /etc/rc.local. They then run in every new VM from the start.\n"
	"Their messages are in /var/log/fvm-boot.log.\n"
	"\n"
	"The VM goes on running. Programs that write have to wait while its disk is copied.\n"
	"\n"
	"  -t SECONDS     give up copying after this time; the exit status is then 124\n";

const char help_fork[] =
	"usage: fvm fork [OPTIONS] NAME NEW_NAME...\n"
	"\n"
	"Starts more VMs, which go on from where a running one is: with its files, its memory and\n"
	"its running programs. The original stands still for about a millisecond. From then on\n"
	"they do not notice each other, and each can be forked again.\n"
	"\n"
	"  fvm start dev job1\n"
	"  fvm exec job1 -- ./install.sh\n"
	"  fvm fork job1 try-a try-b         two copies of it, where that is done already\n"
	"\n"
	"Commands that somebody runs with fvm exec at that moment end in the new VMs, and so do\n"
	"their network connections. Programs in the background go on. The new VMs may do what\n"
	"the original may (-n, --allow, -q), unless you choose something else:\n"
	"\n"
	"  -t SECONDS     give up saving after this time (default: 60)\n"
	VM_OPTIONS
	"\n"
	"Not for VMs with a disk of their own (--keep).\n";

const char help_checkpoint[] =
	"usage: fvm checkpoint [-t SECONDS] NAME CHECKPOINT\n"
	"\n"
	"Keeps how a running VM is now, with its memory and all running programs. The VM goes\n"
	"on. Any number of VMs can start from it later, also after this computer was restarted:\n"
	"\n"
	"  fvm checkpoint job1 installed\n"
	"  fvm start installed job2          use it like an image\n"
	"  fvm rm installed\n"
	"\n"
	"It takes up to as much space as the VM uses memory, but less if it was saved before.\n"
	"Everything in the memory is in there, also passwords and keys.\n"
	"\n"
	"It only works on this computer, and with this version of fvm. To keep the files of a VM\n"
	"for longer, use fvm save.\n"
	"\n"
	"  -t SECONDS     give up after this time (default: 60)\n";

const char help_tree[] =
	"usage: fvm tree\n"
	"\n"
	"Shows which running VMs and checkpoints come from which. Those in between that do not\n"
	"exist any more are marked as gone.\n";

const char help_stop[] =
	"usage: fvm stop NAME\n"
	"\n"
	"Ends a VM that was started with 'fvm start'. Everything in it is lost.\n"
	"\n"
	"If it was made with --keep, its disk is kept. Its programs are asked to end, and have 10\n"
	"seconds for that. Then its disk is booted once, so that the next start is fast. This\n"
	"starts its services, like after fvm save. See: fvm save --help\n";

const char help_rm[] =
	"usage: fvm rm NAME\n"
	"\n"
	"Deletes a VM that was made with 'fvm start --keep', with everything on its disk. It must\n"
	"not be running. Also deletes checkpoints. VMs that were started from one go on.\n";

const char help_ls[] =
	"usage: fvm ls\n"
	"\n"
	"Lists the VMs that were started with 'fvm start', and whether they are still running.\n"
	"To forget one that is dead: fvm stop NAME. Those marked as kept have a disk of their\n"
	"own, and can be started again: fvm start NAME\n";

const char help_limits[] =
	"usage: fvm limits [vms=N] [memory=MIB]\n"
	"\n"
	"Limits what all your VMs take together. If a new one does not fit, 'fvm run' and\n"
	"'fvm start' wait in line until others have ended. Without arguments, shows the limits\n"
	"and how much of them is taken.\n"
	"\n"
	"  vms=N          how many VMs may run at once\n"
	"  memory=MIB     how much memory they may use at most, if each one uses all that it can:\n"
	"                 the memory of its image, and the disk writes that -q allows\n"
	"\n"
	"'none' instead of a number removes a limit. VMs that were started while there was none\n"
	"are not counted.\n";

const char help_init[] =
	"usage: fvm init\n"
	"\n"
	"Creates .fvm in the current directory. Whenever fvm runs there or below, it keeps its\n"
	"images in it, instead of in ~/.local/share/fvm. Then a project can be deleted with\n"
	"everything that belongs to it. FVM_HOME takes precedence.\n";

const char help_new[] =
	"usage: fvm new NAME IMAGE\n"
	"\n"
	"Makes a setup: settings with a name, so that nobody has to type them again. It is stored\n"
	"in fvm.toml, in this directory, or the next one above that has such a file. You can\n"
	"edit it, and commit it together with your project.\n"
	"\n"
	"  fvm new build dev                 a setup named build, with the image dev\n"
	"  fvm set build copy .              copy this directory into its VMs\n"
	"  fvm run build -- make             use it. Options that you give here win\n"
	"  fvm show build                    all settings, and how to change them\n"
	"\n"
	"If an image has the same name, the setup is used.\n";

const char help_allow[] =
	"usage: fvm allow NAME SERVER...\n"
	"\n"
	"Lets the VMs of a setup reach servers on the internet, in addition to those that it\n"
	"allows already. It holds for VMs that are started from now on.\n"
	"\n"
	"  fvm allow build pypi.org files.pythonhosted.org\n"
	"  fvm allow build '*.npmjs.org'     everything below npmjs.org\n"
	"  fvm allow build github.com:22     another port than 80 and 443\n"
	"  fvm allow build '*'               all of the internet\n";

const char help_set[] =
	"usage: fvm set NAME SETTING VALUE...\n"
	"\n"
	"Changes a setting of a setup. The value 'none' removes it. To see all settings, with an\n"
	"example for each: fvm show NAME\n";

const char help_show[] =
	"usage: fvm show [NAME]\n"
	"\n"
	"Shows all settings of a setup, also those that are not set, and how to change them.\n"
	"Without a name, lists the setups that can be used in this directory.\n";

const char help_version[] =
	"usage: fvm version\n"
	"\n"
	"Prints the version, and a checksum of the source code that snapshots depend on.\n";
