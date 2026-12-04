#!/usr/bin/env bash
# verify_softstudio_aar.sh — standalone verifier for the SoftStudio SDK One AAR.
# Usage:
#   SOFTSTUDIO_AAR=<path to SoftStudioSdk-release.aar> \
#   SOFTSTUDIO_ABIS="arm64-v8a,armeabi-v7a" \
#   SOFTSTUDIO_VIDEO=on SOFTSTUDIO_VIDEO_VP8=on SOFTSTUDIO_VIDEO_VP9=on \
#   SOFTSTUDIO_HW_VIDEO=on SOFTSTUDIO_CONFERENCE=on \
#   SOFTSTUDIO_ADDITIVE_VOICE=on SOFTSTUDIO_RNNOISE=on SOFTSTUDIO_VAD=on \
#   SOFTSTUDIO_G722=on SOFTSTUDIO_AMR=on SOFTSTUDIO_CODEC2=on \
#   SOFTSTUDIO_HANGUP_WATCH=on \
#   ./verify_softstudio_aar.sh
# Every feature that is ON must have its marker symbol in the AAR;
# every feature that is OFF must NOT have it (negative check). A missing
# required marker or a present forbidden marker fails loudly.
# Exit 0 = VERIFY: PASS, non-zero = VERIFY: FAIL.
#
# Markers (all proven in the host libsdkone.so before CI attempt 1):
#   Core (always, Medut engine)  medut_init, medut_shutdown,
#     medut_call_invite/answer/hangup, medut_account_create,
#     medut_message_send (chat, core), medut_call_transfer,
#     opus_encoder_create + opus_decoder_create (Opus, always in),
#     dtls_connect (DTLS-SRTP) + srtp_init (SRTP, core).
#   v6.4 watcher  ss_watch_create + the setHangupWatch /
#     getHangupWatchConfig JNI (always compiled in; the option only
#     sets its default — the SmokeTest features() check proves it).
#   Additive voice (APM)  bsdk_apm_create (only when additive_voice
#     is on — patch #15: the APM is in the call path on mobile now,
#     TX chain "aec=webrtc").  NOTE: do NOT use WebRtcSpl_* as the
#     APM marker — libvad.a defines the same symbols, so they are
#     present whenever VAD is on even with the APM off.
#   RNNoise  rnnoise_create (only when rnnoise=on).
#   VAD  ss_vad_is_voiced (only when vad=on).
#   G.722  g722_encode_init (SpanDSP, only when g722=on).
#   AMR  Encoder_Interface_Encode (NB) + E_IF_encode (WB, vo-amrwbenc;
#     opencore-amr ships the WB decoder only) — only when amr=on.
#   Codec2  codec2_create (only when codec2=on).
#   Video  vpx_codec_encode + the video JNI (videoSetEnabled,
#     videoPushFrame, videoHasVideo, videoSetFrameListener) +
#     ss_video_set_enabled + mdt_video_push_frame (only when
#     video=on).  VP8/VP9 split per codec: vpx_codec_vp8_cx /
#     vpx_codec_vp9_cx follow the effective per-codec value (video
#     AND its own option).
#   HW video  ss_hw_video_register (only when hw_video=on — the HW
#     backend is compiled only on Android; the host build forces it
#     off, so there is no host marker to compare against).
#   Conference  ss_conf_create + the conferenceCreate JNI (only when
#     conference=on).
#   AV1 / H.264  hardware-only codecs — they have no separate symbols
#     (they register through the HW backend, ss_hw_video_register
#     above); the features() string + the HW probe prove them.
# The Medut-core features (audio, TLS, STUN, ICE, SRTP, handover,
# WSS, SRV, push, Telecom, pcap, transfer, adaptive Opus, presence)
# are always compiled into medut.a and gated at runtime by the
# facade/CLI config — there is nothing to forbid in the .so. The
# rtp_timeout default (60 s) and the adaptive jitter buffer are C
# statics / runtime config, not visible in the .so — the host
# watch_test + the CLI call test + features() prove them.
set -uo pipefail
: "${SOFTSTUDIO_AAR:?set SOFTSTUDIO_AAR}"
ABIS="${SOFTSTUDIO_ABIS:-arm64-v8a}"
FAILURES=0

