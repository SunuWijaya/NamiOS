/*
 * redfin (Pixel 5): the microphones through the audio DSP. Patch 0955 (WS-A).
 *
 * The three DMICs are on a Realtek ALC5513 (driver rt5514), not on the SoC's codec (lito-redfin-audio.dtsi
 * disables bolero): control over I2C 0x57 on QUPv3 SE7 (i2c@984000, TLMM gpio6/7 function qup11), reset
 * TLMM 91 (output-high when active), the mic supply "Audio LDO Mic1" = PM7250B GPIO6 (kona.c's DAPM
 * supply, audio_ldo1-gpios); audio over PRI_TDM_TX_0 (AFE port 0x9001, group 0x9101) on APPS TLMM 49 sck /
 * 50 ws / 51 din / 52 dout (function pri_mi2s / pri_mi2s_ws, 8 mA, no pull). The SPI side (hotword DSP
 * firmware) is not used: Android's driver forces the codec's DSP on while recording (rt5514_hw_params()
 * sets dsp_enabled 3), which needs firmware over SPI; here the codec runs in its plain I2S/TDM mode, as
 * the upstream driver does on Chromebooks.
 *
 * What is written (sound/soc/codecs/rt5514.c of the redbull kernel; mixer_paths_noextcodec_snd.xml
 * "handset-mic"; kona.c kona_tdm_snd_hw_params() for PRI_TDM_TX):
 *   codec   probe: VENDOR_ID2 0x10ec5514, VENDOR_ID1 (0x80: the "P" part, PLL2), the I2C patch and the
 *           regmap patch; the DAI: DSP_A, NB/NF, TDM 8 slots of 32 bits, TX slot mask 1, 16-bit words;
 *           the PLL from BCLK 12.288 MHz to 12.288 MHz (rl6231: M bypass, N 4, K 4), sysclk from the PLL,
 *           pre-divider 0 (256 fs); "Stereo1 DMIC Mux" DMIC1, "Sto1 ADC MIXL DMIC Switch" (DAPM),
 *           "ADC1 Capture Volume" micgain (default 23 = 0 dB); DAPM's power-up for that path: PLL LDO
 *           enable, PLL LDO, PLL, "adc stereo1 filter", DMIC clock 12.288 MHz / 8, the ADC muted and
 *           unmuted 85 ms later (rt5514_dmic_event)
 *   AFE     PRI TDM IBIT (0x200) at 12.288 MHz, group 0x9101 (port 0x9001, 8 slots x 32, mask 0xff), port
 *           0x9001: 1 channel of 16 bits in 8 slots, slot mask 1, sync mode 0, source 1, invert 0, delay 1;
 *           slot offset 0 (mic 1; the 2nd/3rd mics would be offsets 8/12 from Stereo2)
 *   path    ADM device open v5 for live recording from 0x9001 (no processing, 1 x 16 bits, 48 kHz),
 *           ASM session 2 opened for reading PCM16 into 8 periods of 20 ms of our memory (the second half
 *           of bsd/dev/sweet_sound.c's buffers, SMMU stream 0x1401), routed, run, READ_V2 again on each
 *           READ_DONE (message layouts: HackiOS bsd/dev/redwood_mic.c, APSL 2.0)
 *
 * Boot-arg mic=1 (needs adsp=1): /dev/redwood-mic (S16 mono 48 kHz, non-blocking reads, short reads padded
 * by the plug-in: phone/audio/audio_plugin.c codec_read()); the path is up while the device is open and
 * taken down 3 s after the last close. Without mic=1: no device, as before. micgain=N (0-63) the ADC gain.
 * The mic supply is a PMIC GPIO: driven only with sndgpio=1 (bsd/dev/sweet_cs35l41.c's allow-list).
 * poke `a mic SECS` (1-10): record SECS seconds into GPU-pool memory and print where: the line
 * "SWEET MIC: files read /dev/pmem PA LEN" is the command to fetch it (S16LE mono 48 kHz, raw).
 *
 * Log lines: "SWEET MIC: ...".
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/redwood_audio.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
#include "nami_gpu.h"
int sweet_mic_cmd(uint32_t seconds);
void sweet_mic_status(void);

#define SAY(...)                printf("SWEET MIC: " __VA_ARGS__)

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static uint64_t
now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

/* ---- Board audio descriptor, external codec ops, and TX TDM pins (SYS-15) ---- */

#include <pexpert/arm64/nami_board.h>
#include "nami_audio.h"
#include "nami_tlmm.h"
#include "nami_kpi.h"

static struct nami_audio_cfg mic_acfg;
static bool mic_acfg_ok;
static uint32_t mic_gain = 23;                   /* ADC capture volume (0..63) */
static uint32_t gain_applied = 23;               /* what the external codec has now */
static volatile int voice_gain_db;               /* 1086: nami.audio.voice_gain_tx (redwood_mic_voice_gain()) */

static bool
mic_ensure_cfg(void)
{
	if (mic_acfg_ok) {
		return true;
	}
	if (!nami_board_audio_cfg(&mic_acfg) || mic_acfg.tx.port_id == 0 || mic_acfg.tx.rate == 0) {
		SAY("missing [audio] TX board config, skipping\n");
		return false;
	}
	mic_acfg_ok = true;
	return true;
}

static bool
mic_needs_codec(void)
{
	return mic_acfg_ok && mic_acfg.mic_codec[0] != '\0' && strcmp(mic_acfg.mic_codec, "none") != 0;
}

/* ---- TX TDM pins (APPS TLMM or LPI TLMM from board [audio] descriptor) ---- */

static uint32_t pins_found[NAMI_AUDIO_MAX_PINS];
static uint32_t pins_found_dir[NAMI_AUDIO_MAX_PINS];
static vm_offset_t mic_lpi_va;
static bool pins_taken;

