#!/usr/bin/env bash
# Builds the third-party libraries SoftStudio needs, as STATIC libraries.
# Medut's own deps (libre, Opus, OpenSSL) are NOT built here — they come
# from Medut's scripts/fetch-third-party.sh (Ibrahimgamal99 forks, pinned
# libre fd6c71be / Opus 503d81b1 / OpenSSL 8cf17aae).  This script builds
# only the SoftStudio additions:
#   SpanDSP 3.1.1  -> PLC + G.722 (ss_g722.c); autotools + libtiff 4.7.0
#                     + libjpeg-turbo 3.0.4 (spandsp 3.x REQUIRES both)
#                     + zlib 1.3.1 (libtiff's zlib support)
#   opencore-amr 0.1.6 -> AMR-NB enc/dec + AMR-WB dec (ss_amr.c; autotools)
#   vo-amrwbenc 0.1.3  -> AMR-WB enc (ss_amr.c needs enc_if.h; opencore-amr
#                     ships WB dec only — no WB encoder exists there)
#   codec2 1.2.0   -> Codec2 (ss_codec2.c; CMake)
#   webrtc-audio-processing 1.3 -> additive voice, APM (Meson cross-build,
#                     see webrtc-cross/README.md). The Meson install does
#                     NOT install the abseil static libs — they are copied
#                     into the prefix lib/ by the function below (the JNI
#                     link adds them explicitly).
#   RNNoise        -> xiph/rnnoise (ss_rnnoise.c; plain-C build).
#                     Vendored zip in thirdparty/rnnoise/
#                     (master 2024-03-22, commit 6cbfd53e, sha256 pinned
#                     below) — RNNoise has no release tags, so the zip is
#                     vendored like libvpx.
#   libvpx         -> vendored prebuilt (thirdparty/vpx/, both ABIs +
#                     include) — staged, not built (ss_vp8/ss_vp9).
#   libvad         -> WebRTC Vad C API, from the webrtc-audio-processing
#                     1.3 tarball (the 5 VAD C files + the generic
#                     signal_processing .c files, no C++ needed — the
#                     only .cc is dot_product_with_scale.cc, which the
#                     VAD does not use). Built as libvad.a, with
#                     webrtc_vad.h copied to $PREFIX/include.
#
# Modes:
#   Android (default): ANDROID_NDK_ROOT=... SOFTSTUDIO_DEPS_DIR=...
#     [SOFTSTUDIO_ABIS="armeabi-v7a arm64-v8a"] -> $SOFTSTUDIO_DEPS_DIR/<abi>/{include,lib}
#   Host: HOST=1 SOFTSTUDIO_DEPS_DIR=... -> $SOFTSTUDIO_DEPS_DIR/host/{include,lib}
#     (voice-test job: host tests + the softstudio_cli two-stack call test.)
#
# Selectable (on|off, default on — they feed the ss_* options):
#   SOFTSTUDIO_SPANDSP=on|off, SOFTSTUDIO_AMR=on|off,
#   SOFTSTUDIO_CODEC2=on|off, SOFTSTUDIO_VIDEO=on|off (libvpx stage),
#   SOFTSTUDIO_ADDITIVE_VOICE=on|off + SOFTSTUDIO_WEBRTC_AEC=on|off (APM),
#   SOFTSTUDIO_RNNOISE=on|off, SOFTSTUDIO_VAD=on|off (libvad).
# All deps install into the same per-ABI prefix $SOFTSTUDIO_DEPS_DIR/<abi>,
# so the SoftStudio build passes one <LIB>_HINTS=$PREFIX per dep.
set -uo pipefail
: "${SOFTSTUDIO_DEPS_DIR:?set SOFTSTUDIO_DEPS_DIR}"
SPANDSP_VER="3.1.1"
TIFF_VER="4.7.0"
JPEG_VER="3.0.4"
WEBRTC_VER="1.3"
WEBRTC_SHA256="95552fc17faa0202133707bbb3727e8c2cf64d4266fe31bfdb2298d769c1db75"
AMR_VER="0.1.6"
VO_AMRWBENC_VER="0.1.3"
CODEC2_VER="1.2.0"
VPX_VER="1.14.0"
ZLIB_VER="1.3.1"
API=24
JOBS="$(nproc)"
SRC="${SOFTSTUDIO_DEPS_SRC:-$SOFTSTUDIO_DEPS_DIR/_src}"
MODDIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
mkdir -p "$SOFTSTUDIO_DEPS_DIR" "$SRC"

