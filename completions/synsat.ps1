# synsat(1) completion for PowerShell.
#
# PowerShell has no auto-discovered completion-file directory, so this
# script registers an argument completer when dot-sourced, e.g.:
#   . .\completions\synsat.ps1
# (add that line to $PROFILE to make it permanent).
#
# Flag list mechanically extracted from cdcl/synsat_options.hpp (kept in
# sync by tests/check_flag_parity.py):
# 93 flags (32 take a value, 61 are boolean), plus the --stats=json alias.
# The --file/--out-file spellings are arguments of the external satsuma
# tool, not synsat, and are deliberately absent. --check-proof is a
# boolean mode flag whose CNF and PROOF arguments are positional files.
# Value handling mirrors completions/synsat.bash and synsat.zsh: enum
# values are completed for --reduce/--restart/--initial-polarity/
# --strategy, files for the eight file-valued flags and for the
# positional DIMACS input, and nothing for numeric-valued flags.
if (Get-Command Register-ArgumentCompleter -ErrorAction SilentlyContinue) {
    Register-ArgumentCompleter -CommandName 'synsat' -ScriptBlock {
        param($wordToComplete, $commandAst, $cursorPosition)

        $flags = @(
            '--binary-factor', '--binary-factor-bound', '--binary-factor-gate',
            '--binary-implication-simplification', '--binary-strengthen',
            '--binary-strengthen-budget', '--binary-strengthen-glucose',
            '--binary-strengthen-lbd', '--binary-strengthen-size',
            '--blocking-literals', '--bump-reasons', '--certified',
            '--check-proof', '--clause-subsumption', '--cold-restart-interval',
            '--competitive', '--competitive-threads', '--conflicts',
            '--cube-depth', '--cube-inprocess', '--cube-lookahead',
            '--cube-lrup', '--cube-memory', '--cube-split-seconds', '--cubes',
            '--diagnose', '--dump-transformed-cnf', '--eliminate',
            '--eliminate-per-round', '--feature-transform', '--help',
            '--initial-phases', '--initial-polarity', '--inprocess',
            '--inprocess-anytime', '--inprocess-interval',
            '--iterative-symmetry', '--kissat', '--kissat-wrapper', '--lrup',
            '--lrup-binary', '--modes', '--modes-stable', '--modes-vmtf',
            '--modes-vsids', '--no-arena-order', '--no-binary-strengthen',
            '--no-blocking-literals', '--no-cube-root', '--no-cube-share',
            '--no-eliminate', '--no-model', '--no-modes', '--no-probe',
            '--no-progress', '--no-rephase-kissat', '--no-shrink',
            '--no-substitute', '--no-subsume', '--no-vivify',
            '--phase-timing', '--preprocess-race', '--print-config', '--probe', '--progress',
            '--proof', '--reduce', '--reduce-increment', '--reduce-interval',
            '--rephase-kissat', '--require-proof', '--restart', '--reuse-trail', '--router-shadow',
            '--satsuma', '--seed', '--sharing-portfolio', '--shrink',
            '--specialists', '--stall-inprocess', '--stats', '--stats-json',
            '--stats=json', '--strategy', '--substitute', '--subsume',
            '--symmetry', '--symmetry-limit', '--synthesis-branching',
            '--time-limit', '--version', '--vivify', '--vmtf', '--xor-gauss'
        )
        $fileFlags = @(
            '--proof', '--lrup', '--lrup-binary', '--initial-phases',
            '--dump-transformed-cnf', '--satsuma', '--kissat', '--cube-lrup'
        )
        $numericFlags = @(
            '--binary-factor-bound', '--binary-strengthen-budget',
            '--competitive-threads', '--binary-strengthen-lbd',
            '--binary-strengthen-size', '--cold-restart-interval',
            '--cube-depth', '--cube-lookahead', '--cube-memory',
            '--cube-split-seconds', '--cubes', '--eliminate-per-round',
            '--inprocess-interval', '--reduce-increment', '--reduce-interval',
            '--seed', '--symmetry-limit', '--time-limit',
            '--binary-factor-gate', '--conflicts'
        )
        $enumValues = @{
            '--reduce'           = @('cadical', 'lbd', 'size', 'scope', 'tiered-lbd', 'kissat')
            '--restart'          = @('geometric', 'luby', 'dynamic-lbd')
            '--initial-polarity' = @('positive', 'negative')
            '--strategy'         = @('auto', 'cdcl', 'competitive', 'cubes', 'symmetry', 'feature-transform', 'binary-factor', 'xor-gauss')
        }

        function Get-SynsatFileCompletion {
            param([string]$Prefix)
            $leaf = ''
            $typedDir = ''
            $dir = '.'
            if ($Prefix) {
                $sepIndex = [Math]::Max($Prefix.LastIndexOf('\'), $Prefix.LastIndexOf('/'))
                if ($sepIndex -ge 0) {
                    $typedDir = $Prefix.Substring(0, $sepIndex + 1)
                    $leaf = $Prefix.Substring($sepIndex + 1)
                    $dir = $typedDir
                } else {
                    $leaf = $Prefix
                }
            }
            Get-ChildItem -LiteralPath $dir -Force -ErrorAction SilentlyContinue |
                Sort-Object Name |
                Where-Object {
                    -not $leaf -or
                    $_.Name.StartsWith($leaf, [System.StringComparison]::OrdinalIgnoreCase)
                } |
                ForEach-Object {
                    $text = $typedDir + $_.Name
                    $listItem = $_.Name
                    if ($_.PSIsContainer) {
                        $text += [System.IO.Path]::DirectorySeparatorChar
                        $listItem += [System.IO.Path]::DirectorySeparatorChar
                    }
                    [System.Management.Automation.CompletionResult]::new(
                        $text, $listItem,
                        [System.Management.Automation.CompletionResultType]::ParameterValue,
                        $text)
                }
        }

        # The token before the word being completed, if any. Elements at
        # or after the cursor belong to the word itself (or later input).
        $prev = $null
        $beforeCursor = @()
        foreach ($element in $commandAst.CommandElements) {
            if ($element.Extent.StartOffset -ge $cursorPosition) { break }
            $beforeCursor += $element
        }
        if ($beforeCursor.Count -ge 1) {
            $prevIndex = $beforeCursor.Count - 1
            if ($wordToComplete) { $prevIndex -= 1 }
            if ($prevIndex -ge 1) {
                $prev = $beforeCursor[$prevIndex].Extent.Text
            }
        }

        # Completing a new flag (mirrors bash: flags win even when the
        # previous word takes a value, e.g. `--check-proof --...`).
        if ($wordToComplete -like '-*') {
            $flags |
                Where-Object {
                    $_.StartsWith($wordToComplete, [System.StringComparison]::OrdinalIgnoreCase)
                } |
                ForEach-Object {
                    [System.Management.Automation.CompletionResult]::new(
                        $_, $_,
                        [System.Management.Automation.CompletionResultType]::ParameterName,
                        $_)
                }
            return
        }

        if ($prev -and $enumValues.ContainsKey($prev)) {
            $enumValues[$prev] |
                Where-Object {
                    $_.StartsWith($wordToComplete, [System.StringComparison]::OrdinalIgnoreCase)
                } |
                ForEach-Object {
                    [System.Management.Automation.CompletionResult]::new(
                        $_, $_,
                        [System.Management.Automation.CompletionResultType]::ParameterValue,
                        $_)
                }
            return
        }

        if ($prev -and $numericFlags -contains $prev) {
            # Numeric value: nothing to complete. Echo the current word
            # (a space when it is empty) because PowerShell discards an
            # empty result and then falls back to file completion, which
            # would offer filenames as numeric values.
            $echo = ' '
            if ($wordToComplete) { $echo = $wordToComplete }
            [System.Management.Automation.CompletionResult]::new(
                $echo, $echo,
                [System.Management.Automation.CompletionResultType]::ParameterValue,
                $echo)
            return
        }

        # File-valued flag, or the positional DIMACS input file.
        Get-SynsatFileCompletion -Prefix $wordToComplete
    }
}
