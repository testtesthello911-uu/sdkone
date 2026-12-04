#!/usr/bin/env bash
# build_host_jni.sh — host build for SoftStudio SDK One.
#
# Builds, from the host static libs (build_softstudio.sh HOST=1):
#   * libsdkone_jni.so — the host JNI lib (softstudio_jni.c + ss_watch.c
#     + the Medut binding sdkone_jni.c), for the JVM SmokeTest.
#   * softstudio_cli — the host CLI test tool (src/test/c/softstudio_cli.c),
#     used by the CI voice test (two instances against each other).
#   * the host unit tests in src/test/c/ (watch_test, rnnoise_test,
#     codec_test, apm_test, video_codec_test, conf_test, vad_test).
#     (call_test.c / video_test.c were deleted 2026-11-25 — BareSip-API
#     tests, superseded by the two-process CLI call/video test.)
#
# HW video is forced OFF on the host (SS_HW_VIDEO/SS_AV1/SS_H264 are
# ignored here): ss_hw_video.c needs the NDK mediandk headers, which do
# not exist on a host — its host proof is compile+marker on CI only
# (DESIGN.md rows 25/27/28).  The video files that DO build on the host
# (ss_video.c + the software VP8/VP9 modules) are already inside the
# host medut.a, so they are not compiled again here.
#
# Env: BUILD_DIR (default $SDK_DIR/build), SOFTSTUDIO_DEPS_DIR (default
# $BUILD_DIR/deps), JAVA_HOME (default: $JAVA_HOME, else ~/jdk-17.0.21.1+2,
# else /usr/lib/jvm/default-java).  The SS_* feature env vars (on/off,
# default on) are read the same way as build_softstudio.sh and mapped
# to -DSS_FEATURE_* for the JNI layer.
set -euo pipefail

SDK_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${BUILD_DIR:-${SDK_DIR}/build}"
DEPS_DIR="${SOFTSTUDIO_DEPS_DIR:-${BUILD_DIR}/deps}"
HOST_PREFIX="${DEPS_DIR}/host"
HOST_BUILD="${BUILD_DIR}/host"

JAVA_HOME="${JAVA_HOME:-${HOME}/jdk-17.0.21.1+2}"
if [[ ! -f "${JAVA_HOME}/include/jni.h" ]]; then
  JAVA_HOME="/usr/lib/jvm/default-java"
fi
[[ -f "${JAVA_HOME}/include/jni.h" ]] || { echo "jni.h not found (JAVA_HOME=${JAVA_HOME})" >&2; exit 1; }

# --- feature defines for the JNI layer ------------------------------------
# SS_* env var -> SS_FEATURE_* define (1/0).  HW video is forced off.
feat() { # feat SS_NAME FEATURE_NAME
  local v="${!1:-on}"
  case "${v}" in on) echo "-DSS_FEATURE_${2}=1" ;; off) echo "-DSS_FEATURE_${2}=0" ;; *) echo "build_host_jni.sh: $1 must be on/off, got '${v}'" >&2; exit 1 ;; esac
}
FEATS=(
  "$(feat SS_VIDEO VIDEO)" "$(feat SS_VIDEO_VP8 VP8)" "$(feat SS_VIDEO_VP9 VP9)"
  -DSS_FEATURE_HW_VIDEO=0 -DSS_FEATURE_AV1=0 -DSS_FEATURE_H264=0
  "$(feat SS_CONFERENCE CONFERENCE)" "$(feat SS_RNNOISE RNNOISE)"
  "$(feat SS_VAD VAD)" "$(feat SS_HANGUP_WATCH WATCHER)"
  "$(feat SS_ADDITIVE_VOICE ADDITIVE_VOICE)"
  "$(feat SS_G722 G722)" "$(feat SS_AMR AMR)" "$(feat SS_CODEC2 CODEC2)"
  "$(feat SS_CHAT CHAT)" "$(feat SS_HANDOVER HANDOVER)" "$(feat SS_WSS WSS)"
  "$(feat SS_SRV SRV)" "$(feat SS_PUSH PUSH)" "$(feat SS_TELECOM TELECOM)"
  "$(feat SS_TRANSFER TRANSFER)" "$(feat SS_ADAPTIVE_OPUS ADAPTIVE_OPUS)"
  "$(feat SS_ICE ICE)" "$(feat SS_ICE_RESTART ICE_RESTART)"
  "$(feat SS_TURN TURN)" "$(feat SS_JITTER_BUFFER JITTER_BUFFER)"
  "$(feat SS_RTCP_FEEDBACK RTCP_FEEDBACK)" "$(feat SS_RTP_TIMEOUT RTP_TIMEOUT)"
  "$(feat SS_TRANSCODE TRANSCODE)" "$(feat SS_PRESENCE PRESENCE)"
)