static inline uint32_t
mic_lpi_rd(vm_offset_t p)
{
	uint32_t v = *(volatile uint32_t *)p;
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static inline void
mic_lpi_wr(vm_offset_t p, uint32_t v)
{
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)p = v;
	__asm__ volatile ("dsb osh" ::: "memory");
}

static void
pins_on(void)
{
	const struct nami_audio_port_cfg *tx = &mic_acfg.tx;
	unsigned cnt = tx->pin_count > NAMI_AUDIO_MAX_PINS ? NAMI_AUDIO_MAX_PINS : tx->pin_count;
	if (tx->pin_bus == NAMI_AUDIO_PIN_NONE || cnt == 0) {
		return;
	}
	if (tx->pin_bus == NAMI_AUDIO_PIN_APPS) {
		for (unsigned i = 0; i < cnt; i++) {
			unsigned pin = (unsigned)tx->pin_first + i;
			pins_found[i] = nami_gpio_cfg_raw_read(pin);
			(void)nami_gpio_cfg(pin, tx->pin_func, tx->pin_pull, tx->pin_drive, false, false);
		}
		pins_taken = true;
		SAY("APPS TLMM %u..%u (TX TDM func=%u drv=%u): first was %#x now %#x\n",
		    tx->pin_first, (unsigned)tx->pin_first + cnt - 1u, tx->pin_func, tx->pin_drive,
		    pins_found[0], nami_gpio_cfg_raw_read(tx->pin_first));
	} else if (tx->pin_bus == NAMI_AUDIO_PIN_LPI) {
		uint64_t lpi_pa = 0;
		if (!nami_soc_pa(NAMI_PA_LPI_TLMM, &lpi_pa)) {
			SAY("missing lpi_tlmm board address for TX pins\n");
			return;
		}
		if (mic_lpi_va == 0) {
			mic_lpi_va = ml_io_map((vm_offset_t)(lpi_pa + 0x1000ULL * tx->pin_first), 0x1000u * cnt);
			if (mic_lpi_va == 0) {
				return;
			}
		}
		uint32_t active = (tx->pin_pull & 3u) | ((uint32_t)(tx->pin_func & 0xfu) << 2) |
		    ((uint32_t)(tx->pin_drive & 7u) << 6) | (1u << 9);
		for (unsigned i = 0; i < cnt; i++) {
			pins_found[i] = mic_lpi_rd(mic_lpi_va + 0x1000u * i);
			pins_found_dir[i] = mic_lpi_rd(mic_lpi_va + 0x1000u * i + 4u);
			mic_lpi_wr(mic_lpi_va + 0x1000u * i, (pins_found[i] & ~0x3ffu) | active);
			mic_lpi_wr(mic_lpi_va + 0x1000u * i + 4u, 1u << 1);
		}
		pins_taken = true;
		SAY("LPI TLMM %u..%u (TX TDM active=%#x) configured\n",
		    tx->pin_first, (unsigned)tx->pin_first + cnt - 1u, active);
	}
}

static void
pins_off(void)
{
	if (!pins_taken) {
		return;
	}
	const struct nami_audio_port_cfg *tx = &mic_acfg.tx;
	unsigned cnt = tx->pin_count > NAMI_AUDIO_MAX_PINS ? NAMI_AUDIO_MAX_PINS : tx->pin_count;
	if (tx->pin_bus == NAMI_AUDIO_PIN_APPS) {
		for (unsigned i = 0; i < cnt; i++) {
			nami_gpio_cfg_raw_write((unsigned)tx->pin_first + i, pins_found[i]);
		}
	} else if (tx->pin_bus == NAMI_AUDIO_PIN_LPI && mic_lpi_va != 0) {
		for (unsigned i = 0; i < cnt; i++) {
			mic_lpi_wr(mic_lpi_va + 0x1000u * i, pins_found[i]);
			mic_lpi_wr(mic_lpi_va + 0x1000u * i + 4u, pins_found_dir[i] & 2u);
		}
	}
	pins_taken = false;
}

/* ---- APR: AFE PRI_TDM_TX, ADM record path, ASM session 2 --------------------------------------------------------- */

#define APR_SVC_AFE             4
#define APR_SVC_ASM             7
#define APR_SVC_ADM             8
#define APR_BASIC_RSP_RESULT    0x000110e8u
#define APR_WAIT_MS             1000

#define AFE_PORT_CMD_DEVICE_START               0x000100e5u
#define AFE_PORT_CMD_DEVICE_STOP                0x000100e6u
#define AFE_PORT_CMD_SET_PARAM_V2               0x000100efu
#define AFE_SVC_CMD_SET_PARAM                   0x000100f3u
#define AFE_MODULE_AUDIO_DEV_INTERFACE          0x0001020cu
#define AFE_PARAM_ID_TDM_CONFIG                 0x0001029du
#define AFE_MODULE_TDM                          0x0001028au
#define AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG   0x00010297u
#define AFE_MODULE_GROUP_DEVICE                 0x00010254u
#define AFE_PARAM_ID_GROUP_DEVICE_ENABLE        0x00010256u
#define AFE_PARAM_ID_GROUP_DEVICE_TDM_CONFIG    0x0001029eu
#define AFE_MODULE_CLOCK_SET                    0x0001028fu
#define AFE_PARAM_ID_CLOCK_SET                  0x00010290u
#define ADM_CMD_DEVICE_OPEN_V5                  0x00010326u
#define ADM_CMDRSP_DEVICE_OPEN_V5               0x00010329u
#define ADM_CMD_DEVICE_CLOSE_V5                 0x00010327u
#define ADM_CMD_MATRIX_MAP_ROUTINGS_V5          0x00010325u
#define ADM_PATH_LIVE_RECORDING                 2
#define ADM_MATRIX_AUDIO_TX                     1
#define ADM_TOPOLOGY_NONE                       0x00010312u
#define ASM_CMD_SHARED_MEM_MAP_REGIONS          0x00010d92u
#define ASM_CMDRSP_SHARED_MEM_MAP_REGIONS       0x00010d93u
#define ASM_CMD_SHARED_MEM_UNMAP_REGIONS        0x00010d94u
#define ASM_STREAM_CMD_OPEN_READ_V3             0x00010db4u
#define ASM_STREAM_CMD_SET_ENCDEC_PARAM         0x00010c10u
#define ASM_PARAM_ID_ENCDEC_ENC_CFG_BLK_V2      0x00010da3u
#define ASM_SESSION_CMD_RUN_V2                  0x00010daau
#define ASM_DATA_CMD_READ_V2                    0x00010dacu
#define ASM_DATA_EVENT_READ_DONE_V2             0x00010d9au
#define ASM_STREAM_CMD_CLOSE                    0x00010bcdu
#define ASM_TOPOLOGY_NONE                       0x00010c68u
#define ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2      0x00010da5u
#define ASM_SHMEM_4K_POOL                       3

