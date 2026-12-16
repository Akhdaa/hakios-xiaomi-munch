#!/bin/bash
# Based on xiongnemo/hakios-alioth 678f84d1 devices/redmi-k40/kit/build-kit.sh
# Build a kit from a committed revision. Logs are next to OUT_DIR.
set -euo pipefail
die() { echo "build-kit: $*" >&2; exit 1; }
if (( $# < 1 || $# > 2 )) || [[ -z $1 ]]; then
    echo "usage: build-kit.sh OUT_DIR [VERSION]" >&2
    exit 2
fi
out=$(realpath -m -- "$1")
# kit-from-ref can select a revision older than this script.
if [[ -z ${KIT_PREPARED_REF:-} ]]; then
    cd "$(dirname "$0")/../../.."
fi
commit=$(git rev-parse HEAD)
version=${2-$(git describe --tags --always HEAD)}
[[ $version =~ ^[A-Za-z0-9][A-Za-z0-9._+-]*$ ]] || die "invalid kit version"
[[ ${METAL:-1} == 1 ]] || die "kit assembly requires METAL=1"
export XNU_SRC="$PWD/xnu-src/xnu-8796.121.2" HAKIOS_VERSION_SUFFIX="-$version"
source ./xnu-env.sh
run() {
    local log="$out.$1.log"
    shift
    echo "build-kit: ${log##*/}"
    # Strip the home directory from compiler diagnostics before writing the log.
    "$@" 2>&1 | sed -uE 's@/home/[^/[:space:]]+@~@g' > "$log" || {
        tail -30 "$log" >&2
        die "${log##*/} failed"
    }
}
check_revision() {
    [[ $(git rev-parse HEAD) == "${KIT_PREPARED_REF:-$commit}" ]] && git diff --quiet HEAD -- ||
        die "tracked sources differ from the selected commit"
}

user_flags=(KIT_USB_TOOLS=1 HAKIOS_DEVICE=munch MUNCH_BT_AUDIO=1 GL=1 METAL=1 REST=1 GNSS=1
    WIFI_AUTOJOIN=1 WEATHER=1 MUNCH_COMMCENTER=1 MUNCH_DATA=1 MUNCH_SMS=1 MUNCH_VOICE=1 INCLUDE_WIFI_NETWORK=0)
if [[ -z ${KIT_PREPARED_REF:-} ]]; then
    [[ -x "$THEOS/toolchain/linux/iphone/bin/ld" && -d "$THEOS/sdks/iPhoneOS16.5.sdk/usr/include" ]] ||
        die "set THEOS to a Theos installation with its Linux linker and iPhoneOS16.5.sdk"
    command -v "${LDID:-ldid}" >/dev/null || die "install ldid or set LDID to the signing tool"
    check_revision
    if compgen -G 'fw-*' >/dev/null; then
        die "build the public kit in a checkout without phone firmware or settings"
    fi
fi
mkdir -p "$out"
run config make munch_defconfig DEVICE=munch
if [[ -z ${KIT_PREPARED_REF:-} ]]; then
    run sources make kernel-sources DEVICE=munch
    run deps bash xnu-deps/setup.sh
    # munch_whole_thread calls lx_start. Without this object the weak stub returns ENXIO.
    run wifi bash tools/mk-ath11k.sh
    [[ -s xnu-deps/build/ath11k/out/ath11k.o ]] || die "missing QCA6390 Wi-Fi driver object"
    run sysimage env KEEP=1 bash sysimage/fetch.sh
    user_flags+=(KIT_COMPILE_ONLY=1)
fi
run kernel make kernel DEVICE=munch
command -v ld64 >/dev/null || die "missing kernel linker ld64"
run seed bash tools/mk-mesa-metal.sh --seed-tool
run userland env -u JOBS -u PREBUILT "${user_flags[@]}" bash userland/build.sh
if [[ -z ${KIT_PREPARED_REF:-} ]]; then
    for file in libOSMesa.8.dylib libhakios.gl.dylib libhakios.metal.dylib libhakios.air.dylib; do
        [[ -s userland/obj/$file ]] || die "userland did not build $file"
    done
fi
check_revision
run package env KIT_OUT_DIR="$out" bash tools/make-kit.sh "$version" "$PWD"
[[ -s "$out/munch-kit-$version.zip" ]] || die "packager did not produce munch-kit-$version.zip"
echo "build-kit: $out/munch-kit-$version.zip"
