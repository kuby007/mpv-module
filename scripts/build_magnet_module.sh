#!/usr/bin/env bash
# 构建磁力模块双 ABI so 并打包 magnet-<version>.zip。
# 前置：Go >=1.23、Android NDK（ANDROID_NDK_HOME 或 ANDROID_NDK_ROOT）。
# 产物：dist/magnet-1.1.1.zip（plugin.json + NOTICE + LICENSE(MPL-2.0)
#       + lib/arm64-v8a/libmagnet.so + lib/armeabi-v7a/libmagnet.so）
set -euo pipefail
cd "$(dirname "$0")/.."
VERSION="${MAGNET_VERSION:-1.1.1}"
NDK="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}"
[ -n "$NDK" ] || { echo "ANDROID_NDK_HOME 未设" >&2; exit 1; }
TOOLCHAIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
API=24

build_abi() {
  local abi="$1" goarch="$2" cc="$3" goarm="${4:-}"
  echo "== $abi ($goarch) =="
  mkdir -p "dist/pkg/lib/$abi"
  ( cd magnet/src
    env GOOS=android GOARCH="$goarch" ${goarm:+GOARM="$goarm"} \
    CGO_ENABLED=1 CC="$TOOLCHAIN/$cc" CXX="$TOOLCHAIN/${cc%clang}clang++" \
    go build -buildmode=c-shared -trimpath \
      -ldflags="-s -w" \
      -o "../../dist/pkg/lib/$abi/libmagnet.so" . )
  rm -f "dist/pkg/lib/$abi/libmagnet.h"
}

rm -rf dist/pkg
mkdir -p dist/pkg
build_abi arm64-v8a   arm64 aarch64-linux-android${API}-clang
build_abi armeabi-v7a arm   armv7a-linux-androideabi${API}-clang 7

cp magnet/plugin.json magnet/NOTICE dist/pkg/
# MPL-2.0 全文随包（anacrolix/torrent 模块缓存 LICENSE）
( cd magnet/src && go mod download github.com/anacrolix/torrent )
LIC="$(cd magnet/src && go env GOMODCACHE)/github.com/anacrolix/torrent@v1.53.3/LICENSE"
cp "$LIC" dist/pkg/LICENSE

# 导出符号自检：dm_* 十函数必须齐（先捕获再 grep，避 grep -q 早退
# 致 nm SIGPIPE + pipefail 误判缺导出）
for abi in arm64-v8a armeabi-v7a; do
  symbols="$("$TOOLCHAIN/llvm-nm" -D "dist/pkg/lib/$abi/libmagnet.so")"
  for sym in dm_abi_version dm_version dm_init dm_parse dm_poll \
             dm_start dm_stats dm_stop dm_dispose dm_free; do
    grep -q " T $sym\$" <<<"$symbols" \
      || { echo "缺导出 $abi $sym" >&2; exit 1; }
  done
done

( cd dist/pkg && zip -qr "../magnet-$VERSION.zip" . )
sha256sum "dist/magnet-$VERSION.zip" | tee "dist/magnet-$VERSION.zip.sha256"
echo "OK dist/magnet-$VERSION.zip"
