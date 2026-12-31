#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Installs fvm from the directory that this script is in, or removes it again. See usage().
set -euo pipefail

usage() {
    cat <<'EOF'
usage: install.sh [OPTIONS]

Installs fvm. Only needs root for directories that you may not write to.

  --prefix=DIR    install below this directory (default: ~/.local)
  --bindir=DIR    for the commands fvm, fvm-web and ultravm, which are links
                  (default: PREFIX/bin)
  --libdir=DIR    for everything else, in a subdirectory fvm (default: PREFIX/lib)
                  Tab completion for bash, zsh and fish goes to PREFIX/share
  --uninstall     remove what an installation with the same directories has put there.
                  Images and settings stay
  --check         only say what is missing on this system for the fvm in these directories
  --help

For packages: if the environment variable DESTDIR is set, everything is put below that directory
instead of /, but works only after it has been moved to its place.
EOF
}

die() {
    echo "install.sh: $*" >&2
    exit 1
}

note() {
    echo "  note: $*"
}

have() {
    command -v "$1" >/dev/null || [ -x "/usr/sbin/$1" ] || [ -x "/sbin/$1" ]
}

parse_options() {
    local name value
    while [ $# -gt 0 ]; do
        case $1 in
            --prefix=* | --bindir=* | --libdir=*)
                name=${1%%=*} value=${1#*=}
                ;;
            --prefix | --bindir | --libdir)
                name=$1 value=${2:-}
                shift
                ;;
            --uninstall)
                action=uninstall
                shift
                continue
                ;;
            --check)
                action=check
                shift
                continue
                ;;
            --help | -h)
                usage
                exit
                ;;
            *) die "unknown option $1 (to see all: --help)" ;;
        esac
        [ -n "$value" ] || die "$name needs a directory"
        value=$(realpath -ms -- "$value") # relative to where the user is
        case $name in
            --prefix) prefix=$value ;;
            --bindir) bindir=$value ;;
            --libdir) libdir=$value ;;
        esac
        shift
    done
}

# Fails if we would replace or delete something that is not ours.
check_directories() {
    local program
    if [ -e "$target" ] && [ ! -e "$target/fastvm" ]; then
        die "$target exists, but is not an installation of fvm"
    fi
    for program in "${commands[@]}"; do
        if [ "$bin/$program" = "$target" ]; then
            die "--bindir and --libdir must be different"
        fi
    done
    local link
    for link in "${!links[@]}"; do
        # -L finds links that lead nowhere
        if [ -e "$link" ] || [ -L "$link" ] && ! is_our_link "$link"; then
            die "$link exists, but does not belong to the fvm in $target"
        fi
    done
}

is_our_link() {
    [ -L "$1" ] && [ "$(realpath -m -- "$1")" = "$(realpath -m -- "$target/${links[$1]}")" ]
}