#define PORT_INVALID            0xffff
#define CLOCK_INVERT_COUPLE_NO  4
#define MIC_RATE                48000
#define MIC_SESSION             2
#define MIC_STREAM_PORT         (MIC_SESSION << 8 | 1)
#define READ_TOKEN              0x40000000u     /* | the period */
#define PCM_CHANNEL_FC          3
#define MIC_PERIODS             8
#define MIC_PERIOD_FRAMES       960             /* 20 ms of one 16-bit channel */
#define MIC_PERIOD_BYTES        (MIC_PERIOD_FRAMES * 2)

struct afe_param {
	uint32_t module, param;
	uint16_t size, reserved;
} __attribute__((packed));

static bool
cmd(const char *what, uint8_t service, uint16_t port, uint32_t opcode, const void *payload, uint32_t length, uint32_t wanted,
    struct redwood_apr_answer *answer)
{
	struct redwood_apr_answer local;

	if (answer == NULL) {
		answer = &local;
	}
	if (!redwood_adsp_apr(service, port, 0, opcode, payload, length, APR_WAIT_MS, answer)) {
		SAY("%s (opcode %#x): NO ANSWER\n", what, opcode);
		return false;
	}
	if (answer->opcode == APR_BASIC_RSP_RESULT && answer->words[0] == opcode) {
		SAY("%s: %s (%u)\n", what, answer->words[1] == 0 ? "done" : "REFUSED", answer->words[1]);
		return answer->words[1] == 0 && wanted == 0;
	}
	if (wanted != 0 && answer->opcode == wanted) {
		return true;
	}
	SAY("%s: unexpected answer %#x: %#x %#x\n", what, answer->opcode, answer->words[0], answer->words[1]);
	return false;
}

static bool
afe_param(const char *what, bool service, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	uint8_t packet[16 + sizeof(struct afe_param) + 64];
	struct afe_param *p = (struct afe_param *)(packet + 16);

	bzero(packet, sizeof(packet));
	if (service) {
		*(uint32_t *)packet = (uint32_t)sizeof(*p) + size;
	} else {
		*(uint16_t *)packet = mic_acfg.tx.port_id;
		*(uint16_t *)(packet + 2) = (uint16_t)(sizeof(*p) + size);
	}
	p->module = module;
	p->param = param;
	p->size = size;
	memcpy(packet + 16 + sizeof(*p), data, size);
	return cmd(what, APR_SVC_AFE, 0, service ? AFE_SVC_CMD_SET_PARAM : AFE_PORT_CMD_SET_PARAM_V2, packet,
	           16 + (uint32_t)sizeof(*p) + size, 0, NULL);
}

static bool clock_on, group_on, port_on, mapped, copp_open, stream_open, memory_taken;
static uint32_t map_handle, copp;
static uintptr_t mic_memory;
static uint64_t mic_address;
static volatile uint32_t read_ready, read_errors, reads_done;
static volatile uint32_t read_sizes[MIC_PERIODS];

static bool
mic_events(uint8_t service, __unused uint16_t port, uint32_t opcode, uint32_t token, const uint32_t *payload, uint32_t length)
{
	if (service != APR_SVC_ASM || !(token & READ_TOKEN) || (token & 0x3fffffffu) >= MIC_PERIODS) {
		return false;
	}
	if (opcode == ASM_DATA_EVENT_READ_DONE_V2) {
		if (length < 24 || payload[0] != 0) {
			OSIncrementAtomic((volatile SInt32 *)&read_errors);
		}
		read_sizes[token & 0x3fffffffu] = length >= 24 ? payload[4] : 0;
		OSIncrementAtomic((volatile SInt32 *)&reads_done);
		OSBitOrAtomic(1u << (token & 31), &read_ready);
		return true;
	}
	if (opcode == APR_BASIC_RSP_RESULT) {
		OSIncrementAtomic((volatile SInt32 *)&read_errors);
		read_sizes[token & 0x3fffffffu] = 0;
		OSBitOrAtomic(1u << (token & 31), &read_ready);
		return true;
	}
	return false;
}

static bool
mic_read(unsigned period)
{
	uint64_t a = mic_address + 4096ull * period;
	uint32_t read[5] = { (uint32_t)a, (uint32_t)(a >> 32), map_handle, MIC_PERIOD_BYTES, period };

	return redwood_adsp_apr(APR_SVC_ASM, MIC_STREAM_PORT, READ_TOKEN | period, ASM_DATA_CMD_READ_V2, read, sizeof(read), 0, NULL);
}

