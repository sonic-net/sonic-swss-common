#!/usr/bin/env bash
# Run from a configured build tree after building common/libswsscommon.la.
set -euo pipefail
cd "$(dirname "$0")/.."
output=$(mktemp "${TMPDIR:-/tmp}/c-api-exception-leak.XXXXXXXX")
trap 'rm -f "$output"' EXIT
"${CXX:-g++}" -std=c++14 -g -O1 -fsanitize=address -fno-omit-frame-pointer \
    -I. $(pkg-config --cflags libnl-3.0) \
    tests/c_api_exception_leak_test.cpp -Lcommon/.libs \
    -Wl,--wrap=strdup -Wl,-rpath,"$PWD/common/.libs" -lswsscommon -o "$output"
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 LSAN_OPTIONS=exitcode=23 "$output"
