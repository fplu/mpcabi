#!/usr/bin/env bash
# Fails unless each test label of a configured build selects a test, and heap and c-abi select the negative tests.
set -euo pipefail
for label in os thread rpc transport heap c-abi example multiprocess shared python config docs; do
    tests=$(ctest --test-dir "$1" -N -L "^$label\$")
    if ! grep -q 'Total Tests: [1-9]' <<<"$tests"; then
        echo "no test has the label $label" >&2
        exit 1
    fi
    if [[ $label == heap || $label == c-abi ]] && ! grep -q mpcabi_negative_tests <<<"$tests"; then
        echo "mpcabi_negative_tests lacks the label $label" >&2
        exit 1
    fi
done
echo "every test label selects its tests"