static bool
afe_on(void)
{
	const struct nami_audio_port_cfg *tx = &mic_acfg.tx;
	uint32_t rate = tx->rate ? tx->rate : MIC_RATE;
	struct {
		uint32_t version, id, hz;
		uint16_t attribute, root;
		uint32_t enable;
	} __attribute__((packed)) clock = { 1, tx->clk_id, rate * tx->slot_bits * tx->slots, CLOCK_INVERT_COUPLE_NO, 0, 1 };
	struct {
		uint32_t version;
		uint16_t group, reserved;
		uint16_t ports[8];
		uint32_t channels, rate, bits;
		uint16_t slots, slot_bits;
		uint32_t slot_mask;
	} __attribute__((packed)) group = { 1, tx->group_id, 0, { tx->port_id, PORT_INVALID, PORT_INVALID, PORT_INVALID, PORT_INVALID,
		                                                  PORT_INVALID, PORT_INVALID, PORT_INVALID }, tx->slots, rate, tx->slot_bits,
		                            tx->slots, tx->slot_bits, tx->group_slot_mask };
	struct {
		uint16_t group, enable;
	} __attribute__((packed)) enable = { tx->group_id, 1 };
	struct {
		uint32_t version, channels, rate, bits;
		uint16_t data_format, sync_mode, sync_source, slots, data_out, invert_sync, data_delay, slot_bits;
		uint32_t slot_mask;
	} __attribute__((packed)) tdm = { 1, tx->channels, rate, tx->bits, 0, 0, 1, tx->slots, 0, 0, 1, tx->slot_bits, tx->slot_mask };
	struct {
		uint32_t version;
		uint16_t channels, bits;
		uint32_t align;
		uint16_t offsets[8];
	} __attribute__((packed)) mapping = { 1, tx->channels, tx->bits, 0, { 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff } };
	for (unsigned i = 0; i < NAMI_AUDIO_MAX_SLOTS_OFF; i++) {
		mapping.offsets[i] = tx->slot_offsets[i];
	}
	uint16_t start[2] = { tx->port_id, 0 };
	char msg[96];

	/* msm_dai_q6_tdm_prepare()'s order: clock, optional group, port TDM config, slot mapping, device start */
	snprintf(msg, sizeof(msg), "TX TDM bit clock %#x at %u Hz, on", tx->clk_id, clock.hz);
	clock_on = afe_param(msg, true, AFE_MODULE_CLOCK_SET, AFE_PARAM_ID_CLOCK_SET, &clock, sizeof(clock));
	if (!clock_on) {
		return false;
	}
	if (tx->group_enable && tx->group_id != 0) {
		snprintf(msg, sizeof(msg), "group %#x: port %#x, %u slots x %u, mask %#x",
		    tx->group_id, tx->port_id, tx->slots, tx->slot_bits, tx->group_slot_mask);
		group_on = afe_param(msg, true, AFE_MODULE_GROUP_DEVICE, AFE_PARAM_ID_GROUP_DEVICE_TDM_CONFIG, &group, sizeof(group)) &&
		    afe_param("TX group on", true, AFE_MODULE_GROUP_DEVICE, AFE_PARAM_ID_GROUP_DEVICE_ENABLE, &enable, sizeof(enable));
		if (!group_on) {
			return false;
		}
	}
	snprintf(msg, sizeof(msg), "port %#x: %u ch x %u bits in %u x %u, mask %#x",
	    tx->port_id, tx->channels, tx->bits, tx->slots, tx->slot_bits, tx->slot_mask);
	if (!afe_param(msg, false, AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_TDM_CONFIG, &tdm, sizeof(tdm)) ||
	    !afe_param("TX port slot mapping", false, AFE_MODULE_TDM, AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG, &mapping, sizeof(mapping))) {
		return false;
	}
	snprintf(msg, sizeof(msg), "port %#x, started", tx->port_id);
	port_on = cmd(msg, APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0, NULL);
	return port_on;
}

static bool
path_on(void)
{
	const struct nami_audio_port_cfg *tx = &mic_acfg.tx;
	uint32_t rate = tx->rate ? tx->rate : MIC_RATE;
	struct {
		uint16_t pool, regions;
		uint32_t property, low, high, size;
	} __attribute__((packed)) map = { ASM_SHMEM_4K_POOL, 1, 0, 0, 0, MIC_PERIODS * 4096 };
	struct {
		uint16_t flags, mode, endpoint1, endpoint2;
		uint32_t topology;
		uint16_t channels, bits;
		uint32_t rate;
		uint8_t map[8];
	} __attribute__((packed)) open = { 0, ADM_PATH_LIVE_RECORDING, tx->port_id, 0xffff, ADM_TOPOLOGY_NONE, tx->channels, tx->bits, rate,
		                           { PCM_CHANNEL_FC } };
	struct {
		uint32_t mode, endpoint, topology, format;
		uint16_t bits, reserved;
	} __attribute__((packed)) reading = { 0, 0, ASM_TOPOLOGY_NONE, ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2, 16, 0 };
	struct {
		uint32_t param, size, frames_per_buffer, block_size;
		uint16_t channels, bits;
		uint32_t rate;
		uint16_t is_signed, reserved;
		uint8_t map[8];
	} __attribute__((packed)) encoder = { ASM_PARAM_ID_ENCDEC_ENC_CFG_BLK_V2, 28, 0, 20, tx->channels, 16, rate, 1, 0, { PCM_CHANNEL_FC } };
	struct {
		uint32_t matrix, sessions;
		uint16_t session, copps;
		uint16_t copp[2];
	} __attribute__((packed)) route = { ADM_MATRIX_AUDIO_TX, 1, MIC_SESSION, 1, { 0, 0 } };
	struct redwood_apr_answer answer;
	uint32_t bytes = 0;

	if (!redwood_audio_dsp_memory(&mic_memory, &mic_address, &bytes) || bytes < MIC_PERIODS * 4096) {
		SAY("no memory the DSP can see\n");
		return false;
	}
	memory_taken = true;
	map.low = (uint32_t)mic_address;
	map.high = (uint32_t)(mic_address >> 32);
	redwood_adsp_apr_events_second(mic_events);
	if (!cmd("ASM: mic periods mapped", APR_SVC_ASM, 0, ASM_CMD_SHARED_MEM_MAP_REGIONS, &map, sizeof(map),
	    ASM_CMDRSP_SHARED_MEM_MAP_REGIONS, &answer)) {
		return false;
	}
	mapped = true;
	map_handle = answer.words[0];
	SAY("ASM: %u KB at %#llx are the DSP's handle %#x\n", MIC_PERIODS * 4, mic_address, map_handle);
	if (!cmd("ASM: session 2 opened for reading PCM16, no processing", APR_SVC_ASM, MIC_STREAM_PORT, ASM_STREAM_CMD_OPEN_READ_V3,
	    &reading, sizeof(reading), 0, NULL)) {
		return false;
	}
	stream_open = true;
	if (!cmd("ASM: encoder 1 x 16 bits, 48 kHz", APR_SVC_ASM, MIC_STREAM_PORT, ASM_STREAM_CMD_SET_ENCDEC_PARAM, &encoder,
	    sizeof(encoder), 0, NULL)) {
		return false;
	}
	if (!cmd("ADM: device open v5, live recording", APR_SVC_ADM, tx->port_id, ADM_CMD_DEVICE_OPEN_V5, &open,
	    sizeof(open), ADM_CMDRSP_DEVICE_OPEN_V5, &answer) || answer.words[0] != 0) {
		SAY("ADM: device open REFUSED (%#x)\n", answer.words[0]);
		return false;
	}
	copp_open = true;
	copp = answer.words[1] & 0xffff;
	route.copp[0] = (uint16_t)copp;
	SAY("ADM: COPP %u open\n", copp);
	return cmd("ADM: COPP routed to session 2", APR_SVC_ADM, 0, ADM_CMD_MATRIX_MAP_ROUTINGS_V5, &route, sizeof(route), 0, NULL);
}

