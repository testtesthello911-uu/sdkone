#!/usr/bin/env bash
# build_softstudio.sh — build the merged medut.a for SoftStudio SDK One.
#
# Android (default): one medut.a per ABI (arm64-v8a + armeabi-v7a) via
# Medut's two-level CMake (top level fetches/builds re+opus+openssl, the
# inner medut_core_project compiles the core sources into medut_core.a,
# then everything is merged into a single medut.a in dist/<platform>/).
# Host (HOST=1): one medut.a for the host (the CI voice-test job and the
# local `make test`), using the system OpenSSL (no OpenSSL fetch).
#
# The 20 SOFTSTUDIO_* options come from SS_* env vars (on/off, default on):
#   SS_VIDEO SS_VIDEO_VP8 SS_VIDEO_VP9 SS_HW_VIDEO SS_AV1 SS_H264
#   SS_CONFERENCE SS_RNNOISE SS_VAD SS_ICE_RESTART SS_RTCP_FEEDBACK
#   SS_CHAT SS_TRANSCODE SS_G722 SS_AMR SS_CODEC2 SS_HANGUP_WATCH
#   SS_RTP_TIMEOUT SS_JITTER_BUFFER SS_TURN
# SS_ADDITIVE_VOICE (on/off, default on) -> MEDUT_WITH_WEBRTC_AEC.
# The other ss_* workflow inputs (ss_audio, ss_tls, ss_stun, ss_ice,
# ss_srtp, ss_handover, ss_wss, ss_srv, ss_push, ss_telecom, ss_pcap,
# ss_transfer, ss_adaptive_opus, ss_presence) are Medut-core features:
# they are always compiled in (Medut's core is not separable at build
# time) and are gated at runtime by the facade/CLI config instead — see
# DESIGN.md §6.  ss_g729 / ss_ilbc are NOT inputs: G.729 and iLBC are
# not in SoftStudio (Medut has Opus+G.711; the ported codecs are
# G.722/AMR/Codec2) — see DESIGN.md §6.
#
# Env: ANDROID_NDK_ROOT (Android), SOFTSTUDIO_DEPS_DIR (build_deps.sh
# output; default $SDK_DIR/build/deps), BUILD_DIR (default $SDK_DIR/build),
# SOFTSTUDIO_ABIS (default "arm64-v8a armeabi-v7a"), HOST (0/1).
#
# Fail-loudly: a missing .a/header, a missing expected symbol, or a
# failed fetch stops the build (no silent fallback to a stale artifact).
set -euo pipefail

SDK_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MEDUT_DIR="${SDK_DIR}/medut"
BUILD_DIR="${BUILD_DIR:-${SDK_DIR}/build}"
DEPS_DIR="${SOFTSTUDIO_DEPS_DIR:-${BUILD_DIR}/deps}"
HOST="${HOST:-0}"
ABIS="${SOFTSTUDIO_ABIS:-arm64-v8a armeabi-v7a}"

# --- option helpers -------------------------------------------------------
ss_opt() { # ss_opt NAME -> ON|OFF (from SS_NAME, default on)
  local v="${!1:-on}"
  case "${v}" in
    on)  echo ON ;;
    off) echo OFF ;;
    *) echo "build_softstudio.sh: SS_${1#SS_} must be on/off, got '${v}'" >&2; exit 1 ;;
  esac
}
# Validate the Medut-core (runtime-gated) inputs so a typo fails loudly
# instead of silently building the default.
for _core in SS_AUDIO SS_TLS SS_STUN SS_ICE SS_SRTP SS_HANDOVER SS_WSS SS_SRV \
             SS_PUSH SS_TELECOM SS_PCAP SS_TRANSFER SS_ADAPTIVE_OPUS SS_PRESENCE; do
  _v="${!_core:-on}"
  case "${_v}" in on|off) ;; *) echo "build_softstudio.sh: ${_core} must be on/off, got '${_v}'" >&2; exit 1 ;; esac
done

SS_OPTS=()
for _o in VIDEO VIDEO_VP8 VIDEO_VP9 HW_VIDEO AV1 H264 CONFERENCE RNNOISE VAD \
          ICE_RESTART RTCP_FEEDBACK CHAT TRANSCODE G722 AMR CODEC2 \
          HANGUP_WATCH RTP_TIMEOUT JITTER_BUFFER TURN; do
  SS_OPTS+=("-DSOFTSTUDIO_${_o}=$(ss_opt "SS_${_o}")")
