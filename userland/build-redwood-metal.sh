#!/bin/bash
# Apps-only port of oosexgang/hakios-xnu-kernel components/metal.
set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")"
source ../xnu-env.sh
src=src/redwood-metal
mesa=../xnu-deps/build/mesa-metal/out
out=${1:-obj/redwood-metal}
mkdir -p "$out"

stamp=$(bash ../tools/mk-mesa-metal.sh --stamp)
if [ ! -s "$mesa/libhakios.air.dylib" ] ||
   [ "$(cat "$mesa/built-from" 2>/dev/null)" != "$stamp" ]; then
	bash ../tools/mk-mesa-metal.sh
fi
"${LLVM_AS:-llvm-as}" "$src/rw_null.ll" -o "$out/rw_null.bc"
python3 - "$out/rw_null.bc" "$out/rw_null_air.h" <<'PY'
from pathlib import Path
import sys

data = Path(sys.argv[1]).read_bytes()
rows = [", ".join(f"0x{value:02x}" for value in data[i:i + 16])
        for i in range(0, len(data), 16)]
Path(sys.argv[2]).write_text(
    "/* Generated from oosexgang/hakios-xnu-kernel components/metal rw_null.ll. */\n"
    "static const unsigned char rw_null_air[] = {\n\t"
    + ",\n\t".join(rows) + "\n};\n"
    + f"static const unsigned int rw_null_air_len = {len(data)};\n"
)
PY

cc=(xnu-clang -arch arm64 -isysroot "$THEOS/sdks/iPhoneOS16.5.sdk" -O1 -dynamiclib)
"${cc[@]}" -I "$out" -I ../tools/mesa/metal/air \
	-install_name /redwood/lib/libhakios.redwood-metal.dylib \
	-framework Foundation -framework IOKit -framework Metal -framework IOSurface -lobjc \
	-o "$out/libhakios.redwood-metal.dylib" "$src/metal_driver.m" "$src/drawable.m"
"${cc[@]}" -install_name /redwood/lib/libhakios.rw-app.dylib -lobjc \
	-o "$out/libhakios.rw-app.dylib" "$src/register.c"
if [ -n "${LDID:-}" ]; then
	signer=$LDID
elif command -v ldid >/dev/null; then
	signer=$(command -v ldid)
else
	signer=$THEOS/toolchain/linux/iphone/bin/ldid
fi
if [ ! -x "$(command -v "$signer")" ]; then
	echo "build-redwood-metal.sh: set LDID to an executable ldid for ad-hoc signing" >&2
	exit 1
fi
for dylib in libhakios.redwood-metal.dylib libhakios.rw-app.dylib; do
	"$signer" -S "$out/$dylib"
done
