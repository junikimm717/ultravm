#compdef fvm ultravm
# SPDX-License-Identifier: GPL-2.0-only
# Tab completion for fvm and ultravm in zsh. The programs themselves know what can come next.
# zsh finds this file as _fvm in a directory of $fpath. Otherwise: source it after compinit

_fvm() {
    local word description paths=
    local -a complete_words unfinished_words typed=("${(@Q)words[2,CURRENT-1]}" "${(Q)PREFIX}")
    while IFS=$'\t' read -r word description; do
        case $word in
            :files) paths=files ;;
            :directories) paths=directories ;;
            *[:=/]) unfinished_words+=("${word//:/\\:}:$description") ;;
            *) complete_words+=("${word//:/\\:}:$description") ;;
        esac
    done < <("${(Q)words[1]/#\~/$HOME}" complete "${typed[@]}" 2>/dev/null)
    local found=1
    _describe -V 'fvm' complete_words && found=0
    _describe -V 'fvm' unfinished_words -S '' && found=0
    [[ $paths == files ]] && _files && found=0
    [[ $paths == directories ]] && _files -/ && found=0
    return $found
}

if [[ $funcstack[1] == _fvm ]]; then
    _fvm "$@"
else
    compdef _fvm fvm ultravm
fi
