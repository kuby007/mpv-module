#!/usr/bin/env bash
# 构建 MPV JNI 桥 libmpv_jni.so（随按需模块分发，不进主包）。
# 用法: MPV_PREFIX=<模块prefix,含 include/mpv/client.h 与 lib/libmpv.so> \
#       ANDROID_NDK_HOME=<ndk> scripts/build_mpv_jni.sh [arm64-v8a|armeabi-v7a|all] [输出目录]
# GPL 未裁决前只作本地调试模块，不对外分发。
set -euo pipefail
ABI="${1:-all}"
OUT="${2:-out/mpv-jni}"
: "${MPV_PREFIX:?需要 MPV_PREFIX（模块 native prefix）}"
: "${ANDROID_NDK_HOME:?需要 ANDROID_NDK_HOME}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TOOLCHAIN="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin"
[ -d "$TOOLCHAIN" ] || TOOLCHAIN="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/darwin-x86_64/bin"
build_one() {
  local abi="$1" triple="$2"
  mkdir -p "$OUT/$abi"
  "$TOOLCHAIN/${triple}24-clang" -shared -fPIC -O2 \
    -I"$MPV_PREFIX/include" \
    "$ROOT/third_party/mpv-jni/mpv_jni.c" \
    -L"$MPV_PREFIX/lib" -lmpv -llog -ldl \
    -Wl,-soname,libmpv_jni.so \
    -o "$OUT/$abi/libmpv_jni.so"
  echo "built $OUT/$abi/libmpv_jni.so"
}
case "$ABI" in
  arm64-v8a) build_one arm64-v8a aarch64-linux-android ;;
  armeabi-v7a) build_one armeabi-v7a armv7a-linux-androideabi ;;
  all) build_one arm64-v8a aarch64-linux-android; build_one armeabi-v7a armv7a-linux-androideabi ;;
  *) echo "unknown abi: $ABI" >&2; exit 1 ;;
esac