done

ADDITIVE_VOICE="$(ss_opt SS_ADDITIVE_VOICE)"
if [[ "${ADDITIVE_VOICE}" == "ON" ]]; then
  APM_STATIC=ON
else
  APM_STATIC=OFF
fi

# --- third_party fetch ----------------------------------------------------
# Medut's fetch-third-party.sh clones re/opus/openssl from github.com.
# It works on CI; in this sandbox git to github.com may not work, so a
# codeload fallback (same pinned SHAs) is used when the fetch fails.
# The markers are checked first so a re-run never re-clones.
need_openssl_src=0
if [[ "${HOST}" == "0" ]]; then need_openssl_src=1; fi
if [[ "${HOST}" == "1" && ! -f /usr/include/openssl/ssl.h ]]; then need_openssl_src=1; fi

fetch_codeload() { # name sha marker
  local name="$1" sha="$2" marker="$3"
  local dir="${MEDUT_DIR}/third_party/${name}"
  local url="https://codeload.github.com/Ibrahimgamal99/${name}/tar.gz/${sha}"
  echo "==> ${name}: codeload fallback ${sha:0:12}"
  rm -rf "${dir}" "${dir}.tmp"
  mkdir -p "${dir}.tmp"
  curl -fsSL "${url}" -o "${dir}.tmp/${name}.tar.gz"
  tar -xzf "${dir}.tmp/${name}.tar.gz" -C "${dir}.tmp" --strip-components=1
  rm -rf "${dir}.tmp/${name}.tar.gz"
  mv "${dir}.tmp" "${dir}"
  [[ -f "${dir}/${marker}" ]] || { echo "codeload fallback for ${name}: marker ${marker} missing" >&2; exit 1; }
  touch "${dir}/.softstudio-codeload"
}

fetch_third_party() {
  local missing=0
  [[ -f "${MEDUT_DIR}/third_party/re/CMakeLists.txt" ]] || missing=1
  [[ -f "${MEDUT_DIR}/third_party/opus/CMakeLists.txt" ]] || missing=1
  if [[ "${need_openssl_src}" == "1" ]]; then
    [[ -f "${MEDUT_DIR}/third_party/openssl/Configure" ]] || missing=1
  fi
  [[ "${missing}" == "0" ]] && { echo "==> third_party: present"; return; }
  if [[ "${need_openssl_src}" == "1" ]]; then
    MEDUT_OPENSSL_SRC=1 bash "${MEDUT_DIR}/scripts/fetch-third-party.sh" || true
  else
    bash "${MEDUT_DIR}/scripts/fetch-third-party.sh" || true
  fi
  missing=0
  [[ -f "${MEDUT_DIR}/third_party/re/CMakeLists.txt" ]] || missing=1
  [[ -f "${MEDUT_DIR}/third_party/opus/CMakeLists.txt" ]] || missing=1
  if [[ "${need_openssl_src}" == "1" ]]; then
    [[ -f "${MEDUT_DIR}/third_party/openssl/Configure" ]] || missing=1
  fi
  [[ "${missing}" == "0" ]] && return
  # git fetch failed (or is blocked) — codeload fallback, same pins.
  [[ -f "${MEDUT_DIR}/third_party/re/CMakeLists.txt" ]] || \
    fetch_codeload re fd6c71be2a981f2e961c59c7f1b39b5cbd30494e CMakeLists.txt
  [[ -f "${MEDUT_DIR}/third_party/opus/CMakeLists.txt" ]] || \
    fetch_codeload opus 503d81b138d76621aae4b12786e90de48aa8db3a CMakeLists.txt
  if [[ "${need_openssl_src}" == "1" ]]; then
    [[ -f "${MEDUT_DIR}/third_party/openssl/Configure" ]] || \
      fetch_codeload openssl 8cf17aaeb4599f8af87fefd810b5b5fee90fe69e Configure
  fi
}