# Effective per-codec values: a codec is on only when video itself is
# on AND its own option is on.
VIDEO_VP8=off
VIDEO_VP9=off
if [ "${SOFTSTUDIO_VIDEO:-on}" = on ] && [ "${SOFTSTUDIO_VIDEO_VP8:-on}" = on ]; then VIDEO_VP8=on; fi
if [ "${SOFTSTUDIO_VIDEO:-on}" = on ] && [ "${SOFTSTUDIO_VIDEO_VP9:-on}" = on ]; then VIDEO_VP9=on; fi

need() { # need <feature-env-value> <marker> <feature-name> <where>
	if [ "$1" = on ]; then
		if grep -q "$2" "$4"; then
			echo "PASS $3: marker $2 present"
		else
			echo "FAIL $3: marker $2 MISSING (feature is on)"
			FAILURES=$((FAILURES + 1))
		fi
	fi
}
forbid() { # forbid <feature-env-value> <marker> <feature-name> <where>
	if [ "$1" != on ]; then
		if grep -q "$2" "$4"; then
			echo "FAIL $3: marker $2 PRESENT but feature is off"
			FAILURES=$((FAILURES + 1))
		else
			echo "PASS $3: marker $2 absent (feature off)"
		fi
	fi
}

AAR="$SOFTSTUDIO_AAR"
[ -f "$AAR" ] || { echo "FAIL: AAR not found: $AAR"; exit 1; }
echo "Verifying $AAR (ABIs: $ABIS)"
echo "Selection: video=${SOFTSTUDIO_VIDEO:-on} video_vp8=$VIDEO_VP8 video_vp9=$VIDEO_VP9 hw_video=${SOFTSTUDIO_HW_VIDEO:-on} conference=${SOFTSTUDIO_CONFERENCE:-on} additive_voice=${SOFTSTUDIO_ADDITIVE_VOICE:-on} rnnoise=${SOFTSTUDIO_RNNOISE:-on} vad=${SOFTSTUDIO_VAD:-on} g722=${SOFTSTUDIO_G722:-on} amr=${SOFTSTUDIO_AMR:-on} codec2=${SOFTSTUDIO_CODEC2:-on} hangup_watch=${SOFTSTUDIO_HANGUP_WATCH:-on}"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
unzip -Z1 "$AAR" > "$WORK/aar-contents.txt"
unzip -q -o "$AAR" 'jni/*' -d "$WORK/so"
unzip -q -o "$AAR" classes.jar -d "$WORK/jar"
unzip -Z1 "$WORK/jar/classes.jar" > "$WORK/classes-contents.txt"

# --- AAR layout (per ABI) ---
for ABI in $(echo "$ABIS" | tr ',' ' '); do
	for so in libsdkone.so libc++_shared.so; do
		if grep -q "^jni/$ABI/$so" "$WORK/aar-contents.txt"; then
			echo "PASS $ABI: $so in AAR"
		else
			echo "FAIL $ABI: $so MISSING from AAR"; FAILURES=$((FAILURES + 1))
		fi
	done
done

# --- Java classes (always) ---
for cls in com/softstudio/sdkone/SoftStudio.class com/softstudio/sdkone/VideoCamera.class com/softstudio/sdkone/BuildConfig.class com/softstudio/sdkone/Features.class; do
	if grep -q "$cls" "$WORK/classes-contents.txt"; then
		echo "PASS class: $cls"
	else
		echo "FAIL class missing: $cls"; FAILURES=$((FAILURES + 1))
	fi
done