fetch() {  # fetch <url> <dest-dir> [fallback-url]
	local url="$1" dest="$2" fb="${3:-}"
	echo "fetch: $url"
	local t="$dest.part"
	[ -d "$dest" ] && return 0
	rm -rf "$t"; mkdir -p "$t"
	if curl -fsSL --retry 3 "$url" | tar xz --no-same-owner -C "$t" --strip-components=1; then
		mv "$t" "$dest"; return 0
	fi
	rm -rf "$t"
	[ -n "$fb" ] || return 1
	mkdir -p "$t"
	curl -fsSL --retry 3 "$fb" | tar xz --no-same-owner -C "$t" --strip-components=1 || { rm -rf "$t"; return 1; }
	mv "$t" "$dest"
}

if [ "${HOST:-0}" = 1 ]; then
	ABIS="host"
else
	: "${ANDROID_NDK_ROOT:?set ANDROID_NDK_ROOT}"
	ABIS="${SOFTSTUDIO_ABIS:-armeabi-v7a arm64-v8a}"
fi
echo "Building SoftStudio dependencies for: $ABIS"

# cmake wrapper: cmake_build <src> <abi> <log> [extra args...]
cmake_build() {
	local s="$1" abi="$2" log="$3"; shift 3
	local P="$SOFTSTUDIO_DEPS_DIR/$abi" B="$SRC/build-$abi-$$"
	local GEN=()
	command -v ninja >/dev/null 2>&1 && GEN=(-G Ninja)
	rm -rf "$B"
	if [ "$abi" = host ]; then
		( cmake -S "$s" -B "$B" "${GEN[@]}" -DCMAKE_BUILD_TYPE=Release \
			-DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
			-DCMAKE_INSTALL_PREFIX="$P" "$@" \
		  && cmake --build "$B" -j"$JOBS" && cmake --install "$B" ) >"$log" 2>&1
	else
		( cmake -S "$s" -B "$B" "${GEN[@]}" \
			-DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_ROOT/build/cmake/android.toolchain.cmake" \
			-DANDROID_ABI="$abi" -DANDROID_PLATFORM=android-$API \
			-DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
			-DCMAKE_INSTALL_PREFIX="$P" -DCMAKE_FIND_ROOT_PATH="$P" "$@" \
		  && cmake --build "$B" -j"$JOBS" && cmake --install "$B" ) >"$log" 2>&1
	fi
	local rc=$?
	rm -rf "$B"
	return $rc
}

# autotools cross-build helper: autotools_build <src> <abi> <log> [configure args...]
# Sets CC/CXX/AR/RANLIB/STRIP to the NDK LLVM tools for the ABI (host: the
# system compiler).
autotools_build() {
	local s="$1" abi="$2" log="$3"; shift 3
	local P="$SOFTSTUDIO_DEPS_DIR/$abi"
	local TC="" triple="" cctriple=""
	if [ "$abi" != host ]; then
		TC="$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64/bin"
		case "$abi" in
			arm64-v8a)   triple="aarch64-linux-android"; cctriple="aarch64-linux-android24" ;;
			armeabi-v7a) triple="arm-linux-androideabi"; cctriple="armv7a-linux-androideabi24" ;;
			*) echo "unknown ABI $abi for autotools build"; return 1 ;;
		esac
		export PATH="$TC:$PATH"
	fi
	# CPPFLAGS/LDFLAGS point at the same prefix so a later dep finds an
	# earlier one (spandsp's configure needs libtiff's tiffio.h + -ltiff).
	if [ "$abi" = host ]; then
		( cd "$s" \
		  && make distclean >/dev/null 2>&1 || true \
		  && CFLAGS="-fPIC -O2 -Wno-error=implicit-function-declaration -Wno-error=implicit-int" \
		     CXXFLAGS="-fPIC -O2" \
		     CPPFLAGS="-I$P/include" LDFLAGS="-L$P/lib" \
		     ./configure --prefix="$P" \
		       --disable-shared --enable-static "$@" \
		  && make -j"$JOBS" \
		  && make install ) >"$log" 2>&1
	else
		( cd "$s" \
		  && make distclean >/dev/null 2>&1 || true \
		  && CC="$TC/$cctriple-clang" CXX="$TC/$cctriple-clang++" \
		     AR="$TC/llvm-ar" RANLIB="$TC/llvm-ranlib" STRIP="$TC/llvm-strip" \
		     CFLAGS="-fPIC -O2 -Wno-error=implicit-function-declaration -Wno-error=implicit-int" \
		     CXXFLAGS="-fPIC -O2" \
		     CPPFLAGS="-I$P/include" LDFLAGS="-L$P/lib" \
		     ./configure --host="$triple" --prefix="$P" \
		       --disable-shared --enable-static "$@" \
		  && make -j"$JOBS" \
		  && make install ) >"$log" 2>&1
	fi
	local rc=$?
	[ $rc -ne 0 ] && { echo "autotools build failed for $abi (see $log)"; tail -40 "$log"; }
	return $rc
}

