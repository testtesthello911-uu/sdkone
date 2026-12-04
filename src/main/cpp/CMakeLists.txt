cmake_minimum_required(VERSION 3.22.1)
project(sdkone C)

# SoftStudio SDK One — the JNI .so (libsdkone.so).
#
# Links the merged medut.a (built by build_softstudio.sh: medut_core +
# libre + Opus + OpenSSL in one archive) + the SoftStudio dep libs
# (built by build_deps.sh) into ONE shared library.  The Medut headers
# are NOT packaged into the AAR (the public API is Kotlin only).
#
# Inputs (Gradle passes -DSS_*=ON/OFF from the ss_* project properties;
# default ON — the full build the AAR ships):
#   $SOFTSTUDIO_DEPS_DIR/<abi>/ : include/ + lib/ (the build_deps.sh prefix)
#   $SOFTSTUDIO_BUILD_DIR/<abi>/: lib/libmedut.a + include/ (medut.a + headers)
# Local Android Studio build: run build_deps.sh + build_softstudio.sh
# first (see ANDROID.md), or the configure step fails with a clear message.
if(NOT DEFINED ENV{SOFTSTUDIO_DEPS_DIR})
    message(FATAL_ERROR "SOFTSTUDIO_DEPS_DIR is not set. Run build_deps.sh first (see ANDROID.md).")
endif()
if(NOT DEFINED ENV{SOFTSTUDIO_BUILD_DIR})
    message(FATAL_ERROR "SOFTSTUDIO_BUILD_DIR is not set. Run build_softstudio.sh first (see ANDROID.md).")
endif()

# Selectable features (the ss_* workflow inputs).  The Medut-core
# features (audio, TLS, STUN, ICE, SRTP, handover, WSS, SRV, push,
# telecom, pcap, transfer, adaptive Opus, presence) are always compiled
# into medut.a and are gated at runtime by the facade/CLI config —
# see DESIGN.md §6 — so they have no option here.  ss_g729 / ss_ilbc
# are not inputs: G.729 and iLBC are not in SoftStudio.
option(SS_VIDEO "VP8/VP9 video" ON)
option(SS_VIDEO_VP8 "VP8 video codec" ON)
option(SS_VIDEO_VP9 "VP9 video codec" ON)
option(SS_HW_VIDEO "Hardware video encode/decode (MediaCodec)" ON)
option(SS_AV1 "AV1 video codec (hardware)" ON)
option(SS_H264 "H.264 video codec (hardware)" ON)
option(SS_CONFERENCE "Audio conference (mixminus)" ON)
option(SS_CHAT "SIP MESSAGE chat" ON)
option(SS_ADDITIVE_VOICE "WebRTC APM (AEC3/NS) + SpanDSP PLC" ON)
option(SS_RNNOISE "RNNoise noise suppression" ON)
option(SS_VAD "Voice activity detection" ON)
option(SS_HANGUP_WATCH "Hangup watcher (v6.4)" ON)
option(SS_RTP_TIMEOUT "RTP timeout (60 s)" ON)
option(SS_G722 "G.722 codec (SpanDSP)" ON)
option(SS_AMR "AMR-NB/WB codec (opencore-amr + vo-amrwbenc)" ON)
option(SS_CODEC2 "Codec2 codec" ON)
option(SS_ICE_RESTART "ICE restart on handover" ON)
option(SS_RTCP_FEEDBACK "RTCP feedback (GNACK/FIR/PLI)" ON)
option(SS_TRANSCODE "G.711<->Opus transcoding (conference)" ON)
option(SS_JITTER_BUFFER "Adaptive jitter buffer" ON)
option(SS_TURN "TURN support" ON)
# Runtime-gated Medut-core features (accepted so a typo fails loudly
# in Gradle, but they do not change this link — see DESIGN.md §6).
option(SS_AUDIO "Audio (core, always in)" ON)
option(SS_TLS "TLS/WSS (core, always in)" ON)
option(SS_STUN "STUN (core, always in)" ON)
option(SS_ICE "ICE (core, always in)" ON)
option(SS_SRTP "DTLS-SRTP/SDES (core, always in)" ON)
option(SS_HANDOVER "Handover (core, always in)" ON)
option(SS_WSS "WSS transport (core, always in)" ON)
option(SS_SRV "SRV failover (core, always in)" ON)
option(SS_PUSH "Push wake-up (core, always in)" ON)
option(SS_TELECOM "System call UI (core, always in)" ON)
option(SS_PCAP "pcap/MOS debugging (core, always in)" ON)
option(SS_TRANSFER "Call transfer (core, always in)" ON)
option(SS_ADAPTIVE_OPUS "Adaptive Opus (core, always in)" ON)
option(SS_PRESENCE "Presence/BLF/MWI (core, always in)" ON)

