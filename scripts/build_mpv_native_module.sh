#!/usr/bin/env bash
# MPV native 自建：libmpv+FFmpeg 调试模块（主包不内置，GPL 未裁决不对外发布）
# 用法: scripts/build_mpv_native_module.sh [arm64-v8a|armeabi-v7a] [输出目录]
# 输入锁定见 third_party/mpv-native-lock.json；框架 FongMi/mpv-android 锁定 commit。
set -euo pipefail
ABI="${1:-arm64-v8a}"
OUT="${2:-out/mpv-module}"
case "$OUT" in /*) ;; *) OUT="$PWD/$OUT" ;; esac
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LOCK="$ROOT/third_party/mpv-native-lock.json"
WORK="${MPV_NATIVE_WORK:-$ROOT/build/mpv-native}"
case "$ABI" in
  arm64-v8a) ARCH=arm64; TRIPLE=aarch64-linux-android ;;
  armeabi-v7a) ARCH=armv7l; TRIPLE=armv7a-linux-androideabi ;;
  *) echo "unknown abi: $ABI" >&2; exit 1 ;;
esac
get() { python3 -c "import json,sys;d=json.load(open('$LOCK'));print(eval(sys.argv[1]))" "$1"; }
FW_REPO=$(get "d['framework']['repo']"); FW_COMMIT=$(get "d['framework']['commit']")
export IN_CI=1
export FFMPEG_GIT_COMMIT=$(get "d['ffmpeg']['commit']")
export LIBPLACEBO_GIT_COMMIT=$(get "d['libplacebo']['commit']")
export DAV1D_GIT_COMMIT=$(get "d['dav1d']['commit']")
export LIBASS_GIT_COMMIT=$(get "d['libass']['commit']")
MPV_COMMIT=$(get "d['mpv']['commit']")
mkdir -p "$WORK" "$OUT/$ABI"
FW="$WORK/mpv-android"
if [ ! -d "$FW/.git" ]; then
  git init -q "$FW"; git -C "$FW" remote add origin "$FW_REPO"
  git -C "$FW" fetch -q --depth=1 origin "$FW_COMMIT"
  git -C "$FW" checkout -q --detach FETCH_HEAD
fi
[ "$(git -C "$FW" rev-parse HEAD)" = "$FW_COMMIT" ] || { echo "framework commit mismatch" >&2; exit 1; }
cd "$FW/buildscripts"
./download.sh
# mpv 本体锁定 commit（download-deps 默认克隆默认分支，此处强制切锁定）
git -C deps/mpv fetch -q --depth=1 origin "$MPV_COMMIT"
git -C deps/mpv checkout -q --detach FETCH_HEAD
[ "$(git -C deps/mpv rev-parse HEAD)" = "$MPV_COMMIT" ] || { echo "mpv commit mismatch" >&2; exit 1; }
./buildall.sh --arch "$ARCH" mpv
PREFIX="$FW/buildscripts/prefix/$ARCH"
NDK="$FW/buildscripts/sdk/android-ndk-r29"
[ -f "$PREFIX/lib/libmpv.so" ] || { echo "libmpv.so missing in $PREFIX/lib" >&2; ls "$PREFIX/lib" >&2; exit 1; }
# 收集 + FFmpeg 等长改名（SONAME/DT_NEEDED 同步，av->mv sw->mw 长度不变）
python3 - "$PREFIX/lib" "$OUT/$ABI" "$LOCK" <<'PY'
import json, shutil, sys, pathlib
src, dst, lock = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), json.load(open(sys.argv[3]))
dst.mkdir(parents=True, exist_ok=True)
rename = lock["ffmpegRename"]
for old, new in list(rename.items()) + [("libmpv.so", "libmpv.so")]:
    data = (src / old).read_bytes()
    for o, n in rename.items():
        assert len(o) == len(n)
        data = data.replace(o.encode(), n.encode())
    (dst / new).write_bytes(data)
    print("staged", new, len(data))
PY
case "$ABI" in arm64-v8a) CXXDIR=aarch64-linux-android ;; *) CXXDIR=arm-linux-androideabi ;; esac
cp "$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/$CXXDIR/libc++_shared.so" "$OUT/$ABI/"
# JNI 桥（自写，随模块）
MPV_PREFIX="$PREFIX" ANDROID_NDK_HOME="$NDK" "$ROOT/scripts/build_mpv_jni.sh" "$ABI" "$WORK/jni"
cp "$WORK/jni/$ABI/libmpv_jni.so" "$OUT/$ABI/"
"$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip" --strip-unneeded "$OUT/$ABI"/*.so
# module.json + 校验和
python3 - "$OUT/$ABI" "$ABI" "$LOCK" <<'PY'
import hashlib, json, pathlib, sys
dst, abi, lock = pathlib.Path(sys.argv[1]), sys.argv[2], json.load(open(sys.argv[3]))
libs = lock["libraries"]
for lib in libs:
    p = dst / lib
    assert p.is_file() and p.stat().st_size > 0, f"missing {lib}"
manifest = {"apiVersion": lock["moduleApiVersion"], "abi": abi, "libraries": libs,
            "moduleVersion": lock["moduleVersion"], "mpvVersion": lock["mpv"]["version"],
            "mpvCommit": lock["mpv"]["commit"], "ffmpegCommit": lock["ffmpeg"]["commit"],
            "debugOnly": False, "note": "模块仓 Release 分发，GPL 源码提供随模块仓"}
(dst / "module.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2))
lines = []
for lib in libs + ["module.json"]:
    lines.append(f"{hashlib.sha256((dst/lib).read_bytes()).hexdigest()}  {lib}")
(dst / "sha256sums.txt").write_text("\n".join(lines) + "\n")
print("\n".join(lines))
PY
# ELF 依赖校验：不得残留未改名 FFmpeg 依赖
READELF="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf"
for so in "$OUT/$ABI"/*.so; do
  if "$READELF" -d "$so" | grep -E "NEEDED.*lib(av|sw)" ; then echo "unrenamed dep in $so" >&2; exit 1; fi
done
"$READELF" -d "$OUT/$ABI/libmpv.so" | grep NEEDED
(cd "$OUT" && zip -qr "mpv-module-$ABI.zip" "$ABI")
echo "module ready: $OUT/mpv-module-$ABI.zip"
ls -lh "$OUT/$ABI" "$OUT/mpv-module-$ABI.zip"
