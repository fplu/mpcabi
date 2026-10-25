#!/usr/bin/env bash
# Runs the heap and multiprocess tests of the given userfaultfd presets again while vm.unprivileged_userfaultfd is 1,
# so the backend uses kernel-mode faults too. Only the sysctl needs root:
#   CI   sudo sysctl -w vm.unprivileged_userfaultfd=1, then this script
#   WSL  wsl -u root -- sysctl -w vm.unprivileged_userfaultfd=1, this script as the normal user, then set 0 again
set -euo pipefail
cd "$(dirname "$0")/../.."
if [ $# -eq 0 ] || [ "$(sysctl -n vm.unprivileged_userfaultfd)" != 1 ]; then
    echo "usage: set vm.unprivileged_userfaultfd to 1, then run $0 <preset>..." >&2
    exit 2
fi
for preset in "$@"; do
    ctest --preset "ci-$preset" -L 'heap|multiprocess'
done
echo "heap and multiprocess tests passed with vm.unprivileged_userfaultfd=1: $*"