# Video off implies every video codec off (build_softstudio.sh enforces
# the same; the CMake must be safe on its own).
if(NOT SS_VIDEO)
    set(SS_VIDEO_VP8 OFF)
    set(SS_VIDEO_VP9 OFF)
    set(SS_HW_VIDEO OFF)
    set(SS_AV1 OFF)
    set(SS_H264 OFF)
endif()

set(DEPS_DIR "$ENV{SOFTSTUDIO_DEPS_DIR}/${ANDROID_ABI}")
set(MEDUT_BUILD "$ENV{SOFTSTUDIO_BUILD_DIR}/${ANDROID_ABI}")

if(NOT EXISTS "${MEDUT_BUILD}/lib/libmedut.a")
    message(FATAL_ERROR "libmedut.a not found in ${MEDUT_BUILD}. Run build_softstudio.sh first.")
endif()
if(NOT EXISTS "${MEDUT_BUILD}/include/medut.h")
    message(FATAL_ERROR "medut.h not found in ${MEDUT_BUILD}/include. Run build_softstudio.sh first.")
endif()

# --- Static libraries -----------------------------------------------------
# The merged medut.a is linked --whole-archive (BareSip pattern): the
# JNI bridge calls medut_* directly, but the codec/filter registrations
# live in objects nothing else references — without whole-archive the
# linker would drop them.  The OFF build is still clean: the files for
# an off feature compile to empty translation units, so there is
# nothing to pull in.
add_library(medut STATIC IMPORTED)
set_target_properties(medut PROPERTIES IMPORTED_LOCATION ${MEDUT_BUILD}/lib/libmedut.a)

# Helper: one imported lib per dep .a, failing loudly when missing.
macro(ss_import_lib name)
    if(NOT EXISTS "${DEPS_DIR}/lib/lib${name}.a")
        message(FATAL_ERROR "lib${name}.a not found in ${DEPS_DIR}. Run build_deps.sh first.")
    endif()
    add_library(${name} STATIC IMPORTED)
    set_target_properties(${name} PROPERTIES IMPORTED_LOCATION ${DEPS_DIR}/lib/lib${name}.a)
endmacro()

# G.722 / additive voice: SpanDSP (+ libtiff + libjpeg, its fax code).
if(SS_G722 OR SS_ADDITIVE_VOICE)
    foreach(lib spandsp tiff jpeg)
        ss_import_lib(${lib})
    endforeach()
    set(SS_SPANDSP_LIBS spandsp tiff jpeg)
endif()
# AMR-NB/WB (opencore-amr + vo-amrwbenc for the WB encoder).
if(SS_AMR)
    foreach(lib opencore-amrnb opencore-amrwb vo-amrwbenc)
        ss_import_lib(${lib})
    endforeach()
    set(SS_AMR_LIBS opencore-amrnb opencore-amrwb vo-amrwbenc)
endif()
# Codec2.
if(SS_CODEC2)
    ss_import_lib(codec2)
    set(SS_CODEC2_LIBS codec2)