# ------------------------------------------------------------------ libjpeg-turbo (spandsp 3.x REQUIRES
# libjpeg). Static only; SIMD stays on (NEON on ARM).
build_libjpeg_turbo() {
	local abi="$1" P="$SOFTSTUDIO_DEPS_DIR/$abi"
	fetch "https://github.com/libjpeg-turbo/libjpeg-turbo/archive/refs/tags/$JPEG_VER.tar.gz" \
		"$SRC/libjpeg-turbo-$JPEG_VER" || return 1
	cmake_build "$SRC/libjpeg-turbo-$JPEG_VER" "$abi" "$SOFTSTUDIO_DEPS_DIR/libjpeg-turbo-$abi.log" \
		-DENABLE_SHARED=OFF -DENABLE_STATIC=ON -DWITH_JAVA=OFF || return 1
	[ -f "$P/lib/libjpeg.a" ] || { echo "libjpeg-turbo build failed for $abi"; return 1; }
	return 0
}

# ------------------------------------------------------------------ libtiff (spandsp 3.x REQUIRES it:
# "Cannot build without libtiff"). Only the library is built — no
# tools/tests/contrib/docs. jbig/lzma/zstd support auto-disables
# (those libs are not in the prefix); zlib + jpeg support stay on.
build_libtiff() {
	local abi="$1" P="$SOFTSTUDIO_DEPS_DIR/$abi"
	fetch "https://download.osgeo.org/libtiff/tiff-$TIFF_VER.tar.gz" \
		"$SRC/libtiff-$TIFF_VER" \
		"https://gitlab.com/libtiff/libtiff/-/archive/v$TIFF_VER/libtiff-v$TIFF_VER.tar.gz" || return 1
	# Disable the optional codecs that pull in external libs SpanDSP
	# never uses (LZMA/ZSTD/WebP/libdeflate): libtiff's CMake
	# auto-enables them when the dev package happens to be installed,
	# so a fresh build on a runner WITH liblzma-dev produces a
	# libtiff.a that needs -llzma — and the SpanDSP configure test
	# (which links only -ltiff -lz -ljpeg) then fails with
	# "Cannot build without libtiff" even though libtiff.a exists.
	# (Proven 2026-11-28: both SDK One CI runs failed this way; the
	# Nov 25 local build had no liblzma-dev, so it worked by luck.)
	cmake_build "$SRC/libtiff-$TIFF_VER" "$abi" "$SOFTSTUDIO_DEPS_DIR/libtiff-$abi.log" \
		-Dtiff-tools=OFF -Dtiff-tests=OFF -Dtiff-contrib=OFF -Dtiff-docs=OFF \
		-Dlzma=OFF -Dzstd=OFF -Dwebp=OFF -Dlibdeflate=OFF \
		-DZLIB_INCLUDE_DIR="$P/include" -DZLIB_LIBRARY="$P/lib/libz.a" || return 1
	[ -f "$P/lib/libtiff.a" ] || { echo "libtiff build failed for $abi"; return 1; }
	return 0
}

# ------------------------------------------------------------------ SpanDSP (plc + g722)
build_spandsp() {
	local abi="$1" P="$SOFTSTUDIO_DEPS_DIR/$abi"
	fetch "https://github.com/freeswitch/spandsp/archive/refs/tags/v$SPANDSP_VER.tar.gz" \
		"$SRC/spandsp-$SPANDSP_VER" || return 1
	# The GitHub tarball needs autogen (no pre-generated configure).
	if [ ! -x "$SRC/spandsp-$SPANDSP_VER/configure" ]; then
		( cd "$SRC/spandsp-$SPANDSP_VER" && ./autogen.sh ) >"$SOFTSTUDIO_DEPS_DIR/spandsp-autogen-$abi.log" 2>&1 || \
			{ echo "spandsp autogen failed"; tail -20 "$SOFTSTUDIO_DEPS_DIR/spandsp-autogen-$abi.log"; return 1; }
	fi
	# libtiff.a needs -lz (ZIP codec); the configure tests link only
	# -ltiff/-ljpeg -lm, so pass the transitive libs explicitly.
	# The build also compiles HOST code-generator tools with
	# $(CC_FOR_BUILD); one of them includes spandsp.h -> tiffio.h,
	# so the host compiler needs the prefix headers too (no host
	# libtiff-dev package needed — headers are arch-independent).
	# configure.ac:63 (cross) honours a passed CC_FOR_BUILD, but
	# :77 (native) FORCES CC_FOR_BUILD=$(CC) — so the host build
	# must carry the include path in CC itself.
	if [ "$abi" = host ]; then
		autotools_build "$SRC/spandsp-$SPANDSP_VER" "$abi" "$SOFTSTUDIO_DEPS_DIR/spandsp-$abi.log" \
			"LIBS=-lz -ljpeg" "CC=gcc -I$P/include" || return 1
	else
		autotools_build "$SRC/spandsp-$SPANDSP_VER" "$abi" "$SOFTSTUDIO_DEPS_DIR/spandsp-$abi.log" \
			"LIBS=-lz -ljpeg" "CC_FOR_BUILD=gcc -I$P/include" || return 1
	fi
	[ -f "$P/lib/libspandsp.a" ] && [ -f "$P/include/spandsp.h" ] || \
		{ echo "SpanDSP build failed for $abi (libspandsp.a or spandsp.h missing)"; return 1; }
	return 0
}