static void
dsp_off(void)
{
	const struct nami_audio_port_cfg *tx = &mic_acfg.tx;
	uint32_t rate = tx->rate ? tx->rate : MIC_RATE;
	uint16_t stop[2] = { tx->port_id, 0 };
	struct {
		uint32_t version, id, hz;
		uint16_t attribute, root;
		uint32_t enable;
	} __attribute__((packed)) clock = { 1, tx->clk_id, rate * tx->slot_bits * tx->slots, CLOCK_INVERT_COUPLE_NO, 0, 0 };
	struct {
		uint16_t group, enable;
	} __attribute__((packed)) disable = { tx->group_id, 0 };

	if (stream_open) {
		(void)cmd("ASM: session 2 closed", APR_SVC_ASM, MIC_STREAM_PORT, ASM_STREAM_CMD_CLOSE, NULL, 0, 0, NULL);
		stream_open = false;
	}
	if (copp_open) {
		(void)cmd("ADM: COPP closed", APR_SVC_ADM, (uint16_t)copp, ADM_CMD_DEVICE_CLOSE_V5, NULL, 0, 0, NULL);
		copp_open = false;
	}
	if (port_on) {
		(void)cmd("TX port stopped", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_STOP, stop, sizeof(stop), 0, NULL);
		port_on = false;
	}
	if (group_on) {
		(void)afe_param("TX group off", true, AFE_MODULE_GROUP_DEVICE, AFE_PARAM_ID_GROUP_DEVICE_ENABLE, &disable,
		    sizeof(disable));
		group_on = false;
	}
	if (clock_on) {
		(void)afe_param("TX TDM bit clock, off", true, AFE_MODULE_CLOCK_SET, AFE_PARAM_ID_CLOCK_SET, &clock, sizeof(clock));
		clock_on = false;
	}
	if (mapped) {
		(void)cmd("ASM: mic periods unmapped", APR_SVC_ASM, 0, ASM_CMD_SHARED_MEM_UNMAP_REGIONS, &map_handle, sizeof(map_handle),
		    0, NULL);
		mapped = false;
	}
	redwood_adsp_apr_events_second(NULL);
	if (memory_taken) {
		redwood_audio_dsp_memory_put();
		memory_taken = false;
	}
}

/* ---- the ring, /dev/redwood-mic (HackiOS redwood_mic.c's mic=4 device) --------------------------------------------- */

#define RING_FRAMES             16384           /* 341 ms; a power of two */
#define RING_KEEP               1920            /* 40 ms: how far behind the DSP a reader is kept */
#define RING_MOST               4800            /* more than 100 ms waiting: the oldest is skipped */

static int16_t ring[RING_FRAMES];
static volatile uint64_t ring_written;
static uint64_t ring_read, ring_skipped, ring_dry;
static bool ring_primed;
static volatile uint32_t mic_dev_open_flag;     /* 0/1: /dev/redwood-mic (d_close runs once on last close) */
static volatile uint32_t mic_kernel_wants;      /* refcount: sweet_mic_kernel_start/stop (SweetAudio2) */
static volatile uint64_t ios_closed_us;

static inline bool
mic_ios_wants(void)
{
	return __atomic_load_n(&mic_dev_open_flag, __ATOMIC_ACQUIRE) != 0 ||
	       __atomic_load_n(&mic_kernel_wants, __ATOMIC_ACQUIRE) != 0;
}
static volatile bool stopping, record_wanted, running;
static volatile bool voice_wants;               /* 1065: a call holds the path up (kern.sweet_voice, sweet_voice.c) */

/* 1086: the ADC gain wanted now: micgain, moved by kern.sweet_voice_gain_tx while a call holds the path */
static uint32_t
gain_wanted(void)
{
	int g = (int)mic_gain + (voice_wants ? (voice_gain_db * 4 + (voice_gain_db < 0 ? -1 : 1)) / 3 : 0);

	return g < 0 ? 0 : g > 63 ? 63 : (uint32_t)g;
}

