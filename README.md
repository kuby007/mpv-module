# mpv-module

MPV 按需模块（Android），供实验室在线安装/更新。主包不内置 native；
未安装时前端保持原 app，安装后才出现 MPV 选核与设置。

## 下载

- arm64-v8a: https://github.com/kuby007/mpv-module/releases/latest/download/mpv-module-arm64-v8a.zip
- armeabi-v7a: https://github.com/kuby007/mpv-module/releases/latest/download/mpv-module-armeabi-v7a.zip

模块包含 module.json（apiVersion=1）、10 个 .so、sha256sums.txt。

## 源码提供（GPL）

本模块由下列开源组件按锁定 commit 自建，构建脚本与锁定清单在本仓：

- 框架 FongMi/mpv-android `99a60ad2141d5ace94453590903c2c6b9a0a2443`
- mpv (FongMi/mpv) `cca559b41ceb0bb7731cf6ef2e1f33276cd30c42` (0.41.0-940)
- FFmpeg (FongMi/FFmpeg) `177f090e0503b7e013922ca903bde14b1c375f18` (9.0.1-fongmi)
- libplacebo (FongMi/libplacebo) `b694a21bf2dc176c1e98b8a13c6421a0de5f3da5` (7.375)
- dav1d `54706fc6bc0cdecab7e9593974a4039cc038fca7` (1.5.4)
- libass `e8d515ae1b7021fa2c888daec730b7a90bd6f276`
- NDK r29 (29.0.14206865), API 24

完整锁定清单：`third_party/mpv-native-lock.json`
构建脚本：`scripts/build_mpv_native_module.sh`、`scripts/build_mpv_jni.sh`
自写 JNI 桥源码：`third_party/mpv-jni/mpv_jni.c`
FFmpeg 库等长改名 libav*→libmv*、libsw*→libmw*（SONAME/DT_NEEDED 同步）。
本轮未叠加额外 mpv 补丁。

各组件许可证以其上游仓库为准（mpv GPLv2+、FFmpeg GPLv3、
libplacebo LGPLv2.1+、dav1d BSD、libass ISC 等）。
