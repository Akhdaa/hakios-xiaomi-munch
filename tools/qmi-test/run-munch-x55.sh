#!/bin/sh
# Ported from printlndarling/hakios-thyme f5561db8bb58df6254cf0570761bdfd64f24319e.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
build=$(mktemp -d "${TMPDIR:-/tmp}/munch-x55-tests.XXXXXXXX")
trap 'rm -rf "$build"' EXIT
for test in uim wds_binding munch_alt_nas; do
    "${CC:-cc}" -std=c11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined \
        -fno-sanitize-recover=all -I"$root/tools/qmi-test/shim" -I"$root/drivers/modem" \
        -I"$root/xnu/files/bsd" -I"$root/xnu/files/bsd/dev" \
        "$root/tools/qmi-test/test_$test.c" -o "$build/$test"
    "$build/$test"
done