# --- deps (SoftStudio additions) ------------------------------------------
ensure_deps() { # ensure_deps <abi>
  local abi="$1"
  local prefix="${DEPS_DIR}/${abi}"
  # libvpx.a is only staged for Android when video is on
  # (build_deps.sh) — the host libvpx is always built (the host test
  # tools link it unconditionally). Demanding libvpx.a for a video-off
  # Android ABI would rebuild ALL deps on every OFF build (the
  # pipeline-23 lesson: the check must follow the same gate as the
  # build). Unset SS_VIDEO defaults to on (old behaviour).
  local vpx_ok=0
  [[ -f "${prefix}/lib/libvpx.a" ]] && vpx_ok=1
  [[ "${abi}" != "host" && "${SS_VIDEO:-on}" != "on" ]] && vpx_ok=1
  # Same gate-follows-build rule for libvad: build_deps.sh builds it
  # only when SOFTSTUDIO_VAD=on, so demanding it in a VAD-off build
  # forced a full deps rebuild on every engine run (and the rebuild
  # still produced no libvad.a).  Diagnosed 2026-12-05 with the
  # shipped defaults (vad=off).
  local vad_ok=0
  [[ -f "${prefix}/lib/libvad.a" ]] && vad_ok=1
  [[ "${SS_VAD:-on}" != "on" ]] && vad_ok=1
  if [[ -f "${prefix}/lib/libspandsp.a" && -f "${prefix}/lib/librnnoise.a" \
     && $vpx_ok -eq 1 && $vad_ok -eq 1 \
     && -f "${prefix}/lib/libwebrtc-audio-processing-1.a" ]]; then
    echo "==> deps ${abi}: present"
    return
  fi
  echo "==> deps ${abi}: building (build_deps.sh)"
  SOFTSTUDIO_DEPS_DIR="${DEPS_DIR}" SOFTSTUDIO_ABIS="${abi}" \
    bash "${SDK_DIR}/build_deps.sh"
}

# --- symbol check ---------------------------------------------------------
check_symbols() { # check_symbols <medut.a> <abi>
  local a="$1" abi="$2"
  local symfile
  symfile="$(mktemp)"
  # nm to a file first — never pipe nm into grep -q under pipefail (SIGPIPE).
  nm -g "${a}" > "${symfile}" 2>/dev/null || nm "${a}" > "${symfile}"
  local missing=0
  local syms=(medut_init medut_call_invite medut_call_hangup
              medut_conference_create medut_video_set_enabled
              medut_call_has_video medut_call_offer_has_video
              medut_set_opus_fec_min_pct)
  # Feature-gated symbols: ss_vad.c / ss_conf.c are not compiled into
  # medut.a when their feature is off (SOFTSTUDIO_VAD /
  # SOFTSTUDIO_CONFERENCE), so requiring them unconditionally fails
  # every VAD-off / conference-off build even though the engine is
  # correct — including the shipped SoftDial-scope defaults, which
  # have both off (diagnosed 2026-12-05: fresh host build with the
  # workflow default features died here on ss_vad_is_voiced +
  # ss_conf_create).  Require each only when its feature is on.
  if [[ "$(ss_opt SS_VAD)" == "ON" ]]; then
    syms+=(ss_vad_is_voiced)
  fi
  if [[ "$(ss_opt SS_CONFERENCE)" == "ON" ]]; then
    syms+=(ss_conf_create)
  fi
  for sym in "${syms[@]}"; do
    if ! grep -q " T ${sym}$\| T _${sym}$" "${symfile}"; then
      echo "MISSING symbol ${sym} in ${a} (${abi})" >&2
      missing=1
    fi
  done
  rm -f "${symfile}"
  [[ "${missing}" == "0" ]] || exit 1
  echo "==> symbols ${abi}: OK"
}

