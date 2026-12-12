#!/bin/bash
# tools/mk-appleid-deps.sh: apple-auth v0.1.3 (MIT) and mbedTLS v3.6.2 (Apache-2.0) for iOS 16.5 arm64, what userland/build.sh
# APPLEID=1 links munch_anisetted with, in xnu-deps/build/appleid (APPLEID_DEPS=). apple-auth gets nx789j-hakios-ios26's
# patches/apple-auth-store-v1-md.patch (tools/appleid/). Needs cmake and ninja on PATH.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
D=${APPLEID_DEPS:-$ROOT/xnu-deps/build/appleid}
SDK=${THEOS:-$HOME/theos}/sdks/iPhoneOS16.5.sdk
mkdir -p "$D"
cd "$D"
[ -d mbedtls ] || { git clone -q --depth 1 -b v3.6.2 https://github.com/Mbed-TLS/mbedtls; git -C mbedtls submodule update --init --depth 1 -q; }
if [ ! -d apple-auth ]; then
	git clone -q --depth 1 -b v0.1.3 https://github.com/apple-auth/apple-auth
	git -C apple-auth apply "$ROOT/tools/appleid/apple-auth-store-v1-md.patch"
fi
cat > ios.cmake <<CMAKE
set(CMAKE_SYSTEM_NAME iOS)
set(CMAKE_SYSTEM_PROCESSOR arm64)
set(CMAKE_OSX_ARCHITECTURES arm64)
set(CMAKE_OSX_SYSROOT $SDK)
set(CMAKE_OSX_DEPLOYMENT_TARGET 16.0)
set(CMAKE_C_COMPILER $ROOT/xnu-deps/host/bin/xnu-clang)
set(CMAKE_CXX_COMPILER $ROOT/xnu-deps/host/bin/xnu-clang++)
set(CMAKE_AR $(command -v llvm-ar) CACHE FILEPATH "")
set(CMAKE_RANLIB $(command -v llvm-ranlib) CACHE FILEPATH "")
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
CMAKE
P=$D/prefix
cmake -S mbedtls -B build-mbedtls -G Ninja -DCMAKE_TOOLCHAIN_FILE=$D/ios.cmake -DCMAKE_BUILD_TYPE=Release \
	-DENABLE_PROGRAMS=OFF -DENABLE_TESTING=OFF -DCMAKE_INSTALL_PREFIX=$P > /dev/null
ninja -C build-mbedtls install > /dev/null
cmake -S apple-auth -B build-apple-auth -G Ninja -DCMAKE_TOOLCHAIN_FILE=$D/ios.cmake -DCMAKE_BUILD_TYPE=Release \
	-DBUILD_SHARED_LIBS=OFF -DAPPLE_AUTH_WITH_CLIENT=OFF -DAPPLE_AUTH_WITH_TESTFLIGHT=OFF -DAPPLE_AUTH_WITH_CURL=OFF \
	-DAPPLE_AUTH_BUILD_EXAMPLES=OFF -DMbedTLS_INCLUDE_DIR=$P/include -DMbedTLS_CRYPTO_LIBRARY=$P/lib/libmbedcrypto.a \
	-DMbedTLS_X509_LIBRARY=$P/lib/libmbedx509.a -DMbedTLS_TLS_LIBRARY=$P/lib/libmbedtls.a -DCMAKE_INSTALL_PREFIX=$P > /dev/null
ninja -C build-apple-auth install > /dev/null
echo "mk-appleid-deps.sh: $P/lib/libapple_auth.a and mbedTLS"