# ------------------------------------------------------------------ opencore-amr (amr: AMR-NB enc/dec + AMR-WB dec)
build_opencore_amr() {
	local abi="$1" P="$SOFTSTUDIO_DEPS_DIR/$abi"
	fetch "https://deb.debian.org/debian/pool/main/o/opencore-amr/opencore-amr_${AMR_VER}.orig.tar.gz" \
		"$SRC/opencore-amr-$AMR_VER" \
		"https://ftp.debian.org/debian/pool/main/o/opencore-amr/opencore-amr_${AMR_VER}.orig.tar.gz" || return 1
	autotools_build "$SRC/opencore-amr-$AMR_VER" "$abi" "$SOFTSTUDIO_DEPS_DIR/opencore-amr-$abi.log" || return 1
	[ -f "$P/lib/libopencore-amrnb.a" ] && [ -f "$P/lib/libopencore-amrwb.a" ] || \
		{ echo "opencore-amr build failed for $abi"; return 1; }
	return 0
}

# ------------------------------------------------------------------ vo-amrwbenc (AMR-WB encoder)
# opencore-amr ships the WB DECODER only (dec_if.h) — there is no WB
# encoder in it. ss_amr.c's WB encode path needs enc_if.h + E_IF_init/
# E_IF_encode/E_IF_exit from vo-amrwbenc (its enc_if.h also defines
# VO_AMRWBENC_ENC_IF_H, which ss_amr.c uses for the encode alias).
# Same autotools pattern as opencore-amr; installs enc_if.h to
# include/vo-amrwbenc/ and libvo-amrwbenc.a to lib/.
build_vo_amrwbenc() {
	local abi="$1" P="$SOFTSTUDIO_DEPS_DIR/$abi"
	fetch "https://deb.debian.org/debian/pool/main/v/vo-amrwbenc/vo-amrwbenc_${VO_AMRWBENC_VER}.orig.tar.gz" \
		"$SRC/vo-amrwbenc-$VO_AMRWBENC_VER" \
		"https://github.com/mstorsjo/vo-amrwbenc/archive/refs/tags/v$VO_AMRWBENC_VER.tar.gz" || return 1
	autotools_build "$SRC/vo-amrwbenc-$VO_AMRWBENC_VER" "$abi" "$SOFTSTUDIO_DEPS_DIR/vo-amrwbenc-$abi.log" || return 1
	[ -f "$P/lib/libvo-amrwbenc.a" ] && [ -f "$P/include/vo-amrwbenc/enc_if.h" ] || \
		{ echo "vo-amrwbenc build failed for $abi"; return 1; }
	return 0
}

# ------------------------------------------------------------------ codec2 (codec2 module)
build_codec2() {
	local abi="$1" P="$SOFTSTUDIO_DEPS_DIR/$abi"
	fetch "https://github.com/drowe67/codec2/archive/refs/tags/$CODEC2_VER.tar.gz" \
		"$SRC/codec2-$CODEC2_VER" || return 1
	cmake_build "$SRC/codec2-$CODEC2_VER" "$abi" "$SOFTSTUDIO_DEPS_DIR/codec2-$abi.log" \
		-DUNITTEST=OFF -DLPCNET=OFF || return 1
	[ -f "$P/lib/libcodec2.a" ] || { echo "codec2 build failed for $abi"; return 1; }
	return 0
}

