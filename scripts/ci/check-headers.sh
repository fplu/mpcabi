#!/usr/bin/env bash
# Fails when a header under include/ uses thread_local, or calls min( or max( without parentheses around the name,
# which the min and max macros of <windows.h> break. Comments and string literals do not count.
set -euo pipefail
cd "$(dirname "$0")/../.."
# shellcheck disable=SC2016 # $0 belongs to the awk program
if ! find include -type f \( -name '*.h' -o -name '*.hpp' \) -print0 | sort -z | xargs -0 awk '
    FNR == 1 { comment = 0 }
    {
        code = ""
        n = length($0)
        for (i = 1; i <= n; i++) {
            c = substr($0, i, 1)
            pair = substr($0, i, 2)
            if (comment) {
                if (pair == "*/") { comment = 0; i++ }
            } else if (pair == "//") {
                break
            } else if (pair == "/*") {
                comment = 1; i++
            } else if (c == "\"" || c == "\047") {
                code = code " "
                for (i++; i <= n; i++) {
                    d = substr($0, i, 1)
                    if (d == "\\") { i++ } else if (d == c) { break }
                }
            } else {
                code = code c
            }
        }
        if (code ~ /(^|[^A-Za-z0-9_])(min|max)[ \t]*\(/ || code ~ /(^|[^A-Za-z0-9_])thread_local([^A-Za-z0-9_]|$)/) {
            print FILENAME ":" FNR ": " $0
            found = 1
        }
    }
    END { exit found }'; then
    echo "include/ needs (std::min)(...), (std::numeric_limits<T>::max)() and no thread_local" >&2
    exit 1
fi
echo "no header in include/ uses thread_local or an unparenthesized min or max"