# --- SOFTSTUDIO_* defines for the unit tests -----------------------------
# The tests that drive the ss_* internals (vad_test, conf_test, the
# video_test rewrite) need the same -DSOFTSTUDIO_* defines the medut.a
# was built with.  Both scripts read the same SS_* env vars, so the
# defines stay consistent with the host medut.a (which build_host_jni.sh
# builds itself when it is missing).
# Pipeline-25 rule: the host test tools guard feature code with #ifdef
# (not #if) — the same rule the Android CMakeLists already documents.
# An OFF feature's define must be ABSENT, not =0: #ifdef is true for a
# macro defined to 0, so -DSOFTSTUDIO_VIDEO=0 compiled video_thread
# into softstudio_cli while the video-OFF host engine (built correctly
# by medut CMake, which only defines the macro when ON) provides no
# mdt_video_* symbols — ld: undefined reference (pipeline 25, job 575).
# OFF therefore emits NOTHING here; ON emits =1 (unchanged).
ssdef() { # ssdef SS_NAME
  local v="${!1:-on}"
  case "${v}" in on) echo "-DSOFTSTUDIO_${1#SS_}=1" ;; off) echo "" ;; *) echo "build_host_jni.sh: $1 must be on/off, got '${v}'" >&2; exit 1 ;; esac
}
SSDEFS=()
for _o in VIDEO VIDEO_VP8 VIDEO_VP9 CONFERENCE RNNOISE VAD ICE_RESTART \
          RTCP_FEEDBACK CHAT TRANSCODE G722 AMR CODEC2 HANGUP_WATCH \
          RTP_TIMEOUT JITTER_BUFFER TURN; do
  _d="$(ssdef "SS_${_o}")"
  if [[ -n "${_d}" ]]; then SSDEFS+=("${_d}"); fi
done
# HW video is forced off on the host (no NDK mediandk headers) — by
# ABSENCE, not =0 (same #ifdef rule as above: a =0 define would
# wrongly enable any #ifdef SOFTSTUDIO_HW_VIDEO / _AV1 / _H264 guard
# in a host test tool). The medut host engine forces them off in its
# own CMake too; the CLI and unit tests never see these defines.

# --- ensure the host medut.a + host deps ----------------------------------
if [[ ! -f "${HOST_BUILD}/lib/libmedut.a" ]]; then
  echo "==> host medut.a missing — building (build_softstudio.sh HOST=1)"
  HOST=1 bash "${SDK_DIR}/build_softstudio.sh"
fi
[[ -f "${HOST_BUILD}/lib/libmedut.a" ]] || { echo "host libmedut.a still missing" >&2; exit 1; }

# The host deps prefix must have the SoftStudio dep .a files.
# libvad.a is NOT in this list: build_deps.sh builds it only when
# SOFTSTUDIO_VAD=on, so demanding it in a VAD-off build sent this
# script into a pointless deps rebuild and then killed the CLI link
# (STATIC_LIBS below carried the path unconditionally — CI run
# 47410644495: "ld: cannot find .../libvad.a", the CLI never built,
# and the APM proof then failed on the missing binary).
for _lib in libspandsp.a librnnoise.a libvpx.a \
            libwebrtc-audio-processing-1.a libcodec2.a \
            libopencore-amrnb.a libopencore-amrwb.a libvo-amrwbenc.a; do
  if [[ ! -f "${HOST_PREFIX}/lib/${_lib}" ]]; then
    echo "==> host dep ${_lib} missing — building host deps (build_deps.sh HOST=1)"
    HOST=1 SOFTSTUDIO_DEPS_DIR="${DEPS_DIR}" bash "${SDK_DIR}/build_deps.sh"
    break
  fi
done
if [[ "${SOFTSTUDIO_VAD:-on}" == "on" && ! -f "${HOST_PREFIX}/lib/libvad.a" ]]; then
  echo "==> host dep libvad.a missing — building host deps (build_deps.sh HOST=1)"
  HOST=1 SOFTSTUDIO_DEPS_DIR="${DEPS_DIR}" bash "${SDK_DIR}/build_deps.sh"
