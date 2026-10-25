#!/usr/bin/env bash
# Runs the old-glibc preset as root in a rockylinux:8 container (glibc 2.28) with gcc-toolset-13. The heap tests need
# more than Docker's default 64 MiB of /dev/shm:
#   docker run --rm --shm-size=1g -v "$PWD:/src" -w /src rockylinux:8 bash scripts/ci/old-glibc.sh
# No -u: the gcc-toolset enable script reads unset variables.
set -eo pipefail
dnf -y -q install dnf-plugins-core
dnf config-manager --set-enabled powertools
dnf -y -q install cmake gcc-toolset-13-gcc-c++ ninja-build
# shellcheck source=/dev/null
source /opt/rh/gcc-toolset-13/enable
"$(dirname "$0")/../run-linux-full-tests.sh" old-glibc