# --- build one target -----------------------------------------------------
build_target() { # build_target <abi-or-host> <cmake-args...>
  local target="$1"; shift
  local build="${BUILD_DIR}/medut-${target}"
  local dist="${BUILD_DIR}/dist"
  echo "==> medut ${target}"
  # Medut finds webrtc-audio-processing-1 via pkg-config — point it at
  # the dep prefix's pkgconfig dir (the .pc file is installed there by
  # the Meson build with --libdir=lib).
  export PKG_CONFIG_PATH="${DEPS_DIR}/${target}/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
  # Host only: RelWithDebInfo (-O2 + -g) so gdb on CI can name the
  # exact crash site (file:line) inside the engine. The Android/AAR
  # builds stay Release — the host medut.a is a test artifact, never
  # shipped.
  local btype=Release
  [[ "${target}" == "host" ]] && btype=RelWithDebInfo
  cmake -S "${MEDUT_DIR}" -B "${build}" \
    -DCMAKE_BUILD_TYPE=${btype} \
    -DMEDUT_MODULES_PROFILE=mobile \
    -DMEDUT_DIST_DIR="${dist}" \
    -DMEDUT_WITH_WEBRTC_AEC="${ADDITIVE_VOICE}" \
    -DSOFTSTUDIO_APM_STATIC="${APM_STATIC}" \
    -DVAD_PREFIX="${DEPS_DIR}/${target}" \
    -DSOFTSTUDIO_DEPS_PREFIX="${DEPS_DIR}/${target}" \
    "${SS_OPTS[@]}" \
    "$@"
  cmake --build "${build}" -- -j"$(nproc)"
  cmake --install "${build}"
}

# --- main -----------------------------------------------------------------
fetch_third_party

# Guard (attempt 14): the deps fetch must never be allowed to wipe the
# engine tree. Attempt 13 proved a mis-directed `checkout -f` in the
# fetch can replace the whole checkout with a dep's sources, and cmake
# then fails much later with a confusing "no CMakeLists.txt". Fail here,
# loudly, while the log still shows the fetch output.
[[ -f "${MEDUT_DIR}/CMakeLists.txt" ]] || {
  echo "FATAL: ${MEDUT_DIR}/CMakeLists.txt missing after fetch_third_party — the engine tree was lost" >&2
  exit 1
}

if [[ "${HOST}" == "1" ]]; then
  ensure_deps host
  # Host: system OpenSSL when present (no OpenSSL fetch/build).
  if [[ -f /usr/include/openssl/ssl.h ]]; then
    OPENSSL_ARG=(-DMEDUT_BUILD_OPENSSL=OFF)
  else
    OPENSSL_ARG=(-DMEDUT_BUILD_OPENSSL=ON)
  fi
  build_target host "${OPENSSL_ARG[@]}"
  # Stage: dist/linux/<arch>/medut.a + headers (MEDUT_PLATFORM_ID for a
  # Linux host is "linux/<CMAKE_SYSTEM_PROCESSOR>").
  host_platform="linux/$(uname -m)"
  mkdir -p "${BUILD_DIR}/host/lib" "${BUILD_DIR}/host/include"
  cp "${BUILD_DIR}/dist/${host_platform}/medut.a" "${BUILD_DIR}/host/lib/libmedut.a"
  cp -r "${BUILD_DIR}/dist/${host_platform}/include/"* "${BUILD_DIR}/host/include/"
  check_symbols "${BUILD_DIR}/host/lib/libmedut.a" host
  echo "==> host medut.a: ${BUILD_DIR}/host/lib/libmedut.a"
  exit 0
fi

# Android.
[[ -n "${ANDROID_NDK_ROOT:-}" ]] || { echo "ANDROID_NDK_ROOT is not set" >&2; exit 1; }
[[ -d "${ANDROID_NDK_ROOT}" ]] || { echo "ANDROID_NDK_ROOT=${ANDROID_NDK_ROOT} is not a directory" >&2; exit 1; }
for abi in ${ABIS}; do
  ensure_deps "${abi}"
  build_target "${abi}" \
    -DCMAKE_TOOLCHAIN_FILE="${ANDROID_NDK_ROOT}/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI="${abi}" \
    -DANDROID_PLATFORM=android-24 \
    -DANDROID_STL=c++_static \
    -DMEDUT_BUILD_OPENSSL=ON
  mkdir -p "${BUILD_DIR}/${abi}/lib" "${BUILD_DIR}/${abi}/include"
  cp "${BUILD_DIR}/dist/android/${abi}/medut.a" "${BUILD_DIR}/${abi}/lib/libmedut.a"
  cp -r "${BUILD_DIR}/dist/android/${abi}/include/"* "${BUILD_DIR}/${abi}/include/"
  check_symbols "${BUILD_DIR}/${abi}/lib/libmedut.a" "${abi}"
  echo "==> ${abi} medut.a: ${BUILD_DIR}/${abi}/lib/libmedut.a ($(stat -c%s "${BUILD_DIR}/${abi}/lib/libmedut.a") B)"
done
echo "==> build_softstudio.sh done"
