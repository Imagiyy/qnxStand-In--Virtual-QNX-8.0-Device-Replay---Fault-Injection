# SPDX-License-Identifier: MIT
# Bash completion for standin and standin_host

_standin_complete() {
    local cur prev words cword
    cur="${COMP_WORDS[COMP_CWORD]}"
    prev="${COMP_WORDS[COMP_CWORD-1]}"

    if [[ ${COMP_CWORD} -eq 1 ]]; then
        COMPREPLY=( $(compgen -W "record replay dump test --version --help" -- "${cur}") )
        return 0
    fi

    case "${COMP_WORDS[1]}" in
        record)
            COMPREPLY=( $(compgen -W "--target --mount --out --timeout-ms --crc --mode --uid --gid --verbose --version --help" -- "${cur}") )
            ;;
        replay)
            COMPREPLY=( $(compgen -W "--trace --mount --faults --check-faults --stats-out --eof --match --extra-opens --on-mismatch --mode --uid --gid --verbose --version --help" -- "${cur}") )
            ;;
        dump)
            COMPREPLY=( $(compgen -W "--trace --json --version --help" -- "${cur}") )
            ;;
        test)
            COMPREPLY=( $(compgen -W "--trace --faults --cmd --report --json --junit --standin-bin --mount --eof --match --extra-opens --on-mismatch --expect-substr --forbid-substr --expect-golden --golden-prefix --timeout-s --verbose --version --help" -- "${cur}") )
            ;;
    esac
    return 0
}

_standin_host_complete() {
    local cur
    cur="${COMP_WORDS[COMP_CWORD]}"
    if [[ ${COMP_CWORD} -eq 1 ]]; then
        COMPREPLY=( $(compgen -W "dump check-faults --version --help" -- "${cur}") )
        return 0
    fi
    case "${COMP_WORDS[1]}" in
        dump)
            COMPREPLY=( $(compgen -W "--trace --json --help" -- "${cur}") )
            ;;
        check-faults)
            COMPREPLY=( $(compgen -W "--trace --faults --help" -- "${cur}") )
            ;;
    esac
    return 0
}

complete -F _standin_complete standin
complete -F _standin_host_complete standin_host

