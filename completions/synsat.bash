# synsat(1) completion for bash.
#
# Flag list mechanically extracted from cdcl/synsat_options.hpp (kept in
# sync by tests/check_flag_parity.py):
# 93 flags (32 take a value, 61 are boolean), plus the --stats=json alias.
# --file/--out-file are arguments of the external satsuma tool, not synsat,
# and are deliberately absent. --check-proof is a boolean mode flag whose
# CNF and PROOF arguments are positional files (`synsat --check-proof CNF
# PROOF`).
# PowerShell: dot-source completions/synsat.ps1 (Register-ArgumentCompleter).
_synsat() {
    local cur prev
    cur="${COMP_WORDS[COMP_CWORD]}"
    if [[ $COMP_CWORD -gt 0 ]]; then
        prev="${COMP_WORDS[COMP_CWORD-1]}"
    else
        prev=""
    fi
    local flags="--binary-factor --binary-factor-bound --binary-factor-gate --binary-implication-simplification --binary-strengthen --binary-strengthen-budget --binary-strengthen-glucose --binary-strengthen-lbd --binary-strengthen-size --blocking-literals --bump-reasons --certified --check-proof --clause-subsumption --cold-restart-interval --competitive --competitive-threads --conflicts --cube-depth --cube-inprocess --cube-lookahead --cube-lrup --cube-memory --cube-split-seconds --cubes --diagnose --dump-transformed-cnf --eliminate --eliminate-per-round --feature-transform --help --initial-phases --initial-polarity --inprocess --inprocess-anytime --inprocess-interval --iterative-symmetry --kissat --kissat-wrapper --lrup --lrup-binary --modes --modes-stable --modes-vmtf --modes-vsids --no-arena-order --no-binary-strengthen --no-blocking-literals --no-cube-root --no-cube-share --no-eliminate --no-model --no-modes --no-probe --no-progress --no-rephase-kissat --no-shrink --no-substitute --no-subsume --no-vivify --phase-timing --preprocess-race --print-config --probe --progress --proof --reduce --reduce-increment --reduce-interval --rephase-kissat --require-proof --restart --reuse-trail --router-shadow --satsuma --seed --sharing-portfolio --shrink --specialists --stall-inprocess --stats --stats-json --stats=json --strategy --substitute --subsume --symmetry --symmetry-limit --synthesis-branching --time-limit --version --vivify --vmtf --xor-gauss"
    # Value completion for the previous word (skipped when completing a new
    # flag, so e.g. `--check-proof --...` still offers flags).
    if [[ "$cur" != -* ]]; then
        case "$prev" in
            --reduce) COMPREPLY=( $(compgen -W "cadical lbd size scope tiered-lbd kissat" -- "$cur") ); return ;;
            --restart) COMPREPLY=( $(compgen -W "geometric luby dynamic-lbd" -- "$cur") ); return ;;
            --initial-polarity) COMPREPLY=( $(compgen -W "positive negative" -- "$cur") ); return ;;
            --strategy) COMPREPLY=( $(compgen -W "auto cdcl competitive cubes symmetry feature-transform binary-factor xor-gauss" -- "$cur") ); return ;;
            --proof|--lrup|--lrup-binary|--cube-lrup|--satsuma|--dump-transformed-cnf|--check-proof|--initial-phases|--kissat)
                COMPREPLY=( $(compgen -f -- "$cur") ); return ;;
            --binary-factor-bound|--binary-strengthen-budget|--competitive-threads|--binary-strengthen-lbd|--binary-strengthen-size|--cold-restart-interval|--cube-depth|--cube-lookahead|--cube-memory|--cube-split-seconds|--cubes|--eliminate-per-round|--inprocess-interval|--reduce-increment|--reduce-interval|--seed|--symmetry-limit|--time-limit|--binary-factor-gate|--conflicts)
                return ;;  # numeric value: nothing to complete
        esac
    fi
    if [[ "$cur" == -* ]]; then
        COMPREPLY=( $(compgen -W "$flags" -- "$cur") )
        return
    fi
    # Positional argument: the DIMACS input file.
    COMPREPLY=( $(compgen -f -- "$cur") )
}
complete -F _synsat synsat