# --- native symbols, per ABI ---
for so in $(find "$WORK/so" -name 'libsdkone.so'); do
	ABI="$(basename "$(dirname "$so")")"
	echo "--- $ABI: $so ---"
	nm -D "$so" > "$WORK/symbols-$ABI.txt" 2>/dev/null || { echo "FAIL: nm -D failed on $so"; FAILURES=$((FAILURES + 1)); continue; }
	SYM="$WORK/symbols-$ABI.txt"
	# Always-on core (Medut engine)
	need on "medut_init" "Medut engine init" "$SYM"
	need on "medut_shutdown" "Medut engine shutdown" "$SYM"
	need on "medut_call_invite" "Call invite" "$SYM"
	need on "medut_call_answer" "Call answer" "$SYM"
	need on "medut_call_hangup" "Call hangup" "$SYM"
	need on "medut_account_create" "Account create" "$SYM"
	need on "medut_message_send" "Chat (SIP MESSAGE, core)" "$SYM"
	need on "medut_call_transfer" "Call transfer (core)" "$SYM"
	need on "opus_encoder_create" "Opus encoder" "$SYM"
	need on "opus_decoder_create" "Opus decoder" "$SYM"
	need on "dtls_connect" "DTLS-SRTP" "$SYM"
	need on "srtp_init" "SRTP" "$SYM"
	# v6.4 hangup watcher (always compiled in; the option only sets
	# its default — the SmokeTest features() check proves the default)
	need on "ss_watch_create" "Hangup watcher (ss_watch.c)" "$SYM"
	need on "Java_com_softstudio_sdkone_SoftStudio_setHangupWatch" "SoftStudio.setHangupWatch JNI" "$SYM"
	need on "Java_com_softstudio_sdkone_SoftStudio_getHangupWatchConfig" "SoftStudio.getHangupWatchConfig JNI" "$SYM"
	# Additive voice: the WebRTC APM (patch #15 — in the call path)
	need "${SOFTSTUDIO_ADDITIVE_VOICE:-on}" "bsdk_apm_create" "Additive voice (WebRTC APM)" "$SYM"
	forbid "${SOFTSTUDIO_ADDITIVE_VOICE:-on}" "bsdk_apm_create" "Additive voice (WebRTC APM)" "$SYM"
	# RNNoise
	need "${SOFTSTUDIO_RNNOISE:-on}" "rnnoise_create" "RNNoise (librnnoise)" "$SYM"
	forbid "${SOFTSTUDIO_RNNOISE:-on}" "rnnoise_create" "RNNoise (librnnoise)" "$SYM"
	# v14 (SoftDial v5.19): transcode, codec list/lock, DNS pinning,
	# audio driver (AAudio), limiter, JB initial depth
	need on "medut_transcode_create" "Transcode (ss_transcode.c)" "$SYM"
	need on "medut_transcode_g711_to_pcm48" "Transcode G.711->48k" "$SYM"
	need on "medut_transcode_pcm48_to_g711" "Transcode 48k->G.711" "$SYM"
	need on "medut_transcode_pcm8_to_pcm48" "Transcode PCM 8k->48k (C8)" "$SYM"
	need on "medut_transcode_pcm48_to_pcm8" "Transcode PCM 48k->8k (C8)" "$SYM"
	need on "medut_set_transcode" "Transcode on/off (C8)" "$SYM"
	need on "medut_set_ns_level" "NS level (H-S1-3/G10)" "$SYM"
	need on "medut_set_rnnoise_mode" "RNNoise mode (H-S1-1)" "$SYM"
	need on "medut_set_vad" "VAD on/off (S1-1)" "$SYM"
	need on "medut_set_rtp_port_range" "RTP port range (S1-2)" "$SYM"
	need on "Java_com_softstudio_sdkone_internal_Native_setTranscode" "Native.setTranscode JNI (C8)" "$SYM"
	need on "Java_com_softstudio_sdkone_internal_Native_setNsLevel" "Native.setNsLevel JNI (H-S1-3)" "$SYM"
	need on "Java_com_softstudio_sdkone_internal_Native_setRnnoiseMode" "Native.setRnnoiseMode JNI (H-S1-1)" "$SYM"
	need on "Java_com_softstudio_sdkone_internal_Native_setVad" "Native.setVad JNI (S1-1)" "$SYM"
	need on "Java_com_softstudio_sdkone_internal_Native_setRtpPortRange" "Native.setRtpPortRange JNI (S1-2)" "$SYM"
	need on "medut_call_set_codec_list" "Per-call codec list (C9)" "$SYM"
	need on "medut_set_codec_lock" "Global codec lock (C9)" "$SYM"
	need on "medut_dns_set_nameservers" "DNS nameserver pin (v14)" "$SYM"
	need on "medut_dns_get_nameservers" "DNS nameserver read (v14)" "$SYM"
	need on "medut_audio_set_driver" "Audio driver select (C2)" "$SYM"
	need on "medut_audio_get_driver" "Audio driver read (C2)" "$SYM"
	need on "medut_set_audio_latency_ms" "Audio latency set (G5)" "$SYM"
	need on "medut_get_audio_latency_ms" "Audio latency read (G5)" "$SYM"
	need on "Java_com_softstudio_sdkone_internal_Native_setAudioLatencyMs" "Native.setAudioLatencyMs JNI (G5)" "$SYM"
	need on "Java_com_softstudio_sdkone_internal_Native_getAudioLatencyMs" "Native.getAudioLatencyMs JNI (G5)" "$SYM"
	need on "ss_limiter_filter" "Soft limiter (C3)" "$SYM"
	need on "bsdk_aaudio_init" "AAudio driver (C2)" "$SYM"
	need on "medut_set_jitter_buffer_init_ms" "JB initial depth (B-05 A3)" "$SYM"
	need on "Java_com_softstudio_sdkone_internal_Native_setAudioDriver" "Native.setAudioDriver JNI" "$SYM"
	need on "Java_com_softstudio_sdkone_internal_Native_callSetCodecList" "Native.callSetCodecList JNI" "$SYM"
	need on "Java_com_softstudio_sdkone_internal_Native_setCodecLock" "Native.setCodecLock JNI" "$SYM"
	need on "Java_com_softstudio_sdkone_internal_Native_setDnsNameservers" "Native.setDnsNameservers JNI" "$SYM"
	need on "Java_com_softstudio_sdkone_internal_Native_transcodeCreate" "Native.transcodeCreate JNI" "$SYM"
	need on "Java_com_softstudio_sdkone_internal_Native_transcodeG711ToPcm48" "Native.transcodeG711ToPcm48 JNI" "$SYM"
	# VAD
	need "${SOFTSTUDIO_VAD:-on}" "ss_vad_is_voiced" "VAD (ss_vad)" "$SYM"
	forbid "${SOFTSTUDIO_VAD:-on}" "ss_vad_is_voiced" "VAD (ss_vad)" "$SYM"
	# G.722 (SpanDSP)
	need "${SOFTSTUDIO_G722:-on}" "g722_encode_init" "G.722 (SpanDSP)" "$SYM"
	forbid "${SOFTSTUDIO_G722:-on}" "g722_encode_init" "G.722 (SpanDSP)" "$SYM"
	# AMR-NB + AMR-WB encode
	need "${SOFTSTUDIO_AMR:-on}" "Encoder_Interface_Encode" "AMR-NB (opencore-amr)" "$SYM"
	need "${SOFTSTUDIO_AMR:-on}" "E_IF_encode" "AMR-WB encode (vo-amrwbenc)" "$SYM"
	forbid "${SOFTSTUDIO_AMR:-on}" "Encoder_Interface_Encode" "AMR-NB (opencore-amr)" "$SYM"
	forbid "${SOFTSTUDIO_AMR:-on}" "E_IF_encode" "AMR-WB encode (vo-amrwbenc)" "$SYM"
	# Codec2
	need "${SOFTSTUDIO_CODEC2:-on}" "codec2_create" "Codec2" "$SYM"
	forbid "${SOFTSTUDIO_CODEC2:-on}" "codec2_create" "Codec2" "$SYM"
	# Video calling: JNI API + video module + push path
	need "${SOFTSTUDIO_VIDEO:-on}" "Java_com_softstudio_sdkone_SoftStudio_videoSetEnabled" "SoftStudio.videoSetEnabled JNI" "$SYM"
	need "${SOFTSTUDIO_VIDEO:-on}" "Java_com_softstudio_sdkone_SoftStudio_videoPushFrame" "SoftStudio.videoPushFrame JNI" "$SYM"
	need "${SOFTSTUDIO_VIDEO:-on}" "Java_com_softstudio_sdkone_SoftStudio_videoHasVideo" "SoftStudio.videoHasVideo JNI" "$SYM"
	need "${SOFTSTUDIO_VIDEO:-on}" "Java_com_softstudio_sdkone_SoftStudio_videoSetFrameListener" "SoftStudio.videoSetFrameListener JNI" "$SYM"
	forbid "${SOFTSTUDIO_VIDEO:-on}" "Java_com_softstudio_sdkone_SoftStudio_videoSetEnabled" "SoftStudio.videoSetEnabled JNI" "$SYM"
	forbid "${SOFTSTUDIO_VIDEO:-on}" "Java_com_softstudio_sdkone_SoftStudio_videoPushFrame" "SoftStudio.videoPushFrame JNI" "$SYM"
	forbid "${SOFTSTUDIO_VIDEO:-on}" "Java_com_softstudio_sdkone_SoftStudio_videoHasVideo" "SoftStudio.videoHasVideo JNI" "$SYM"
	forbid "${SOFTSTUDIO_VIDEO:-on}" "Java_com_softstudio_sdkone_SoftStudio_videoSetFrameListener" "SoftStudio.videoSetFrameListener JNI" "$SYM"
	need "${SOFTSTUDIO_VIDEO:-on}" "ss_video_set_enabled" "Video module (ss_video.c)" "$SYM"
	need "${SOFTSTUDIO_VIDEO:-on}" "mdt_video_push_frame" "Video push path" "$SYM"
	forbid "${SOFTSTUDIO_VIDEO:-on}" "ss_video_set_enabled" "Video module (ss_video.c)" "$SYM"
	forbid "${SOFTSTUDIO_VIDEO:-on}" "mdt_video_push_frame" "Video push path" "$SYM"
	# Video codecs (per-codec)
	need "${SOFTSTUDIO_VIDEO:-on}" "vpx_codec_encode" "VP8/VP9 (libvpx)" "$SYM"
	need "$VIDEO_VP8" "vpx_codec_vp8_cx" "VP8 encoder (libvpx)" "$SYM"
	need "$VIDEO_VP9" "vpx_codec_vp9_cx" "VP9 encoder (libvpx)" "$SYM"
	forbid "$VIDEO_VP8" "vpx_codec_vp8_cx" "VP8 encoder (libvpx)" "$SYM"
	forbid "$VIDEO_VP9" "vpx_codec_vp9_cx" "VP9 encoder (libvpx)" "$SYM"
	# Hardware video (Android-only backend)
	need "${SOFTSTUDIO_HW_VIDEO:-on}" "ss_hw_video_register" "HW video backend (AMediaCodec)" "$SYM"
	forbid "${SOFTSTUDIO_HW_VIDEO:-on}" "ss_hw_video_register" "HW video backend (AMediaCodec)" "$SYM"
	need "${SOFTSTUDIO_HW_VIDEO:-on}" "Java_com_softstudio_sdkone_SoftStudio_hwVideoProbe" "SoftStudio.hwVideoProbe JNI" "$SYM"
	# Conference
	need "${SOFTSTUDIO_CONFERENCE:-on}" "ss_conf_create" "Conference (ss_conf)" "$SYM"
	need "${SOFTSTUDIO_CONFERENCE:-on}" "Java_com_softstudio_sdkone_SoftStudio_conferenceCreate" "SoftStudio.conferenceCreate JNI" "$SYM"
	need "${SOFTSTUDIO_CONFERENCE:-on}" "Java_com_softstudio_sdkone_internal_Native_conferenceCreate" "Native.conferenceCreate JNI (L1-A1)" "$SYM"
	need "${SOFTSTUDIO_CONFERENCE:-on}" "Java_com_softstudio_sdkone_internal_Native_conferenceDestroy" "Native.conferenceDestroy JNI (L1-A1)" "$SYM"
	need "${SOFTSTUDIO_CONFERENCE:-on}" "Java_com_softstudio_sdkone_internal_Native_conferenceAddCall" "Native.conferenceAddCall JNI (L1-A1)" "$SYM"
	need "${SOFTSTUDIO_CONFERENCE:-on}" "Java_com_softstudio_sdkone_internal_Native_conferenceRemoveCall" "Native.conferenceRemoveCall JNI (L1-A1)" "$SYM"
	need "${SOFTSTUDIO_CONFERENCE:-on}" "Java_com_softstudio_sdkone_internal_Native_conferenceMemberCount" "Native.conferenceMemberCount JNI (L1-A1)" "$SYM"
	forbid "${SOFTSTUDIO_CONFERENCE:-on}" "ss_conf_create" "Conference (ss_conf)" "$SYM"
	forbid "${SOFTSTUDIO_CONFERENCE:-on}" "Java_com_softstudio_sdkone_SoftStudio_conferenceCreate" "SoftStudio.conferenceCreate JNI" "$SYM"
	# NOTE: Native.conferenceCreate (the L1-A1 medut binding) is
	# deliberately NOT forbidden when conference is off.  It is the
	# live facade path (Conference.create() calls it directly, with
	# no feature pre-check), so it must stay present and fail closed
	# (medut_conference_create returns ENOTSUP -> SdkOneException) —
	# the host SmokeTest's conf.off_create_throws proves exactly
	# that.  Forbidding its presence here (as this script did until
	# run 47418729833) contradicts the facade contract; only the
	# legacy SoftStudio.* create native above is compiled out.
	# Version / features JNI (always)
	need on "Java_com_softstudio_sdkone_SoftStudio_version" "SoftStudio.version JNI" "$SYM"
	need on "Java_com_softstudio_sdkone_SoftStudio_features" "SoftStudio.features JNI" "$SYM"
done

# --- honest negative checks (nothing that must not be there) ---
if grep -q "libvpx\.so\|libspandsp\.so\|libwebrtc" "$WORK/aar-contents.txt"; then echo "FAIL: dep libs leaked into the AAR as separate .so files"; FAILURES=$((FAILURES + 1)); else echo "PASS: no separate dep .so files in the AAR"; fi
if grep -q "javax/sound" "$WORK/classes-contents.txt"; then echo "FAIL: javax.sound classes leaked into the AAR"; FAILURES=$((FAILURES + 1)); else echo "PASS: no javax.sound classes"; fi

# --- config defaults note (not verifiable from the .so) ---
echo "NOTE: rtp_timeout=60 s default, adaptive jitter buffer, AV1/H.264 (hardware-only, via ss_hw_video_register) and the Medut-core runtime gates are not visible in the .so. The host watch_test + CLI call test + SoftStudio.features() prove them. The hangup_watch default is likewise proven by the SmokeTest features() check."

if [ "$FAILURES" = 0 ]; then
	echo "VERIFY: PASS"
	exit 0
else
	echo "VERIFY: FAIL ($FAILURES failures)"
	exit 1
fi
