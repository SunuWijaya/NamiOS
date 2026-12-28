/*
 * nami_fbcon.c — NamiOS early framebuffer serial console (iso_font rendering,
 * scrolling, quiet-boot suppression except on panic) extracted out of
 * pexpert/arm/pe_serial.c (SYS-42).
 */
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stdbool.h>
#include <stdint.h>
#include <kern/debug.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <arm64/sweet_early.h>
#include <arm64/nami_fbcon.h>

extern unsigned char iso_font[256 * 16];

#define FBCON_SCALE     2
#define FBCON_FG        0xffffffffu
#define FBCON_BG        0xff000000u

static volatile uint32_t *fbcon_base;
static uint32_t fbcon_width, fbcon_height, fbcon_stride;
static uint32_t fbcon_cols, fbcon_rows, fbcon_col, fbcon_row;

static void
fbcon_clear_row(uint32_t row)
{
	for (uint32_t y = row * 16 * FBCON_SCALE; y < (row + 1) * 16 * FBCON_SCALE; y++) {
		volatile uint32_t *line = fbcon_base + y * (fbcon_stride / 4);
		for (uint32_t x = 0; x < fbcon_width; x++) {
			line[x] = FBCON_BG;
		}
	}
}

static void
fbcon_newline(void)
{
	fbcon_col = 0;
	fbcon_row = (fbcon_row + 1) % fbcon_rows;
	fbcon_clear_row(fbcon_row);
	fbcon_clear_row((fbcon_row + 1) % fbcon_rows);
}

void
nami_fbcon_init(void)
{
	fbcon_cols = fbcon_width / (8 * FBCON_SCALE);
	fbcon_rows = fbcon_height / (16 * FBCON_SCALE);
	fbcon_col = fbcon_row = 0;
	if (sweet_quiet && !panic_active()) {
		return;                         /* KRN-16: the shim's boot screen stays */
	}
	for (uint32_t r = 0; r < fbcon_rows; r++) {
		fbcon_clear_row(r);
	}
}

unsigned int
nami_fbcon_transmit_ready(void)
{
	return 1;
}

void
nami_fbcon_transmit_data(uint8_t c)
{
	static bool cleared;

	if (sweet_quiet) {
		if (!panic_active()) {
			return;                 /* the klog has it already (sweet_log_append) */
		}
		if (!cleared) {
			cleared = true;
			nami_fbcon_init();
		}
	}
	if (c == '\r') {
		fbcon_col = 0;
		return;
	}
	if (c == '\n') {
		fbcon_newline();
		return;
	}
	if (fbcon_col >= fbcon_cols) {
		fbcon_newline();
	}
	const unsigned char *glyph = iso_font + c * 16;
	uint32_t x0 = fbcon_col * 8 * FBCON_SCALE, y0 = fbcon_row * 16 * FBCON_SCALE;
	for (uint32_t gy = 0; gy < 16; gy++) {
		for (uint32_t sy = 0; sy < FBCON_SCALE; sy++) {
			volatile uint32_t *line = fbcon_base + (y0 + gy * FBCON_SCALE + sy) * (fbcon_stride / 4) + x0;
			for (uint32_t gx = 0; gx < 8; gx++) {
				uint32_t px = (glyph[gy] & (1u << gx)) ? FBCON_FG : FBCON_BG;
				for (uint32_t sx = 0; sx < FBCON_SCALE; sx++) {
					line[gx * FBCON_SCALE + sx] = px;
				}
			}
		}
	}
	fbcon_col++;
}

unsigned int
nami_fbcon_receive_ready(void)
{
	return 0;
}

uint8_t
nami_fbcon_receive_data(void)
{
	return 0;
}

bool
nami_fbcon_probe(void)
{
	DTEntry entry;
	uint64_t const *reg;
	uint32_t const *val;
	unsigned int size;

	if ((SecureDTFindEntry("name", "nami-fbcon", &entry) != kSuccess &&
	    SecureDTFindEntry("name", "sweet-fbcon", &entry) != kSuccess) ||
	    SecureDTGetProperty(entry, "reg", (void const **)&reg, &size) != kSuccess || size < 16) {
		return false;
	}
	if (SecureDTGetProperty(entry, "width", (void const **)&val, &size) == kSuccess && size >= sizeof(uint32_t)) {
		fbcon_width = *val;
	}
	if (SecureDTGetProperty(entry, "height", (void const **)&val, &size) == kSuccess && size >= sizeof(uint32_t)) {
		fbcon_height = *val;
	}
	if (SecureDTGetProperty(entry, "stride", (void const **)&val, &size) == kSuccess && size >= sizeof(uint32_t)) {
		fbcon_stride = *val;
	}
	if (fbcon_width < 8 * FBCON_SCALE || fbcon_height < 16 * FBCON_SCALE ||
	    fbcon_stride < (uint64_t)fbcon_width * 4 || (uint64_t)fbcon_height * fbcon_stride > reg[1]) {
		return false;
	}
	sweet_early_mark(17, "fbcon config read; mapping");
	fbcon_base = (volatile uint32_t *)ml_io_map_wcomb(reg[0], reg[1]);
	sweet_early_mark(18, "fbcon mapping returned");
	return fbcon_base != NULL;
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
