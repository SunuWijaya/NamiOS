/*
 * nami_qcom_audio.h — Qualcomm ADSP audio SMMU stream ID helper (moved out of
 * pexpert/arm64/nami_board.h in SYS-44 to keep pexpert vendor-neutral).
 */
#ifndef _NAMI_QCOM_AUDIO_H_
#define _NAMI_QCOM_AUDIO_H_

#include <stdbool.h>
#include <stdint.h>
#include <pexpert/arm64/nami_board.h>

/*
 * Audio DSP addresses carry the low 4 bits of the audio SMMU stream ID at bit 32
 * (qcom,smmu-sid-mask 0xf). Derived in one place for nami_sound.c and nami_vproxy.c.
 */
static inline bool
nami_audio_sid_bits(uint64_t *out_bits)
{
	uint32_t sid = 0;
	if (!nami_soc_stream(NAMI_STREAM_AUDIO, &sid, NULL)) {
		return false;
	}
	if (out_bits != NULL) {
		*out_bits = ((uint64_t)(sid & 0xfU)) << 32;
	}
	return true;
}

#endif /* !_NAMI_QCOM_AUDIO_H_ */