/* on the mic thread only (external codec bus belongs to this thread) */
static void
gain_apply(void)
{
	const struct nami_mic_codec_ops *mc = mic_needs_codec() ? nami_audio_mic_codec() : NULL;
	uint32_t g = gain_wanted();

	if (!mc || !mc->set_gain || g == gain_applied) {
		return;
	}
	if (!mc->set_gain(g)) {
		SAY("ADC1 gain %u -> %u: FAILED\n", gain_applied, g);
		gain_applied = 0xffffffffu;     /* tried again at the next period */
		return;
	}
	SAY("ADC1 gain %u -> %u (%s)\n", gain_applied == 0xffffffffu ? 0 : gain_applied, g,
	    voice_wants ? "nami.audio.voice_gain_tx" : "micgain");
	gain_applied = g;
}
static uint32_t record_secs;
static int mic_wake;
static LCK_GRP_DECLARE(mic_lock_group, "sweet-mic");
static LCK_MTX_DECLARE(read_lock, &mic_lock_group);

static void
ring_put(const int16_t *samples, uint32_t count)
{
	uint64_t at = ring_written;

	for (uint32_t i = 0; i < count; i++) {
		ring[(at + i) % RING_FRAMES] = samples[i];
	}
	__atomic_store_n(&ring_written, at + count, __ATOMIC_RELEASE);
}

/*
 * 1090: the voice proxy (sweet_vproxy.c) reads the ring with a cursor of its own, never waiting and never moving
 * /dev/redwood-mic's: count samples from `from' if they are all there and not yet overwritten (false otherwise);
 * *written = the ring's write position either way.
 */
bool
redwood_mic_voice_peek(uint64_t from, int16_t *out, uint32_t count, uint64_t *written)
{
	uint64_t w = __atomic_load_n(&ring_written, __ATOMIC_ACQUIRE);

	*written = w;
	if (from + count > w || w - from > RING_FRAMES - 2 * MIC_PERIOD_FRAMES) {
		return false;
	}
	for (uint32_t i = 0; i < count; i++) {
		out[i] = ring[(from + i) % RING_FRAMES];
	}
	return true;
}

static int
mic_dev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint64_t written, avail, want;
	int error = 0;

	if (uio_resid(uio) < 2) {
		return 0;
	}
	lck_mtx_lock(&read_lock);
	written = __atomic_load_n(&ring_written, __ATOMIC_ACQUIRE);
	want = (uint64_t)uio_resid(uio) / 2;
	avail = written - ring_read;
	if (avail > RING_MOST) {
		ring_skipped += avail - RING_KEEP;
		ring_read = written - RING_KEEP;
		avail = RING_KEEP;
	}
	if (!ring_primed) {
		if (avail < RING_KEEP) {
			lck_mtx_unlock(&read_lock);
			return 0;
		}
		ring_primed = true;
	}
	if (avail < want) {
		ring_dry++;
		ring_primed = false;
	}
	while (want > 0 && avail > 0 && error == 0) {
		uint64_t at = ring_read % RING_FRAMES, n = want < avail ? want : avail;

		n = n < RING_FRAMES - at ? n : RING_FRAMES - at;
		error = uiomove((caddr_t)&ring[at], (int)(n * 2), uio);
		ring_read += n;
		want -= n;
		avail -= n;
	}
	lck_mtx_unlock(&read_lock);
	return error;
}

static int
mic_dev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	__atomic_store_n(&mic_dev_open_flag, 1u, __ATOMIC_RELEASE);
	thread_wakeup(&mic_wake);
	return 0;
}

static int
mic_dev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	__atomic_store_n(&mic_dev_open_flag, 0u, __ATOMIC_RELEASE);
	if (!mic_ios_wants()) {
		ios_closed_us = now_us();
	}
	return 0;
}


/* ---- KMV-09: kernel-internal bridge for SweetAudio2.cpp (Codec input) ---- */
void
sweet_mic_kernel_start(void)
{
	__atomic_fetch_add(&mic_kernel_wants, 1u, __ATOMIC_ACQ_REL);
	thread_wakeup(&mic_wake);
}

