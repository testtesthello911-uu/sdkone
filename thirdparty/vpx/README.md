# libvpx (VP8/VP9) — vendored prebuilts for the BareSip video modules

The baresip `vp8` and `vp9` modules both link the same libvpx
(`FindVPX.cmake`, `VPX_HINTS`). These prebuilt static libraries are
copied from the Doubango upstream source tree
(`DoubangoTelecom/doubango` @ 7604ae67, `thirdparties/android/`), which
already ships them for both of our ABIs and already links them in the
Doubango AAR on NDK 26 — so reusing them here is proven, not a guess.

- `arm64-v8a/lib/libvpx.a` — 1,785,020 B
- `armeabi-v7a/lib/libvpx.a` — 1,330,280 B
- `include/vpx/*.h` — shared headers (vp8/vp8cx/vp8dx/vpx_codec/…;
  the VP9 interfaces are declared in vp8cx.h/vp8dx.h, which is all the
  baresip vp8/vp9 modules include).

Licence: libvpx is BSD-licensed. Version: the headers carry
VPX_CODEC_ABI_VERSION (2 + VPX_IMAGE_ABI_VERSION); the exact libvpx
release is not stamped in the prebuilt (2019-04-30 tree).

Layout matches the finder: `VPX_HINTS=<this dir>/<abi>` gives
`<abi>/include` + `<abi>/lib`. The `include/` here is shared; the
build script copies it into each per-ABI hint root (or passes
`-DVPX_HINTS` with the per-ABI dir and the headers staged under it —
see build_baresip.sh).