fi

# --- link line (shared by the CLI, the JNI lib and the unit tests) --------
# The static libs have circular references (medut.a <-> the dep libs),
# so they are wrapped in --start-group/--end-group.  The abseil libs are
# globbed (Meson installs several libabsl_*.a files).
ABSL_LIBS=("${HOST_PREFIX}"/lib/libabsl_*.a)
STATIC_LIBS=(
  "${HOST_BUILD}/lib/libmedut.a"
  "${HOST_PREFIX}/lib/libspandsp.a" "${HOST_PREFIX}/lib/libtiff.a"
  "${HOST_PREFIX}/lib/libjpeg.a" "${HOST_PREFIX}/lib/libz.a"
  "${HOST_PREFIX}/lib/libopencore-amrnb.a" "${HOST_PREFIX}/lib/libopencore-amrwb.a"
  "${HOST_PREFIX}/lib/libvo-amrwbenc.a"
  "${HOST_PREFIX}/lib/libcodec2.a" "${HOST_PREFIX}/lib/librnnoise.a"
  "${HOST_PREFIX}/lib/libvpx.a"
  "${HOST_PREFIX}/lib/libwebrtc-audio-processing-1.a" "${ABSL_LIBS[@]}"
)
# libvad.a joins the link line only when it exists (VAD-on builds).
# With VAD off, ss_vad.c is an empty TU and nothing references the
# WebRTC VAD symbols, so the link is complete without it.
[[ -f "${HOST_PREFIX}/lib/libvad.a" ]] && STATIC_LIBS+=("${HOST_PREFIX}/lib/libvad.a")
INCLUDES=(
  "-I${HOST_BUILD}/include" "-I${HOST_BUILD}/include/re"
  "-I${BUILD_DIR}/medut-host/sysroot/include"   # opus headers: the dist's
  # opus/ dir is empty — Medut installs the third-party opus headers
  # into the build sysroot, not the dist.
  "-I${HOST_PREFIX}/include" "-I${HOST_PREFIX}/include/opus"
  "-I${HOST_PREFIX}/include/opencore-amrnb"
  "-I${HOST_PREFIX}/include/opencore-amrwb"
  "-I${HOST_PREFIX}/include/vo-amrwbenc"
  "-I${SDK_DIR}/medut/include" "-I${SDK_DIR}/medut/src"
  "-I${SDK_DIR}/src/main/cpp"   # ss_watch.h / softstudio_jni.h (watch_test, JNI)
)
CC="${CC:-gcc}"
# -g: the host binaries are test artifacts only (never shipped) — the
# debug info lets gdb on CI name the exact crash site (file:line) in
# the CLI and the engine. The AAR build is unaffected (its flags live
# in the NDK CMakeLists, not here).
CFLAGS="-O2 -g -fPIC -Wall -std=c11 ${INCLUDES[*]}"
SYSLIBS="-lssl -lcrypto -lm -ldl -lpthread -lstdc++"
# PulseAudio: medut's host build includes the pulse backend whenever
# the headers happen to be found on the build machine (CMake
# find_path) — an environment-dependent coin flip.  If the built
# libmedut.a references pa_* symbols, the host links must add -lpulse
# or every tool fails with undefined references (seen locally
# 2026-12-05 on a machine with libpulse-dev installed; CI runners
# without it never see this).
_medut_syms="$(mktemp)"
nm "${HOST_BUILD}/lib/libmedut.a" > "${_medut_syms}" 2>/dev/null || true
if grep -q " U pa_" "${_medut_syms}"; then
  SYSLIBS="${SYSLIBS} -lpulse"
  echo "==> libmedut.a uses PulseAudio — adding -lpulse to the host link line"
fi
rm -f "${_medut_syms}"
# -lstdc++: the APM library (libwebrtc-audio-processing-1.a) is C++ — the
# host link driver is gcc, so the C++ runtime must be added explicitly.
# (On Android the JNI CMakeLists links c++_shared for the same reason.)

mkdir -p "${HOST_BUILD}/bin" "${HOST_BUILD}/jni"

