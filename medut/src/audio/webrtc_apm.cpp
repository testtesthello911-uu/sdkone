/**
 * @file webrtc_apm.cpp  C wrapper over webrtc::AudioProcessing (see .h)
 *
 * Built with -fno-exceptions -fno-rtti -fno-threadsafe-statics and without
 * any std:: container, so the object references nothing but the three
 * AudioProcessingBuilder symbols webrtc_shim.c provides — everything else
 * called here is virtual or inline.  CMake checks that with nm.
 *
 * Two traps that shape this file:
 *  - AudioProcessing::Config must never be default-constructed here: its
 *    inline constructor calls the out-of-line Pipeline::Pipeline(), which
 *    the shim does not provide.  GetConfig() hands back a copy instead.
 *  - Do not include re or medut headers: RE_ATOMIC picks its C11 branch
 *    from __STDC_VERSION__, which C++ does not define.
 */

#include <modules/audio_processing/include/audio_processing.h>
#include "webrtc_apm.h"

using webrtc::AudioProcessing;
using webrtc::AudioProcessingBuilder;
using webrtc::StreamConfig;

static inline AudioProcessing *apm_of(struct bsdk_apm *apm)
{
	return reinterpret_cast<AudioProcessing *>(apm);
}

extern "C" struct bsdk_apm *bsdk_apm_create(void)
{
	AudioProcessing *p = AudioProcessingBuilder().Create();
	return reinterpret_cast<struct bsdk_apm *>(p);
}

extern "C" void bsdk_apm_destroy(struct bsdk_apm *apm)
{
	delete apm_of(apm);   /* virtual: the library's own deleting dtor */
}

extern "C" void bsdk_apm_configure(struct bsdk_apm *apm, bool aec, bool ns,
				   int ns_level)
{
	AudioProcessing *p = apm_of(apm);
	if (!p)
		return;

	AudioProcessing::Config c = p->GetConfig();
	c.echo_canceller.enabled    = aec;
	/* v14 (H-S1-2): the phone path runs AEC3 in mobile mode — the
	 * desktop canceller is heavier and more aggressive, and on a
	 * cheap phone the CPU load makes audio choppy and double-talk
	 * clips speech (H-AEC-1).  The host/CI build keeps desktop
	 * mode: it is the same AEC3, just not the phone tuning.
	 * L2-H3: S5 measured with mobile_mode=false, so S1 (true) and
	 * S5 (false) disagree — NO code change here; the phone test
	 * decides (double-talk + choppiness on earpiece/speaker/BT,
	 * same handset, same peer).  If the phone test finds true
	 * worse, flip this to false and re-run CI. */
#ifdef __ANDROID__
	c.echo_canceller.mobile_mode = true;
#else
	c.echo_canceller.mobile_mode = false;
#endif
	c.high_pass_filter.enabled  = true;
	c.noise_suppression.enabled = ns;
	/* v14 (H-S1-3): the NS level is per route, not hardcoded kHigh
	 * any more — earpiece/wired/BT run kModerate, speaker kHigh.
	 * The caller (processing.c) already caps the level at kModerate
	 * while RNNoise is on (H-S1-4).  Out-of-range input falls back
	 * to kModerate, the default.  The high-pass filter has no
	 * cutoff knob in the 1.3 Config API (bool only): its cutoff is
	 * WebRTC-internal, 2nd-order Butterworth at ~100 Hz at 16/32/
	 * 48 kHz (~50 Hz at 8 kHz — no dedicated 8 kHz coefficient
	 * set, the 16 kHz set is reused), against the R1 aaec HP of
	 * 80 Hz (G11, verified in the 1.3 source). */
	switch (ns_level) {
	case 0:
		c.noise_suppression.level =
		    AudioProcessing::Config::NoiseSuppression::kLow;
		break;
	case 2:
		c.noise_suppression.level =
		    AudioProcessing::Config::NoiseSuppression::kHigh;
		break;
	case 1:
	default:
		c.noise_suppression.level =
		    AudioProcessing::Config::NoiseSuppression::kModerate;
		break;
	}
	/* v14 (SoftDial v5.19): in-APM AGC — GainController1, adaptive
	 * digital (the R1 aaec AGC, and the SDK Five apm.cc pattern against
	 * this same webrtc-audio-processing 1.3).  The APM's own AGC runs
	 * on the phone path, where the custom RMS AGC used to stand down;
	 * there is no max-gain knob in the GainController1 config — the
	 * 12 dB clamp lives on the custom AGC (processing.c). */
	c.gain_controller1.enabled  = true;
	c.gain_controller1.mode     = AudioProcessing::Config::GainController1::kAdaptiveDigital;
	p->ApplyConfig(c);
}

extern "C" int bsdk_apm_capture(struct bsdk_apm *apm, int16_t *sampv,
                                uint32_t srate, uint32_t ch)
{
	AudioProcessing *p = apm_of(apm);
	if (!p)
		return -1;

	StreamConfig sc((int)srate, ch);

	/* AEC3 estimates the echo delay itself (it converges out to ~400 ms);
	 * the reported value only has to be set, as PipeWire does. */
	p->set_stream_delay_ms(0);
	return p->ProcessStream(sampv, sc, sc, sampv);
}

extern "C" int bsdk_apm_render(struct bsdk_apm *apm, const int16_t *src,
                               int16_t *scratch, uint32_t srate, uint32_t ch)
{
	AudioProcessing *p = apm_of(apm);
	if (!p)
		return -1;

	StreamConfig sc((int)srate, ch);
	return p->ProcessReverseStream(src, sc, sc, scratch);
}