endif()
# RNNoise.
if(SS_RNNOISE)
    ss_import_lib(rnnoise)
    set(SS_RNNOISE_LIBS rnnoise)
endif()
# Video: libvpx (software VP8/VP9).
if(SS_VIDEO)
    ss_import_lib(vpx)
    set(SS_VIDEO_LIBS vpx)
endif()
# VAD: the WebRTC Vad C API (libvad.a, built by build_deps.sh).
if(SS_VAD)
    ss_import_lib(vad)
    set(SS_VAD_LIBS vad)
endif()
# WebRTC APM (additive voice): the processing lib + its abseil libs
# (Meson does not install absl; build_deps.sh copies the libabsl_*.a
# into the prefix — the BareSip pattern).
if(SS_ADDITIVE_VOICE)
    ss_import_lib(webrtc-audio-processing-1)
    set(SS_APM_LIBS webrtc-audio-processing-1)
    foreach(absl base container crc debugging flags hash log numeric profiling random status strings synchronization time types)
        ss_import_lib(absl_${absl})
        list(APPEND SS_APM_LIBS absl_${absl})
    endforeach()
endif()

# --- JNI bridge -----------------------------------------------------------
# Sources are listed EXPLICITLY (no glob — the ref/ dir holds BareSip
# reference files that must never be compiled or shipped).
add_library(sdkone SHARED
    softstudio_jni.c
    ss_watch.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../medut/bindings/kotlin/medut/src/main/cpp/sdkone_jni.c)

# Feature defines for the JNI layer (SS_FEATURE_*, 0/1) + the
# SOFTSTUDIO_* guards the JNI sources themselves use (video / HW
# video / VAD / hangup watcher default).
target_compile_definitions(sdkone PRIVATE
    SS_FEATURE_VIDEO=$<IF:$<BOOL:${SS_VIDEO}>,1,0>
    SS_FEATURE_VP8=$<IF:$<BOOL:${SS_VIDEO_VP8}>,1,0>
    SS_FEATURE_VP9=$<IF:$<BOOL:${SS_VIDEO_VP9}>,1,0>
    SS_FEATURE_HW_VIDEO=$<IF:$<BOOL:${SS_HW_VIDEO}>,1,0>
    SS_FEATURE_AV1=$<IF:$<BOOL:${SS_AV1}>,1,0>
    SS_FEATURE_H264=$<IF:$<BOOL:${SS_H264}>,1,0>
    SS_FEATURE_CONFERENCE=$<IF:$<BOOL:${SS_CONFERENCE}>,1,0>
    SS_FEATURE_CHAT=$<IF:$<BOOL:${SS_CHAT}>,1,0>
    SS_FEATURE_ADDITIVE_VOICE=$<IF:$<BOOL:${SS_ADDITIVE_VOICE}>,1,0>
    SS_FEATURE_RNNOISE=$<IF:$<BOOL:${SS_RNNOISE}>,1,0>
    SS_FEATURE_VAD=$<IF:$<BOOL:${SS_VAD}>,1,0>
    SS_FEATURE_WATCHER=$<IF:$<BOOL:${SS_HANGUP_WATCH}>,1,0>
    SS_FEATURE_RTP_TIMEOUT=$<IF:$<BOOL:${SS_RTP_TIMEOUT}>,1,0>
    SS_FEATURE_G722=$<IF:$<BOOL:${SS_G722}>,1,0>
    SS_FEATURE_AMR=$<IF:$<BOOL:${SS_AMR}>,1,0>
    SS_FEATURE_CODEC2=$<IF:$<BOOL:${SS_CODEC2}>,1,0>
    SS_FEATURE_ICE_RESTART=$<IF:$<BOOL:${SS_ICE_RESTART}>,1,0>
    SS_FEATURE_RTCP_FEEDBACK=$<IF:$<BOOL:${SS_RTCP_FEEDBACK}>,1,0>
    SS_FEATURE_TRANSCODE=$<IF:$<BOOL:${SS_TRANSCODE}>,1,0>
    SS_FEATURE_JITTER_BUFFER=$<IF:$<BOOL:${SS_JITTER_BUFFER}>,1,0>
    SS_FEATURE_TURN=$<IF:$<BOOL:${SS_TURN}>,1,0>
    SS_FEATURE_HANDOVER=$<IF:$<BOOL:${SS_HANDOVER}>,1,0>
    SS_FEATURE_WSS=$<IF:$<BOOL:${SS_WSS}>,1,0>
    SS_FEATURE_SRV=$<IF:$<BOOL:${SS_SRV}>,1,0>
    SS_FEATURE_PUSH=$<IF:$<BOOL:${SS_PUSH}>,1,0>
    SS_FEATURE_TELECOM=$<IF:$<BOOL:${SS_TELECOM}>,1,0>
    SS_FEATURE_TRANSFER=$<IF:$<BOOL:${SS_TRANSFER}>,1,0>
    SS_FEATURE_ADAPTIVE_OPUS=$<IF:$<BOOL:${SS_ADAPTIVE_OPUS}>,1,0>
    SS_FEATURE_ICE=$<IF:$<BOOL:${SS_ICE}>,1,0>
    SS_FEATURE_PRESENCE=$<IF:$<BOOL:${SS_PRESENCE}>,1,0>
    SOFTSTUDIO_HANGUP_WATCH=$<IF:$<BOOL:${SS_HANGUP_WATCH}>,1,0>)