# --- host CLI -------------------------------------------------------------
echo "==> softstudio_cli"
# -rdynamic (attempt 11, C8 diagnostic): exports the CLI's + medut.a's
# symbols to the dynamic table so the SIGABRT handler's
# backtrace_symbols_fd() prints function names, not bare addresses.
# Host test artifact only — the AAR build (NDK CMakeLists) is untouched.
${CC} ${CFLAGS} "${SSDEFS[@]}" "${SDK_DIR}/src/test/c/softstudio_cli.c" \
  -rdynamic \
  -o "${HOST_BUILD}/bin/softstudio_cli" \
  -Wl,--start-group "${STATIC_LIBS[@]}" -Wl,--end-group ${SYSLIBS}

# --- host JNI lib ---------------------------------------------------------
# ONE .so, named libsdkone.so — that is what the Kotlin facade loads
# (System.loadLibrary("sdkone") in SoftStudio.kt / Native.kt).
echo "==> libsdkone.so"
${CC} ${CFLAGS} -I"${JAVA_HOME}/include" -I"${JAVA_HOME}/include/linux" \
  -I"${SDK_DIR}/src/main/cpp" \
  "${FEATS[@]}" \
  "${SDK_DIR}/src/main/cpp/softstudio_jni.c" \
  "${SDK_DIR}/src/main/cpp/ss_watch.c" \
  "${SDK_DIR}/medut/bindings/kotlin/medut/src/main/cpp/sdkone_jni.c" \
  -shared -o "${HOST_BUILD}/jni/libsdkone.so" \
  -Wl,--start-group "${STATIC_LIBS[@]}" -Wl,--end-group ${SYSLIBS}

# --- host unit tests ------------------------------------------------------
for _t in watch_test rnnoise_test runtime_control_test codec_test apm_test video_codec_test \
          conf_test vad_test mbuf_presz_test adapt_test transcode_test jbuf_wrap_test dns_pin_test latency_test offer_test; do
  _src="${SDK_DIR}/src/test/c/${_t}.c"
  [[ -f "${_src}" ]] || { echo "SKIP ${_t} (no ${_src})"; continue; }
  # Feature-off skips: conf_test drives ss_conf_filter and vad_test
  # drives ss_vad_* directly; with the feature off those symbols are
  # not declared/compiled at all, so the test cannot even build.
  # There is nothing to test in an OFF build (same precedent as the
  # workflow's VP9 step skipping video-off builds).  The workflow's
  # unit-test step skips the absent binaries the same way.
  if [[ "${_t}" == "conf_test" && "${SS_CONFERENCE:-on}" != "on" ]]; then
    echo "SKIP conf_test (SS_CONFERENCE=off — conference not in this build)"
    continue
  fi
  if [[ "${_t}" == "vad_test" && "${SS_VAD:-on}" != "on" ]]; then
    echo "SKIP vad_test (SS_VAD=off — VAD not in this build)"
    continue
  fi
  echo "==> ${_t}"
  # watch_test drives the watcher, whose implementation is
  # src/main/cpp/ss_watch.c (not in medut.a — it is a JNI-layer file).
  _extra=()
  if [[ "${_t}" = watch_test ]]; then
    _extra=("${SDK_DIR}/src/main/cpp/ss_watch.c")
  fi
  ${CC} ${CFLAGS} "${SSDEFS[@]}" "${_src}" "${_extra[@]}" \
    -o "${HOST_BUILD}/bin/${_t}" \
    -Wl,--start-group "${STATIC_LIBS[@]}" -Wl,--end-group ${SYSLIBS}
done

echo "==> build_host_jni.sh done (${HOST_BUILD}/bin, ${HOST_BUILD}/jni)"