# And the directories in $share that are empty then: a home directory usually did not have them.
remove_links() {
    local link
    for link in "${!links[@]}"; do
        if is_our_link "$link"; then
            rm "$link"
        fi
        if [[ $link == "$share"/* ]] && [ -d "$share" ]; then
            (cd "$share" && rmdir -p --ignore-fail-on-non-empty -- \
                "$(dirname "${link#"$share/"}")" 2>/dev/null) || true
        fi
    done
}

# Ubuntu only lets programs with such a profile create namespaces, which our sandbox needs.
write_apparmor_profile() {
    cat >"$target/apparmor-profile" <<EOF
abi <abi/4.0>,
include <tunables/global>

profile fastvm "$libdir/fvm/fastvm" flags=(unconfined) {
  userns,
}
EOF
}

# Copy first and then rename, so that an interrupted copy does not break an installed version.
install_files() {
    local link
    (cd "$source" && sha256sum -c --quiet SHA256SUMS)
    mkdir -p "$bin" "$(dirname "$target")"
    rm -rf "$target.new" "$target.old"
    cp -R "$source/lib" "$target.new"
    cp -R "$source"/{LICENSE,README.md,docs,images,install.sh} "$target.new/"
    if [ -e "$target" ]; then
        mv "$target" "$target.old"
    fi
    mv "$target.new" "$target"
    rm -rf "$target.old"
    write_apparmor_profile
    remove_links
    for link in "${!links[@]}"; do
        if [ -e "$target/${links[$link]}" ]; then
            mkdir -p "$(dirname "$link")"
            # Relative, so that the whole prefix can be moved
            ln -sr "$target/${links[$link]}" "$link"
        fi
    done
}

# bash and fish look in ~/.local by themselves, but zsh only below /usr.
check_zsh() {
    local file=$prefix/share/zsh/site-functions/_fvm
    case $prefix in
        /usr | /usr/local) return ;;
    esac
    if have zsh && ! grep -qs 'share/zsh/site-functions' "${ZDOTDIR:-$HOME}/.zshrc"; then
        note "for tab completion in zsh, add this at the end of ~/.zshrc: source '$file'"
    fi
}

check_system() {
    local tool
    if [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ]; then
        note "no access to /dev/kvm. If it exists: sudo usermod -aG kvm $(id -un)," \
            "then log in again"
    fi
    if ! have passt; then
        note "passt is not installed. It is needed for network access and for building images"
    fi
    if [ "$(cat /proc/sys/kernel/apparmor_restrict_unprivileged_userns 2>/dev/null)" = 1 ]; then
        if ! grep -qsF "\"$target/fastvm\"" /etc/apparmor.d/fastvm; then
            note "this system stops the sandbox of fvm. To allow it, for fastvm only:" \
                "sudo cp '$target/apparmor-profile' /etc/apparmor.d/fastvm &&" \
                "sudo apparmor_parser -r /etc/apparmor.d/fastvm"
        fi
    elif ! unshare -Urn true 2>/dev/null; then
        note "unprivileged user namespaces are not available. Set FVM_SANDBOX=no-userns"
    fi
    for tool in python3 zstd mke2fs e2fsck e2image; do
        have "$tool" || note "$tool is not installed. 'fvm image' needs it"
    done
    check_zsh
    case ":$PATH:" in
        *":$bindir:"*) ;;
        *) note "$bindir is not in your PATH" ;;
    esac
}

action=install
prefix=$HOME/.local
bindir=
libdir=
parse_options "$@"
bindir=${bindir:-$prefix/bin}
libdir=${libdir:-$prefix/lib}

source=$(dirname "$(realpath "$0")")
commands=(fvm fvm-web ultravm)
stage=${DESTDIR:+$(realpath -ms -- "$DESTDIR")}
bin=$stage$bindir
share=$stage$prefix/share
target=$stage$libdir/fvm
declare -A links=( # where they are, and what in $target they lead to
    ["$share/bash-completion/completions/fvm"]=completion/fvm.bash
    ["$share/bash-completion/completions/ultravm"]=completion/fvm.bash
    ["$share/zsh/site-functions/_fvm"]=completion/fvm.zsh
    ["$share/fish/vendor_completions.d/fvm.fish"]=completion/fvm.fish
    ["$share/fish/vendor_completions.d/ultravm.fish"]=completion/fvm.fish
)
for program in "${commands[@]}"; do
    links["$bin/$program"]=$program
done
if [ "$action" = check ]; then
    check_system
    exit
fi
umask 022 # an installation by root is for everybody
check_directories

if [ "$action" = uninstall ]; then
    [ -e "$target" ] || die "there is no fvm in $target"
    remove_links
    rm -r "$target"
    echo "removed fvm from $target. Images are still in ~/.local/share/fvm, limits in ~/.config/fvm"
    exit
fi
[ -e "$source/SHA256SUMS" ] || die "this is not an unpacked release. From source: make install"
install_files
echo "installed fvm $(cat "$source/lib/VERSION") in $target, commands in $bin"
if [ -z "$stage" ]; then
    check_system
fi
