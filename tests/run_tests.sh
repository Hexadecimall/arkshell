#!/usr/bin/env bash
# tests/run_tests.sh — runs every tests/cases/*.ark through ./ark, diffs vs .expected
set -u
cd "$(dirname "$0")/.."

# Isolate tests from the developer's personal ~/.config/ark/ark.config and ARK_* env vars.
TEST_HOME=$(mktemp -d /tmp/ark_test_home.XXXXXX)
trap 'rm -rf "$TEST_HOME"' EXIT
export HOME="$TEST_HOME"
for v in $(env | awk -F= '/^ARK_/{print $1}'); do
    unset "$v"
done

fail=0
for ark_file in tests/cases/*.ark; do
    name=$(basename "$ark_file" .ark)
    expected="tests/cases/${name}.expected"
    actual=$(./ark < "$ark_file" 2>&1)
    want=$(cat "$expected")
    if [[ "$(uname -s)" != "Darwin" ]]; then
        want=${want//\/private\/tmp/\/tmp}
        want=${want//\/private\/etc/\/etc}
        if [[ "$name" == "42_completions_plugins_bridge_rpc" ]] && ! command -v zsh >/dev/null 2>&1; then
            want=${want//zenv:from_zsh/ark-bridge: \'zsh\' is not installed on \$PATH$'\n'zenv:}
        fi
    fi
    if [[ "$actual" == "$want" ]]; then
        echo "PASS: $name"
    else
        echo "FAIL: $name"
        echo "  expected: $want"
        echo "  actual:   $actual"
        fail=1
    fi
done

# Source-level check: the settings list that backs ark's "unrecognised setting"
# warning must match the settings the code actually reads.
bash tests/settings_coverage.sh || fail=1

# Source-level check: no builtin may hand-roll fork/exec to run a program (that
# is how `ls` bypassed scrollback capture) -- they must use runProgramForBuiltin.
bash tests/builtin_spawn_guard.sh || fail=1

exit $fail