# The JNI sources guard the video / HW-video / VAD / conference
# natives with #ifdef (not #if), so these defines must be ABSENT
# when the feature is off — passing =0 would wrongly enable them.
# (SOFTSTUDIO_HANGUP_WATCH above is used as a VALUE, so =0/1 is fine.)
if(SS_VIDEO)
    target_compile_definitions(sdkone PRIVATE SOFTSTUDIO_VIDEO=1)
endif()
if(SS_HW_VIDEO)
    target_compile_definitions(sdkone PRIVATE SOFTSTUDIO_HW_VIDEO=1)
endif()
if(SS_VAD)
    target_compile_definitions(sdkone PRIVATE SOFTSTUDIO_VAD=1)
endif()
if(SS_CONFERENCE)
    target_compile_definitions(sdkone PRIVATE SOFTSTUDIO_CONFERENCE=1)
endif()

# -Werror=implicit-function-declaration: a missing prototype makes the
# compiler assume `int` return, which TRUNCATES a 64-bit pointer to 32
# bits. Never let it go unnoticed.
target_compile_options(sdkone PRIVATE -Wall -Werror=implicit-function-declaration -Wno-error=incompatible-function-pointer-types)

set_target_properties(sdkone PROPERTIES
    C_STANDARD 11 C_STANDARD_REQUIRED ON)

target_include_directories(sdkone PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${MEDUT_BUILD}/include
    ${MEDUT_BUILD}/include/re
    ${DEPS_DIR}/include
    ${DEPS_DIR}/include/opus
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../medut/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../medut/src)

set(SS_SYSLIBS log android m z OpenSLES c++_shared)
if(SS_HW_VIDEO)
    # AMediaCodec (ss_hw_video.c) lives in medut.a; the NDK mediandk
    # lib is linked only when HW video is on.
    list(APPEND SS_SYSLIBS mediandk)
endif()

target_link_libraries(sdkone
    -Wl,--whole-archive medut -Wl,--no-whole-archive
    -Wl,--start-group ${SS_SPANDSP_LIBS} ${SS_AMR_LIBS} ${SS_CODEC2_LIBS} ${SS_RNNOISE_LIBS} ${SS_VIDEO_LIBS} ${SS_VAD_LIBS} ${SS_APM_LIBS} -Wl,--end-group
    ${SS_SYSLIBS})

# Android 15 devices with 16 KB pages
target_link_options(sdkone PRIVATE -Wl,-z,max-page-size=16384)
