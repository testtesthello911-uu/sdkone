# Android build note — SoftStudio SDK One

SoftStudio SDK One is a unified SIP + media stack in ONE AAR
(`SoftStudio-SDK.aar`): SIP signalling, RTP/RTCP media, Opus/G.711/
G.722/AMR/Codec2 audio, VP8/VP9 video (software) + VP8/VP9/H.264/AV1
(hardware via MediaCodec), audio conference, SIP MESSAGE chat,
additive voice (WebRTC APM + RNNoise + VAD), the v6.4 hangup watcher,
handover, WSS, SRV failover, push wake-up, system call UI, pcap/MOS
debugging and call transfer — all build-time selectable (see below).

- Build route: `build_deps.sh` (SpanDSP, opencore-amr, codec2, RNNoise,
  libvpx, WebRTC APM 1.3, VAD — per ABI) then `build_softstudio.sh`
  (the merged medut.a: core + libre + Opus + OpenSSL, per ABI) then
  `./gradlew -c settings-sdk.gradle :assembleRelease`.  The CircleCI
  config (`.circleci/config.yml`, workflow `build-softstudio-aar`)
  runs exactly these steps.
- The core sources live in `medut/` (the vendored engine) and the
  SoftStudio additions in `medut/src/media/ss_*.c`,
  `medut/src/audio/ss_*.c`, `medut/src/codec/ss_*.c` and
  `src/main/cpp/` (the JNI layer + the watcher).  `src/main/cpp/ref/`
  holds reference copies only — never compiled, never shipped.

## Selectable build (workflow parameters / Gradle properties)

- ABI: `-PsoftstudioAbis=arm64-v8a,armeabi-v7a` (or one of them;
  default arm64-v8a for a plain Android Studio build, both for the
  workflow).
- All features take `-Pss<Name>=on/off` (default on).  The full list
  is in `build.gradle` (video, videoVp8, videoVp9, hwVideo, av1,
  h264, conference, chat, additiveVoice, rnnoise, vad, hangupWatch,
  rtpTimeout, g722, amr, codec2, iceRestart, rtcpFeedback, transcode,
  jitterBuffer, turn).  The same names (SS_*) drive `build_deps.sh`
  and `build_softstudio.sh`.
- Audio-only build: `-PssChat=off -PssVideo=off` builds cleanly
  (video + chat compile to empty translation units; libvpx is not
  linked; the video/chat JNI natives are absent).
- The Medut-core features (audio, TLS, STUN, ICE, SRTP, handover,
  WSS, SRV, push, telecom, pcap, transfer, adaptive Opus, presence)
  are always in medut.a and are gated at runtime by the facade
  config — there is no build switch for them (see DESIGN.md §6).
- G.729 / iLBC are NOT in this SDK (no `ssG729` / `ssIlbc` input).
  Screen share, app lock and IPDial are not in this SDK either.

## Android Studio / Android IDE build

- Run `build_deps.sh` and `build_softstudio.sh` first with
  `ANDROID_NDK_ROOT` set (NDK 25.2.9519653 or newer, API 24) — they
  put the deps in `$SOFTSTUDIO_DEPS_DIR/<abi>` and the merged
  medut.a + headers in `$SOFTSTUDIO_BUILD_DIR/<abi>`.  Then open
  this folder in Android Studio (or
  `./gradlew -c settings-sdk.gradle :assembleRelease`).
- ABI filters: arm64-v8a + armeabi-v7a (selectable via
  `-PsoftstudioAbis`).  Prefab enabled.  `minSdk 24`,
  `compileSdk 34`, Java/Kotlin 17.
- The public API is Kotlin only: `com.softstudio.sdkone.SoftStudio`
  (the facade) + `com.softstudio.sdkone.SdkOne*` (the engine).  The
  native library is a single `libsdkone.so`.  The Medut headers are
  NOT packaged into the AAR.

## Voice features

- Opus (adaptive bitrate from RTCP loss/RTT), G.711, G.722, AMR-NB/WB,
  Codec2; WebRTC APM (AEC3 + NS) + SpanDSP PLC + Opus FEC/PLC;
  RNNoise; VAD + Opus DTX; adaptive jitter buffer; RTCP (GNACK +
  FIR/PLI for video); E-model MOS from RTCP; the v6.4 hangup watcher
  (20 s re-INVITE refresh, 9 s ack, 3.5 s silence probe) + 60 s
  rtp_timeout.  Voice numbers are measured in the CircleCI voice-test
  job (two CLI instances against each other on 127.0.0.1).

## Host build (for the tests, not the AAR)

- `build_host_jni.sh` builds the host `libmedut.a` + `libsdkone.so` + the CLI + the unit tests in `src/test/c/`
  + the JVM SmokeTest (`src/test/kotlin/SmokeTest.kt`).  Run it with
  `HOST=1` deps already built, or let it build them.  HW video is
  forced off on the host (no MediaCodec there) — its proof is
  compile + marker on CI, and the runtime proof is a phone test.