# ------------------------------------------------------------------ zlib (libtiff needs it)
build_zlib() {
	local abi="$1" P="$SOFTSTUDIO_DEPS_DIR/$abi"
	fetch "https://github.com/madler/zlib/archive/refs/tags/v$ZLIB_VER.tar.gz" \
		"$SRC/zlib-$ZLIB_VER" || return 1
	cmake_build "$SRC/zlib-$ZLIB_VER" "$abi" "$SOFTSTUDIO_DEPS_DIR/zlib-$abi.log" || return 1
	[ -f "$P/lib/libz.a" ] || { echo "zlib build failed for $abi"; return 1; }
	return 0
}

# ------------------------------------------------------------------ webrtc-audio-processing (additive voice, APM)
# Meson build. Host: plain meson setup. Android: cross-build with the
# webrtc-cross file (see webrtc-cross/README.md). meson/ninja come from
# a pip venv when the system has neither (GitHub runners have neither
# by default).
build_webrtc_aec() {
	local abi="$1" P="$SOFTSTUDIO_DEPS_DIR/$abi"
	local S="$SRC/webrtc-audio-processing-$WEBRTC_VER"
	local TGZ="$SRC/webrtc-audio-processing-$WEBRTC_VER.tar.gz"
	# Download to a file first (not via fetch()) so the sha256 can be
	# verified before extracting.
	if [ ! -d "$S" ]; then
		[ -f "$TGZ" ] || curl -fsSL --retry 3 \
			"https://freedesktop.org/software/pulseaudio/webrtc-audio-processing/webrtc-audio-processing-$WEBRTC_VER.tar.gz" \
			-o "$TGZ" || return 1
		echo "$WEBRTC_SHA256  $TGZ" | sha256sum -c - || { echo "webrtc tarball sha256 MISMATCH"; return 1; }
		rm -rf "$S.part"; mkdir -p "$S.part"
		tar xzf "$TGZ" --no-same-owner -C "$S.part" --strip-components=1 || { rm -rf "$S.part"; return 1; }
		mv "$S.part" "$S"
	fi
	local VENV="$SRC/webrtc-venv"
	if ! command -v meson >/dev/null 2>&1 || ! command -v ninja >/dev/null 2>&1; then
		if [ ! -x "$VENV/bin/meson" ]; then
			python3 -m venv "$VENV" || return 1
			"$VENV/bin/pip" install -q meson ninja || return 1
		fi
		export PATH="$VENV/bin:$PATH"
	fi
	command -v meson >/dev/null 2>&1 && command -v ninja >/dev/null 2>&1 || \
		{ echo "meson/ninja still missing after venv install"; return 1; }
	local log="$SOFTSTUDIO_DEPS_DIR/webrtc-$abi.log"
	local B="$SRC/build-webrtc-$abi-$$"
	rm -rf "$B"
	if [ "$abi" = host ]; then
		# GCC 15 (ubuntu-latest default) cannot build the bundled
		# abseil-cpp 20230125.1: it fails with "'uintptr_t' does not
		# name a type" in absl/container/internal/container_memory.h
		# (GCC 15 dropped the implicit <cstdint> include). Use
		# gcc-12/g++-12 when installed (the workflow installs them);
		# fall back to the default compiler otherwise.
		local _cc="${CC:-cc}" _cxx="${CXX:-c++}"
		if command -v gcc-12 >/dev/null 2>&1 && command -v g++-12 >/dev/null 2>&1; then
			_cc=gcc-12; _cxx=g++-12
		fi
		( CC="$_cc" CXX="$_cxx" meson setup "$B" "$S" --prefix="$P" --libdir=lib \
			-Ddefault_library=static -Dbuildtype=release \
		  && ninja -C "$B" \
		  && meson install -C "$B" ) >"$log" 2>&1
	else
		local XF="$SRC/webrtc-cross-$abi.txt"
		sed "s|@NDK@|$ANDROID_NDK_ROOT|g" "$MODDIR/webrtc-cross/android-$abi.txt" > "$XF" || return 1
		( meson setup "$B" "$S" --cross-file "$XF" --prefix="$P" --libdir=lib \
			-Ddefault_library=static -Dbuildtype=release -Dgnustl=disabled \
		  && ninja -C "$B" \
		  && meson install -C "$B" ) >"$log" 2>&1
	fi
	local rc=$?
	# Abseil static libs are NOT installed by meson install — copy
	# them from the build dir so the prefix is self-contained.
	# Meson builds them as THIN archives (members live in the build
	# dir as libabsl_X.a.p/*.o) — a thin .a copied elsewhere is
	# UNUSABLE: the linker fails with "could not get the buffer for
	# a child of the archive" when it needs a member (seen on CI
	# with NDK 26 lld on libabsl_base.a; the local NDK 25 link only
	# succeeded because the webrtc .a already contains the absl
	# objects its own code needs — do NOT rely on that). Re-pack
	# each one as a regular archive from its member .o files while
	# the build dir still exists, and verify it is no longer thin.
	if [ $rc -eq 0 ]; then
		cp "$B"/subprojects/abseil-cpp-*/libabsl_*.a "$P/lib/" 2>/dev/null || true
		local thin objs ar
		if [ "$abi" = host ]; then ar="ar"; else
			ar="$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-ar"
		fi
		for thin in "$P"/lib/libabsl_*.a; do
			[ -f "$thin" ] || continue
			# Member .o files live in <name>.a.p, e.g. libabsl_base.a.p
			objs=( "$B"/subprojects/abseil-cpp-*/"$(basename "$thin" .a)".a.p/*.o )
			[ -e "${objs[0]}" ] || { echo "absl objects missing for $thin"; return 1; }
			rm -f "$thin"
			"$ar" rcs "$thin" "${objs[@]}" || { echo "re-packing $thin failed"; return 1; }
			file "$thin" | grep -q "thin archive" && { echo "$thin is STILL a thin archive"; return 1; }
		done
	fi
	rm -rf "$B"
	[ $rc -ne 0 ] && { echo "webrtc-audio-processing build failed for $abi (see $log)"; tail -40 "$log"; return 1; }
	[ -f "$P/lib/libwebrtc-audio-processing-1.a" ] || { echo "libwebrtc-audio-processing-1.a missing for $abi"; return 1; }
	[ -f "$P/include/webrtc-audio-processing-1/modules/audio_processing/include/audio_processing.h" ] || \
		{ echo "webrtc audio_processing.h missing for $abi"; return 1; }
	ls "$P"/lib/libabsl_*.a >/dev/null 2>&1 || { echo "libabsl_*.a missing for $abi (meson did not build abseil?)"; return 1; }
	echo "webrtc-audio-processing $WEBRTC_VER built for $abi"
	return 0
}

# ------------------------------------------------------------------ libvad (WebRTC VAD, from the APM tarball)
# The VAD C API (webrtc_vad.h) lives in the webrtc-audio-processing
# 1.3 tarball — the same tarball build_webrtc_aec downloads (sha256
# verified there).  The VAD needs WebRTC's signal_processing library
# too (6 functions: DivW32W16, Energy, NormU32, NormW32,
# Resample48khzTo8khz, ResetResample48khzTo8khz) — so libvad.a is the
# 5 VAD C files + the generic signal_processing .c files (excluding
# the *_neon / *_mips / *_sse variants; the only .cc,
# dot_product_with_scale.cc, is NOT used by the VAD, so no C++ is
# needed).  Include path -I<tarball>/webrtc (for common_audio/... +
# rtc_base/sanitizer.h).  The VAD supports 48 kHz (it resamples
# internally to 8 kHz) — no decimation in ss_vad.c.
build_libvad() {
	local abi="$1" P="$SOFTSTUDIO_DEPS_DIR/$abi"
	local S="$SRC/webrtc-audio-processing-$WEBRTC_VER"
	local TGZ="$SRC/webrtc-audio-processing-$WEBRTC_VER.tar.gz"
	# The APM tarball must exist (build_webrtc_aec downloads + verifies
	# it; run the APM build first, or at least the download step).
	if [ ! -d "$S" ]; then
		[ -f "$TGZ" ] || curl -fsSL --retry 3 \
			"https://freedesktop.org/software/pulseaudio/webrtc-audio-processing/webrtc-audio-processing-$WEBRTC_VER.tar.gz" \
			-o "$TGZ" || return 1
		echo "$WEBRTC_SHA256  $TGZ" | sha256sum -c - || { echo "webrtc tarball sha256 MISMATCH"; return 1; }
		rm -rf "$S.part"; mkdir -p "$S.part"
		tar xzf "$TGZ" --no-same-owner -C "$S.part" --strip-components=1 || { rm -rf "$S.part"; return 1; }
		mv "$S.part" "$S"
	fi
	[ -f "$S/webrtc/common_audio/vad/include/webrtc_vad.h" ] || \
		{ echo "webrtc_vad.h missing in the APM tarball"; return 1; }
	local log="$SOFTSTUDIO_DEPS_DIR/libvad-$abi.log"
	local CC="gcc" AR="ar"
	if [ "$abi" != host ]; then
		local TC="$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64/bin"
		case "$abi" in
			arm64-v8a)   CC="$TC/aarch64-linux-android24-clang" ;;
			armeabi-v7a) CC="$TC/armv7a-linux-androideabi24-clang" ;;
			*) echo "unknown ABI $abi for libvad"; return 1 ;;
		esac
		AR="$TC/llvm-ar"
	fi
	mkdir -p "$P/lib" "$P/include"
	( cd "$S" \
	  && $CC -O2 -fPIC -Iwebrtc -I. \
	     -c webrtc/common_audio/vad/webrtc_vad.c \
	        webrtc/common_audio/vad/vad_core.c \
	        webrtc/common_audio/vad/vad_filterbank.c \
	        webrtc/common_audio/vad/vad_gmm.c \
	        webrtc/common_audio/vad/vad_sp.c \
	        $(ls webrtc/common_audio/signal_processing/*.c | \
	          grep -v -e _neon -e _mips -e _sse -e _avx) \
	  && $AR rcs "$P/lib/libvad.a" *.o \
	  && rm -f *.o \
	  && cp webrtc/common_audio/vad/include/webrtc_vad.h \
	     "$P/include/webrtc_vad.h" ) >"$log" 2>&1
	local rc=$?
	[ $rc -ne 0 ] && { echo "libvad build failed for $abi (see $log)"; tail -40 "$log"; return 1; }
	[ -f "$P/lib/libvad.a" ] && [ -f "$P/include/webrtc_vad.h" ] || \
		{ echo "libvad build failed for $abi (libvad.a or webrtc_vad.h missing)"; return 1; }
	echo "libvad built for $abi"
	return 0
}

# ------------------------------------------------------------------ RNNoise (ss_rnnoise.c)
# xiph/rnnoise, BSD license. Plain C, no configure needed: the 6 core
# files compile directly (see src/compile.sh in the repo). Built for
# host AND Android (the ss_rnnoise aufilt in the JNI lib links it).
# No release tags exist, so the zip is VENDORED in
# thirdparty/rnnoise/rnnoise-master.zip (master 2024-03-22, commit
# 6cbfd53eb348a8d394e0757b4025c6ded34eb2b6); the sha256 below pins it.
RNNOISE_SHA256="7bf08966da728e372152516fe5be55e88c119156b34eb67a053bbd398c878df6"
build_rnnoise() {
	local abi="$1" P="$SOFTSTUDIO_DEPS_DIR/$abi"
	local S="$SRC/rnnoise-master"
	local TGZ="$MODDIR/thirdparty/rnnoise/rnnoise-master.zip"
	[ -f "$TGZ" ] || { echo "vendored rnnoise zip missing ($TGZ)"; return 1; }
	if [ ! -d "$S" ]; then
		echo "$RNNOISE_SHA256  $TGZ" | sha256sum -c - || { echo "rnnoise zip sha256 MISMATCH"; return 1; }
		rm -rf "$S.part"; mkdir -p "$S.part"
		unzip -q -o "$TGZ" -d "$S.part" || { rm -rf "$S.part"; return 1; }
		mv "$S.part/rnnoise-master" "$S"; rm -rf "$S.part"
	fi
	[ -f "$S/src/denoise.c" ] && [ -f "$S/include/rnnoise.h" ] || \
		{ echo "rnnoise source incomplete in $S"; return 1; }
	local log="$SOFTSTUDIO_DEPS_DIR/rnnoise-$abi.log"
	local CC="gcc" AR="ar"
	if [ "$abi" != host ]; then
		local TC="$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64/bin"
		case "$abi" in
			arm64-v8a)   CC="$TC/aarch64-linux-android24-clang" ;;
			armeabi-v7a) CC="$TC/armv7a-linux-androideabi24-clang" ;;
			*) echo "unknown ABI $abi for RNNoise"; return 1 ;;
		esac
		AR="$TC/llvm-ar"
	fi
	mkdir -p "$P/lib" "$P/include"
	( cd "$S/src" \
	  && $CC -O2 -fPIC -I../include -I. -c denoise.c rnn.c rnn_data.c pitch.c kiss_fft.c celt_lpc.c \
	  && $AR rcs "$P/lib/librnnoise.a" denoise.o rnn.o rnn_data.o pitch.o kiss_fft.o celt_lpc.o \
	  && rm -f denoise.o rnn.o rnn_data.o pitch.o kiss_fft.o celt_lpc.o \
	  && cp ../include/rnnoise.h "$P/include/rnnoise.h" ) >"$log" 2>&1
	local rc=$?
	[ $rc -ne 0 ] && { echo "RNNoise build failed for $abi (see $log)"; tail -40 "$log"; return 1; }
	[ -f "$P/lib/librnnoise.a" ] && [ -f "$P/include/rnnoise.h" ] || \
		{ echo "RNNoise build failed for $abi (librnnoise.a or rnnoise.h missing)"; return 1; }
	echo "RNNoise built for $abi"
	return 0
}

# ------------------------------------------------------------------ libvpx (vendored prebuilt, vp8 + vp9)
stage_vpx() {
	local abi="$1" P="$SOFTSTUDIO_DEPS_DIR/$abi"
	local V="$MODDIR/thirdparty/vpx"
	[ -f "$V/$abi/lib/libvpx.a" ] || { echo "vendored libvpx.a missing for $abi ($V/$abi/lib/libvpx.a)"; return 1; }
	[ -d "$V/include/vpx" ] || { echo "vendored vpx headers missing ($V/include/vpx)"; return 1; }
	mkdir -p "$P/lib" "$P/include"
	cp "$V/$abi/lib/libvpx.a" "$P/lib/libvpx.a"
	cp -r "$V/include/vpx" "$P/include/vpx"
	[ -f "$P/lib/libvpx.a" ] && [ -f "$P/include/vpx/vpx_codec.h" ] || return 1
	echo "staged vendored libvpx for $abi"
	return 0
}

# ------------------------------------------------------------------ libvpx (host: built from source)
# The vendored prebuilts are Android-only (Doubango tree). The host
# needs a real libvpx.a for video_codec_test + the host medut.a video
# path, so build it from source — pure C (generic-gnu target: no
# yasm/nasm on the host or on the CI image), VP8+VP9, static only.
build_vpx_host() {
	local abi=host P="$SOFTSTUDIO_DEPS_DIR/host"
	fetch "https://github.com/webmproject/libvpx/archive/refs/tags/v$VPX_VER.tar.gz" \
		"$SRC/libvpx-$VPX_VER" || return 1
	local log="$SOFTSTUDIO_DEPS_DIR/vpx-$abi.log"
	( cd "$SRC/libvpx-$VPX_VER" \
	  && ./configure --target=generic-gnu --prefix="$P" --libdir="$P/lib" \
		--disable-examples --disable-tools --disable-docs --disable-unit-tests \
		--enable-vp8 --enable-vp9 --enable-static --disable-shared \
	  && make -j"$JOBS" \
	  && make install ) >"$log" 2>&1
	local rc=$?
	[ $rc -ne 0 ] && { echo "libvpx build failed for host (see $log)"; tail -40 "$log"; return 1; }
	[ -f "$P/lib/libvpx.a" ] && [ -f "$P/include/vpx/vpx_codec.h" ] || \
		{ echo "libvpx build failed for host (libvpx.a or headers missing)"; return 1; }
	echo "libvpx $VPX_VER built for host"
	return 0
}

for abi in $ABIS; do
	if [ "${SOFTSTUDIO_SPANDSP:-on}" = on ]; then
		build_zlib "$abi" || exit 1
		build_libjpeg_turbo "$abi" || exit 1
		build_libtiff "$abi" || exit 1
		build_spandsp "$abi" || exit 1
	fi
	[ "${SOFTSTUDIO_AMR:-on}" = on ] && { build_opencore_amr "$abi" || exit 1; build_vo_amrwbenc "$abi" || exit 1; }
	[ "${SOFTSTUDIO_CODEC2:-on}" = on ] && { build_codec2 "$abi" || exit 1; }
	if [ "${SOFTSTUDIO_ADDITIVE_VOICE:-on}" = on ] && [ "${SOFTSTUDIO_WEBRTC_AEC:-on}" = on ]; then
		build_webrtc_aec "$abi" || exit 1
	fi
	[ "${SOFTSTUDIO_VAD:-on}" = on ] && { build_libvad "$abi" || exit 1; }
	[ "${SOFTSTUDIO_RNNOISE:-on}" = on ] && { build_rnnoise "$abi" || exit 1; }
	# Host libvpx is ALWAYS built, even when video is off: the host
	# test tools link libvpx unconditionally (build_host_jni.sh
	# STATIC_LIBS + video_codec_test.c includes <vpx/...> with no
	# #ifdef guard), so a video-off host build fails at the
	# softstudio_cli link with "cannot find libvpx.a" (pipeline 23,
	# job 527). The shipped AAR stays audio-only: the Android
	# CMakeLists gates libvpx on SS_VIDEO, and Android staging
	# below stays gated on video-on. ON-build behaviour unchanged
	# (the host already built libvpx when video was on).
	if [ "$abi" = host ] || [ "${SOFTSTUDIO_VIDEO:-on}" = on ]; then
		if [ "$abi" = host ]; then build_vpx_host || exit 1; else stage_vpx "$abi" || exit 1; fi
	fi
done
echo "SoftStudio dependencies built for: $ABIS"
