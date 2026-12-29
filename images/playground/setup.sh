#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Install the packages of the playground image, and make its shell pleasant to use. Runs once, as
# root, in a VM with internet access.
set -eu

# The state of the Debian package archive to install from. Change it to get newer packages.
archive_date=20261215T000000Z

rm -f /etc/apt/sources.list.d/*
# The signatures of an old archive have expired by definition, hence check-valid-until=no.
printf 'deb [check-valid-until=no] http://snapshot.debian.org/archive/%s\n' \
    "debian/$archive_date trixie main" \
    "debian-security/$archive_date trixie-security main" >/etc/apt/sources.list

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq

# Languages
apt-get install -y -qq --no-install-recommends \
    gcc g++ libc6-dev lua5.4 make nodejs perl python3 python3-pip python3-venv ipython3 \
    sqlite3 >/dev/null
# Editors and tools
apt-get install -y -qq --no-install-recommends \
    bash-completion bat btop ca-certificates curl fastfetch fd-find file fzf git htop iproute2 \
    jq less micro nano ncurses-term ncdu procps ripgrep strace tmux tree vim >/dev/null
# Toys
apt-get install -y -qq --no-install-recommends \
    bastet bsdgames cmatrix cowsay figlet fortune-mod fortunes-min lolcat moon-buggy nsnake \
    sl >/dev/null

# Debian gives these other names, because theirs were taken.
ln -s /usr/bin/batcat /usr/local/bin/bat
ln -s /usr/bin/fdfind /usr/local/bin/fd

cat >/root/.bash_profile <<'EOF'
. ~/.bashrc
cat /etc/motd
EOF

cat >/root/.bashrc <<'EOF'
export EDITOR=nano PAGER=less PATH=$PATH:/usr/games
alias ls='ls --color=auto' ll='ls -lh' la='ls -lAh' grep='grep --color=auto' python=python3
alias goodies='cat /etc/goodies'
HISTCONTROL=ignoreboth
PS1='\[\e[1;32m\]\u@\h\[\e[0m\]:\[\e[1;34m\]\w\[\e[0m\]\$ '
# Login shells have loaded this already, and it takes longer than starting bash
if [ -z "${BASH_COMPLETION_VERSINFO-}" ]; then
    . /usr/share/bash-completion/bash_completion
fi
. /usr/share/doc/fzf/examples/key-bindings.bash 2>/dev/null || true
EOF

green=$(printf '\033[1;32m')
bold=$(printf '\033[1m')
plain=$(printf '\033[0m')

cat >/etc/motd <<EOF
${green}Welcome!${plain} This is your own Linux computer. You are its administrator, so go ahead and
break things: it is thrown away when you leave. Do not type any secrets into it.

Type ${bold}goodies${plain} to see what is installed.

EOF

cat >/etc/goodies <<EOF
${bold}Languages${plain}   python3, ipython3, node, gcc, g++, lua, perl, sqlite3, make
${bold}Editors${plain}     nano (easy), micro (easy, with mouse), vim
${bold}Tools${plain}       git, tmux, jq, rg, fd, fzf (Ctrl-R), bat, tree, ncdu, strace, curl
${bold}Look around${plain} fastfetch, htop, btop
${bold}Games${plain}       bastet, nsnake, moon-buggy, robots, tetris-bsd, adventure
${bold}Silly${plain}       cmatrix, sl, fortune | cowsay | lolcat, figlet hello
EOF

# Smaller images are quicker to copy and export.
apt-get clean
rm -rf /var/lib/apt/lists/*
