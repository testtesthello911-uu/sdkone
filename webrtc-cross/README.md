# Meson cross files: webrtc-audio-processing 1.3 -> Android

Upstream webrtc-audio-processing 1.3 ships NO cross-files/ dir (that
arrived in a later release), so these two files were written for this
project (proven 2026-11-23: both ABIs build cleanly, first try, no
source patches; see ~/workspace/baresip-work/webrtc-exp/README.md).

- `android-arm64-v8a.txt` — aarch64, NDK LLVM clang, API 24.
- `android-armeabi-v7a.txt` — armv7-a, `-mfpu=neon` so the project's
  NEON probe and NEON code paths enable.

`@NDK@` is replaced with `$ANDROID_NDK_ROOT` by build_deps.sh at
build time. API 24 = baresip minSdk 24. Only Meson option needed:
`-Dgnustl=disabled` (gnustl is obsolete on Android; the build uses
NDK libc++, consistent with the AAR's `libc++_shared`).

Abseil (20230125.1) is fetched automatically by Meson as a subproject
wrap on first setup (needs network). `meson install` does NOT install
the abseil static libs — build_deps.sh copies the 15 `libabsl_*.a`
files from the build dir into the per-ABI prefix lib/ so the tree is
self-contained for linking (the baresip webrtc_aec module only links
`libwebrtc-audio-processing-1.a`; the JNI link adds the absl libs).