void
sweet_mic_kernel_stop(void)
{
	uint32_t cur = __atomic_load_n(&mic_kernel_wants, __ATOMIC_RELAXED);
	while (cur > 0 && !__atomic_compare_exchange_n(&mic_kernel_wants, &cur, cur - 1u, false,
	    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
	}
	if (!mic_ios_wants()) {
		ios_closed_us = now_us();
	}
}

uint32_t
sweet_mic_kernel_read(int16_t *out, uint32_t frames)
{
	uint64_t written, avail, want;
	uint32_t copied = 0;

	if (out == NULL || frames == 0 || !running) {
		return 0;
	}
	lck_mtx_lock(&read_lock);
	written = __atomic_load_n(&ring_written, __ATOMIC_ACQUIRE);
	want = frames;
	avail = written - ring_read;
	if (avail > RING_MOST) {
		ring_skipped += avail - RING_KEEP;
		ring_read = written - RING_KEEP;
		avail = RING_KEEP;
	}
	if (!ring_primed) {
		if (avail < RING_KEEP) {
			lck_mtx_unlock(&read_lock);
			return 0;
		}
		ring_primed = true;
	}
	if (avail < want) {
		ring_dry++;
		ring_primed = false;
	}
	while (want > 0 && avail > 0) {
		uint64_t at = ring_read % RING_FRAMES;
		uint64_t n = want < avail ? want : avail;
		n = n < RING_FRAMES - at ? n : RING_FRAMES - at;
		memcpy(out + copied, &ring[at], (size_t)(n * sizeof(int16_t)));
		ring_read += n;
		copied += (uint32_t)n;
		want -= n;
		avail -= n;
	}
	lck_mtx_unlock(&read_lock);
	return copied;
}

static const struct cdevsw mic_cdevsw = {
	.d_open = mic_dev_open, .d_close = mic_dev_close, .d_read = mic_dev_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_reserved_1 = eno_getc, .d_reserved_2 = eno_putc, .d_type = 0
};

/* ---- listening ------------------------------------------------------------------------------------------------------ */

static uint64_t rec_pa;                         /* poke `a mic`: GPU-pool memory, fetched with files read /dev/pmem */
static vm_offset_t rec_va;
static uint32_t rec_bytes, rec_at;
static bool path_is_up, path_broken;
static uint64_t path_ups;

static void
path_down(void)
{
	const struct nami_mic_codec_ops *mc = mic_needs_codec() ? nami_audio_mic_codec() : NULL;
	if (mc && mc->power_off) {
		mc->power_off();
	}
	dsp_off();
	pins_off();
	path_is_up = false;
	SAY("mic path down (ring: %llu frames skipped, %llu short reads)\n", ring_skipped, ring_dry);
}

static bool
path_up(void)
{
	uint32_t run[3] = { 0, 0, 0 };

	if (!mic_ensure_cfg()) {
		return false;
	}
	const struct nami_mic_codec_ops *mc = NULL;
	if (mic_needs_codec()) {
		mc = nami_audio_mic_codec();
		if (mc == NULL || mc->init == NULL) {
			SAY("board requests mic codec \"%s\" but no codec driver registered\n", mic_acfg.mic_codec);
			return false;
		}
		if (!mc->init(mic_gain)) {
			return false;
		}
		gain_applied = mic_gain;
	}
	pins_on();
	if (!path_on() || !afe_on() || (mc && mc->power_on && !mc->power_on())) {
		path_down();
		return false;
	}
	read_ready = 0;
	reads_done = read_errors = 0;
	if (!cmd("ASM: session 2, run", APR_SVC_ASM, MIC_STREAM_PORT, ASM_SESSION_CMD_RUN_V2, run, sizeof(run), 0, NULL)) {
		path_down();
		return false;
	}
	for (unsigned p = 0; p < MIC_PERIODS; p++) {
		if (!mic_read(p)) {
			SAY("a READ could not be sent\n");
			path_down();
			return false;
		}
	}
	path_is_up = true;
	path_ups++;
	SAY("MIC PATH UP (%llu): port %#x -> COPP %u -> ASM session 2, %u reads of 20 ms queued (codec=%s)\n",
	    path_ups, mic_acfg.tx.port_id, copp, MIC_PERIODS, mc ? mc->name : "none");
	return true;
}

/* 20 log10(rms / 32768) in tenths of a dB, roughly (6 dB a halving) */
static int
dbfs10(uint64_t squares, uint32_t frames)
{
	uint64_t ms = frames ? squares / frames : 0;
	uint32_t rms = 0, r;
	int tenths = 0;

	while ((uint64_t)(rms + 1) * (rms + 1) <= ms) {
		rms++;
	}
	if (rms == 0) {
		return -999;
	}
	for (r = rms; r < 16384; r *= 2) {
		tenths -= 60;
	}
	return tenths - (int)((32768 - r) * 60 / 16384);
}

/* The stream read while it is wanted (iOS has the device open, or 3 s after; or a recording runs). */
static void
listen(void)
{
	unsigned next = 0;
	uint32_t frames = 0, peak = 0, seconds = 0, empty = 0;
	uint64_t squares = 0, began = now_us();

	while (!stopping) {
		uint64_t now = now_us();
		bool wanted = mic_ios_wants() || now - ios_closed_us < 3000000ull || record_wanted || voice_wants;

		if (!wanted) {
			break;
		}
		if (!(read_ready & (1u << next))) {
			if (reads_done == 0 && now - began > 1500000ull) {
				SAY("NO READ HAS COME BACK in 1.5 s: the path is given up until the next open\n");
				path_broken = true;
				break;
			}
			sleep_ms(4);
			continue;
		}
		OSBitAndAtomic(~(1u << next), &read_ready);
		gain_apply();   /* 1086 */
		{
			int16_t *samples = (int16_t *)(mic_memory + 4096u * next);
			uint32_t got = read_sizes[next] / 2;

			got = got > MIC_PERIOD_FRAMES ? MIC_PERIOD_FRAMES : got;
			empty += got == 0;
			for (uint32_t i = 0; i < got; i++) {
				int32_t v = samples[i];
				uint32_t a = (uint32_t)(v < 0 ? -v : v);

				squares += (uint64_t)((int64_t)v * v);
				peak = a > peak ? a : peak;
			}
			frames += got;
			ring_put(samples, got);
			if (record_wanted && rec_va != 0) {
				uint32_t n = got * 2 < rec_bytes - rec_at ? got * 2 : rec_bytes - rec_at;

				memcpy((void *)(rec_va + rec_at), samples, n);
				rec_at += n;
				if (rec_at >= rec_bytes) {
					__asm__ volatile ("dsb sy" ::: "memory");
					SAY("recording done: %u s, %u bytes of S16LE mono 48 kHz at PA %#llx\n", record_secs, rec_bytes, rec_pa);
					SAY("files read /dev/pmem 0x%llx %u\n", rec_pa, rec_bytes);
					record_wanted = false;
				}
			}
		}
		(void)mic_read(next);
		next = (next + 1) % MIC_PERIODS;
		if (frames >= MIC_RATE) {
			int d = dbfs10(squares, frames);

			seconds++;
			if (seconds <= 3 || seconds % 30 == 0) {
				SAY("second %u: %u frames (%u empty periods), level %d.%d dBFS, peak %u; reads %u, errors %u\n", seconds, frames,
				    empty, d / 10, (d < 0 ? -d : d) % 10, peak, reads_done, read_errors);
			}
			frames = peak = empty = 0;
			squares = 0;
		}
	}
}

static void
mic_thread(__unused void *parameter, __unused wait_result_t result)
{
	while (!stopping) {
		if (!mic_ios_wants() && !record_wanted && !voice_wants) {
			assert_wait_timeout((event_t)&mic_wake, THREAD_UNINT, 500, NSEC_PER_MSEC);
			thread_block(THREAD_CONTINUE_NULL);
			continue;
		}
		if (path_broken && !record_wanted) {
			/* (given up until the reader closes and opens again) */
			while ((mic_ios_wants() || voice_wants) && !stopping && !record_wanted) {
				sleep_ms(100);
			}
			path_broken = false;
			continue;
		}
		SAY("%s: the mic path comes up\n", record_wanted ? "recording" : voice_wants ? "a call (kern.sweet_voice)" :
		    "iOS opened /dev/redwood-mic");
		if (!path_up()) {
			SAY("THE MIC PATH DID NOT COME UP\n");
			path_broken = true;
			record_wanted = false;
			continue;
		}
		listen();
		path_down();
		record_wanted = false;
	}
	running = false;
	thread_terminate(current_thread());
}

int
sweet_mic_cmd(uint32_t seconds)
{
	if (!running) {
		SAY("mic: needs mic=1 (and adsp=1)\n");
		return -1;
	}
	if (record_wanted) {
		SAY("mic: a recording is running\n");
		return -1;
	}
	seconds = seconds == 0 ? 3 : seconds > 10 ? 10 : seconds;
	if (rec_va == 0) {
		rec_bytes = 10 * MIC_RATE * 2;
		if (nami_gpu_pool_alloc(rec_bytes, &rec_pa) != 0 || rec_pa + rec_bytes > 0x100000000ull ||
		    (rec_va = nami_kpi_io_map(rec_pa, rec_bytes, NAMI_IO_MAP_WCOMB)) == 0) {
			SAY("mic: no memory for the recording\n");
			rec_va = 0;
			return -1;
		}
	}
	record_secs = seconds;
	rec_bytes = seconds * MIC_RATE * 2;
	rec_at = 0;
	record_wanted = true;
	thread_wakeup(&mic_wake);
	SAY("mic: recording %u s into PA %#llx (%u bytes)\n", seconds, rec_pa, rec_bytes);
	return 0;
}

void
sweet_mic_status(void)
{
	const struct nami_mic_codec_ops *mc = mic_needs_codec() ? nami_audio_mic_codec() : NULL;
	const char *cvar = (mc && mc->variant) ? mc->variant() : "none";
	SAY("status: %s, path %s%s, %llu ups; iOS %s; codec %s; reads %u (errors %u); ring %llu written, %llu read\n",
	    running ? "mic=1" : "off", path_is_up ? "UP" : "down", path_broken ? " (broken)" : "", path_ups,
	    mic_ios_wants() ? "reading" : "-", cvar, reads_done, read_errors,
	    ring_written, ring_read);
}

/*
 * 1065: a call holds the microphones' path up as an open /dev/redwood-mic does (the DSP's voice processor takes port
 * 0x9001's samples next to our record session; the ring just runs on). Released: down 3 s later unless iOS reads.
 */
void
redwood_mic_voice_gain(int db)
{
	voice_gain_db = db;     /* the mic thread applies it (gain_apply()) */
}

bool
redwood_mic_voice_hold(bool on, uint32_t wait_ms)
{
	if (!running) {
		SAY("voice: no mic path (needs mic=1)\n");
		return false;
	}
	if (!on) {
		if (voice_wants) {
			voice_wants = false;
			ios_closed_us = now_us();
			SAY("voice: released by the call\n");
		}
		return false;
	}
	if (!voice_wants) {
		voice_wants = true;
		path_broken = false;
		thread_wakeup(&mic_wake);
		SAY("voice: held by a call\n");
	}
	for (uint32_t ms = 0; !path_is_up && ms < wait_ms; ms += 10) {
		sleep_ms(10);
	}
	return path_is_up;
}

void
redwood_mic_dsp_up(void)
{
	uint32_t on = 0;
	int major;
	thread_t thread;

	if (!PE_parse_boot_argn("mic", &on, sizeof(on)) || on == 0) {
		return;
	}
	if (!mic_ensure_cfg()) {
		return;
	}
	PE_parse_boot_argn("micgain", &mic_gain, sizeof(mic_gain));
	mic_gain = mic_gain > 63 ? 63 : mic_gain;
	major = cdevsw_add(-1, &mic_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "redwood-mic") == NULL) {
		SAY("/dev/redwood-mic cannot be made (%d)\n", major);
		return;
	}
	running = true;
	if (kernel_thread_start(mic_thread, NULL, &thread) != KERN_SUCCESS) {
		running = false;
		SAY("no thread\n");
		return;
	}
	thread_deallocate(thread);
	SAY("mic=1: /dev/redwood-mic ready (major %d); the path comes up while it is open; ADC1 gain %u\n", major, mic_gain);
}

void
redwood_mic_dsp_down(void)
{
	if (!running) {
		return;
	}
	stopping = true;
	thread_wakeup(&mic_wake);
	for (unsigned ms = 0; ms < 3000 && running; ms++) {
		sleep_ms(1);
	}
	if (path_is_up) {
		path_down();
	}
}

#include "nami_startup.h"

static const struct nami_mic_ops sweet_mic_ops = {
	NAMI_OPS_INIT(NAMI_MIC_OPS_ABI_VERSION, struct nami_mic_ops),
	.start = sweet_mic_kernel_start,
	.stop  = sweet_mic_kernel_stop,
	.read  = sweet_mic_kernel_read,
};

static void
sweet_mic_register_hooks(void)
{
	nami_audio_register_mic(&sweet_mic_ops);
}
NAMI_STARTUP_ENTRY(125, "mic_hooks", sweet_mic_register_hooks);
#endif /* ARM64_BOARD_CONFIG_NAMI */
