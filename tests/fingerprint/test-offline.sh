#!/usr/bin/env bash
# 指纹HAL的主机测试：用合成数据测试core与matcher，不访问设备，不使用真实的生物特征输入。
#   bash tests/fingerprint/test-offline.sh
set -euo pipefail
fp_dt=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
fp_src="$fp_dt/fingerprint"
fp_auth="$fp_dt/biometrics"
fp_tmp=$(mktemp -d "${TMPDIR:-/tmp}/gaokun3-fp-tests.XXXXXX")
trap 'rm -rf -- "$fp_tmp"' EXIT
if [ "$(uname -s)" = Darwin ]; then
    fp_crypto=${OPENSSL_PREFIX:-/opt/homebrew/opt/openssl@3}
    fp_inc="-I$fp_crypto/include"
    fp_lib="-L$fp_crypto/lib"
else
    fp_inc=$(pkg-config --cflags libcrypto)
    fp_lib=$(pkg-config --libs-only-L libcrypto)
fi
# Word splitting here is intentional for pkg-config compiler flags.
${CC:-clang} -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
    -c "$fp_src/gaokun3-matcher.c" -o "$fp_tmp/matcher.o"
${CXX:-clang++} -std=c++17 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
    $fp_inc -I"$fp_auth" "$fp_auth/Auth.cpp" "$fp_src/Core.cpp" "$fp_src/test_core.cpp" "$fp_tmp/matcher.o" \
    $fp_lib -lcrypto -o "$fp_tmp/core-test"
"$fp_tmp/core-test"
${CXX:-clang++} -std=c++17 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
    "$fp_src/test_matcher.cpp" "$fp_tmp/matcher.o" -o "$fp_tmp/matcher-test"
"$fp_tmp/matcher-test"
