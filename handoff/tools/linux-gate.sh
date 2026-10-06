#!/usr/bin/env bash
# Linux build and test gate, run inside WSL as a normal user.
#   linux-gate.sh <windows-path-of-tree-as-/mnt/c/...> <name> [compilers] [extra cmake args...]
# compilers: comma list of gcc,clang (default gcc). Builds Debug for both fault backends and runs ctest.
set -u
src_win="$1"; name="$2"; compilers="${3:-gcc}"; shift 3 || shift $#
extra=("$@")
work="$HOME/mpcabi-$name"
rm -rf "$work"
mkdir -p "$work"
cp -r "$src_win/." "$work/src"
rm -rf "$work/src/build" "$work/src/.git"
status=0
IFS=',' read -r -a list <<< "$compilers"
for cc in "${list[@]}"; do
  if [ "$cc" = clang ]; then export CC=clang CXX=clang++; else export CC=gcc CXX=g++; fi
  for be in userfaultfd signal; do
    b="$work/b-$cc-$be"
    if ! cmake -S "$work/src" -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Debug -DMPCABI_FORCE_GTEST_SHIM=ON \
        -DMPCABI_LINUX_FAULT_BACKEND="$be" "${extra[@]}" > "$b.cfg.log" 2>&1; then
      echo "CONFIGURE $cc $be FAILED"; tail -20 "$b.cfg.log"; status=1; continue
    fi
    if ! cmake --build "$b" > "$b.build.log" 2>&1; then
      echo "BUILD $cc $be FAILED"; grep -E "error|warning" "$b.build.log" | head -30; status=1; continue
    fi
    ctest --test-dir "$b" --output-on-failure --timeout 180 > "$b.ctest.log" 2>&1
    rc=$?
    echo "=== $cc $be: ctest exit $rc"
    grep -E "tests passed|\(Failed\)|\(Timeout\)|Not Run|Exception" "$b.ctest.log" | head -20
    [ $rc -ne 0 ] && status=1
  done
done
echo "LINUX GATE $([ $status -eq 0 ] && echo PASSED || echo FAILED)"
exit $status
