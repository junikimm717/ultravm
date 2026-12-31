# SPDX-License-Identifier: GPL-2.0-only
# Tab completion for fvm and ultravm in fish. The programs themselves know what can come next.

function __fvm_complete
    set -l words (commandline -opc)
    set -l current (commandline -ct)
    set -l program (string replace -r '^~' $HOME -- $words[1])
    set -e words[1]
    for line in ($program complete $words "$current" 2>/dev/null)
        switch $line
            case ':files*'
                __fish_complete_path "$current"
            case ':directories*'
                __fish_complete_directories "$current" ''
            case '*'
                echo $line
        end
    end
end

complete -c fvm -f -a '(__fvm_complete)'
complete -c ultravm -f -a '(__fvm_complete)'
