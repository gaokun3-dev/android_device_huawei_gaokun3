#!/usr/bin/env bash
# 指纹HAL Transport的主机测试：仅限Linux主机，设备调用全部用模拟实现替换，不访问硬件。
#   bash tests/fingerprint/test-transport.sh
set -euo pipefail
fp_dt=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
fp_tmp=$(mktemp -d)
trap 'rm -rf -- "$fp_tmp"' EXIT
mkdir -p "$fp_tmp/android-base"
cat > "$fp_tmp/android-base/logging.h" <<'HEADER'
#pragma once
#include <iostream>
#define LOG(x) std::cerr
#define PLOG(x) std::cerr
HEADER
${CXX:-g++} -std=c++17 -Wall -Wextra -Werror -pthread -I"$fp_tmp" -I"$fp_dt/biometrics" \
    "$fp_dt/fingerprint/test_transport.cpp" -o "$fp_tmp/test"
"$fp_tmp/test"