# --- JVM SmokeTest --------------------------------------------------------
# Compiles the real Kotlin facade + binding (36 .kt files) + the Java
# camera helper (VideoCamera.java, jointly — Call.attachCamera takes
# it) + SmokeTest.kt with the Gradle distribution's embedded kotlinc,
# against android.jar + kotlin-stdlib, then runs it with libsdkone.so
# on the library path.
# If no kotlinc is found, SKIP with a clear message (the JNI lib is
# still verified by the symbol check + the CLI; the AAR's Gradle build
# compiles the same Kotlin against the same .so on CI).
{
KOTLINC_JAR="${KOTLINC_JAR:-}"
if [[ -z "${KOTLINC_JAR}" ]]; then
  for _d in "${HOME}"/gradle*/lib /opt/gradle*/lib "${GRADLE_HOME:-/nonexistent}/lib"; do
    _f=$(ls "${_d}"/kotlin-compiler-embeddable-*.jar 2>/dev/null | head -1)
    if [[ -n "${_f}" ]]; then KOTLINC_JAR="${_f}"; break; fi
  done
fi
STDLIB_JAR=""
if [[ -n "${KOTLINC_JAR}" ]]; then
  _dir=$(dirname "${KOTLINC_JAR}")
  STDLIB_JAR=$(ls "${_dir}"/kotlin-stdlib-*.jar 2>/dev/null | head -1)
  # The embeddable compiler needs trove4j (gnu.trove.THashMap) on its
  # own classpath — it ships in the same Gradle lib dir.
  TROVE_JAR=$(ls "${_dir}"/trove4j-*.jar 2>/dev/null | head -1)
  # ... and the JetBrains annotations jar (org.jetbrains.annotations.NotNull),
  # used by the code generator — same dir.
  ANNOTATIONS_JAR=$(ls "${_dir}"/annotations-*.jar 2>/dev/null | grep -v gradle-base | head -1)
fi
ANDROID_JAR=""
for _sdk in "${ANDROID_HOME:-}" "${ANDROID_SDK_ROOT:-}" "${HOME}/Android/sdk"; do
  if [[ -f "${_sdk}/platforms/android-34/android.jar" ]]; then
    ANDROID_JAR="${_sdk}/platforms/android-34/android.jar"; break
  fi
done
# The binding's telecom files import androidx.annotation.RequiresApi —
# the JVM jar is vendored at thirdparty/androidx/ (Google Maven,
# annotation-jvm 1.7.0, sha256 e36b8e4b8393a4adc74e3d4ab22ad5a36396f0cea2e40b5734eae14937dfd224).
# The plain annotation-*.jar from Google Maven is only KMP metadata
# (no classes) — the -jvm variant is the one with the classes.
ANDROIDX_JAR="${SDK_DIR}/thirdparty/androidx/annotation-jvm-1.7.0.jar"
if [[ -z "${KOTLINC_JAR}" || -z "${STDLIB_JAR}" || -z "${ANDROID_JAR}" ]]; then
  echo "SKIP SmokeTest (kotlinc, kotlin-stdlib or android.jar not found)"
else
  echo "==> SmokeTest (kotlinc ${KOTLINC_JAR})"
  # java: $JAVA_HOME first, then the local JDK 17, then PATH.
  JAVA_BIN="java"
  if [[ -n "${JAVA_HOME:-}" && -x "${JAVA_HOME}/bin/java" ]]; then
    JAVA_BIN="${JAVA_HOME}/bin/java"
  elif [[ -x "${HOME}/jdk-17.0.21.1+2/bin/java" ]]; then
    JAVA_BIN="${HOME}/jdk-17.0.21.1+2/bin/java"
  fi
  SMOKE_OUT="${HOST_BUILD}/smoke"
  rm -rf "${SMOKE_OUT}"
  mkdir -p "${SMOKE_OUT}"
  KT_SRCS=$(find "${SDK_DIR}/src/main/kotlin" \
    "${SDK_DIR}/medut/bindings/kotlin" -name "*.kt" 2>/dev/null)
  JAVA_SRCS=$(find "${SDK_DIR}/src/main/java" -name "*.java" 2>/dev/null)
  # shellcheck disable=SC2086
  "${JAVA_BIN}" -cp "${KOTLINC_JAR}:${STDLIB_JAR}:${TROVE_JAR:-}:${ANNOTATIONS_JAR:-}" \
    org.jetbrains.kotlin.cli.jvm.K2JVMCompiler \
    -cp "${STDLIB_JAR}:${ANDROID_JAR}:${ANDROIDX_JAR}" -d "${SMOKE_OUT}" \
    ${KT_SRCS} ${JAVA_SRCS} "${SDK_DIR}/src/test/kotlin/SmokeTest.kt" \
    || { echo "SmokeTest compile FAILED" >&2; exit 1; }
  "${JAVA_BIN}" -Djava.library.path="${HOST_BUILD}/jni" \
    -cp "${SMOKE_OUT}:${STDLIB_JAR}" SmokeTestKt \
    || { echo "SmokeTest FAILED" >&2; exit 1; }
  echo "==> SmokeTest PASSED"
fi
}
