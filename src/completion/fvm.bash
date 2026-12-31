# SPDX-License-Identifier: GPL-2.0-only
# Tab completion for fvm and ultravm in bash. The programs themselves know what can come next.
# shellcheck shell=bash
#
# bash-completion loads this file when it is needed. Without that: source it in ~/.bashrc

# Adds the files or directories that start with $current.
_fvm_add_paths() {
    local start=$current home='' tilde='' path
    if [[ $current == \~/* ]]; then
        home=$HOME tilde='~' start=$HOME${current:1}
    fi
    while IFS= read -r path; do
        local quoted ending=' '
        [ -d "$path" ] && ending=/
        printf -v quoted %q "${path#"$home"}"
        quoted=$tilde$quoted$ending
        COMPREPLY+=("${quoted#"$finished"}")
    done < <(compgen "$1" -- "$start")
}

_fvm() {
    local line=${COMP_LINE:0:COMP_POINT} program=${1/#\~/$HOME}
    local -a words
    # Not from COMP_WORDS, because bash separates words at the : in job1:/work
    # shellcheck disable=SC2162 # \ can stand before a space here
    read -a words <<<"$line"
    [[ $line == *[[:space:]] ]] && words+=('')
    local current=${words[-1]} finished='' word
    # And it only replaces what is behind that
    [[ $COMP_WORDBREAKS == *:* && $current == *[:=]* ]] && finished=${current%"${current##*[:=]}"}
    while IFS=$'\t' read -r word _; do
        case $word in
            :files) _fvm_add_paths -f ;;
            :directories) _fvm_add_paths -d ;;
            "$current"*)
                [[ $word == *[:=/] ]] || word+=' '
                COMPREPLY+=("${word#"$finished"}")
                ;;
        esac
    done < <("$program" complete "${words[@]:1}" 2>/dev/null)
}

complete -o nospace -F _fvm fvm ultravm
