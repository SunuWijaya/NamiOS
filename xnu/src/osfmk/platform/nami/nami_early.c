/*
 * Bootstrap early-boot framebuffer console. No allocation, locks, ADT parsing or
 * per-CPU state: panic() can reach this before a current thread exists.
 * start.s maps the splash framebuffer (from boot_args.Video) VA=PA as Device-GRE
 * memory (aligned 32-bit stores only).
 * arm_vm_init installs a reserved kernel VA alias before removing TTBR0;
 * retain this console until the normal framebuffer serial console is ready.
 */
#include <arm64/sweet_early.h>

#if defined(SWEET)
#include <stdint.h>
#include <kern/misc_protos.h>
#include <pexpert/arm64/boot.h>
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <pexpert/arm64/nami_board.h>
#endif

static volatile uint32_t *early_fb;
static unsigned int early_width, early_height, early_stride_px;
static unsigned int early_rows, early_cols;

#define EARLY_SCALE 2u
#define EARLY_CELL_W (8u * EARLY_SCALE)
#define EARLY_CELL_H (16u * EARLY_SCALE)

extern unsigned char iso_font[256 * 16];

/* Initialized data must remain writable until disable, including panics. */
static unsigned int early_row, early_col;
static unsigned int early_started, early_disabled, early_panicking;

/* KRN-16: the shim asked for a clean boot screen (kBootFlagsSweetQuiet). Panics are drawn all the same. */
int sweet_quiet = 0;

void
sweet_early_set_quiet(uint64_t boot_flags)
{
	sweet_quiet = (boot_flags & kBootFlagsSweetQuiet) != 0;
}

void
sweet_early_init(const boot_args *args)
{
	if (args == NULL) {
		early_disabled = 1;
		return;
	}
	sweet_early_set_quiet(args->bootFlags);
	uint64_t base = args->Video.v_baseAddr;
	uint64_t width = args->Video.v_width;
	uint64_t height = args->Video.v_height;
	uint64_t rowbytes = args->Video.v_rowBytes;
	if (base == 0 || width < EARLY_CELL_W || height < (32u + EARLY_CELL_H) ||
	    rowbytes < width * 4u || (rowbytes & 3u) != 0) {
		early_fb = NULL;
		early_disabled = 1;
		return;
	}
	early_fb = (volatile uint32_t *)(uintptr_t)base;
	early_width = (unsigned int)width;
	early_height = (unsigned int)height;
	early_stride_px = (unsigned int)(rowbytes / 4u);
	early_rows = (early_height - 32u) / EARLY_CELL_H;
	early_cols = early_width / EARLY_CELL_W;
	if (early_rows == 0 || early_cols == 0) {
		early_fb = NULL;
		early_disabled = 1;
	}
}

static void
sweet_early_clear_row(void)
{
	for (unsigned int y = 0; y < EARLY_CELL_H; y++) {
		volatile uint32_t *line = early_fb + (early_row * EARLY_CELL_H + y) * early_stride_px;
		for (unsigned int x = 0; x < early_width; x++) {
			line[x] = 0xff000000u;
		}
	}
}

void
sweet_early_putc(char c)
{
	if (early_disabled || early_fb == NULL || early_rows == 0 || early_cols == 0) {
		return;
	}
	if (!early_started) {
		early_started = 1;
		sweet_early_clear_row();
	}
	if (c == '\r') {
		early_col = 0;
		return;
	}
	if (c == '\n' || early_col == early_cols) {
		early_col = 0;
		early_row = (early_row + 1) % early_rows;
		sweet_early_clear_row();
		if (c == '\n') {
			return;
		}
	}
	const unsigned char *glyph = iso_font + (unsigned char)c * 16;
	for (unsigned int gy = 0; gy < 16; gy++) {
		for (unsigned int sy = 0; sy < EARLY_SCALE; sy++) {
			volatile uint32_t *line = early_fb +
			    (early_row * EARLY_CELL_H + gy * EARLY_SCALE + sy) * early_stride_px +
			    early_col * EARLY_CELL_W;
			for (unsigned int gx = 0; gx < 8; gx++) {
				uint32_t pixel = (glyph[gy] & (1u << gx)) ? 0xffffffffu : 0xff000000u;
				for (unsigned int sx = 0; sx < EARLY_SCALE; sx++) {
					line[gx * EARLY_SCALE + sx] = pixel;
				}
			}
		}
	}
	early_col++;
}

static void
sweet_early_string(const char *s)
{
	while (*s) {
		sweet_early_putc(*s++);
	}
}

void
sweet_early_mark(unsigned int stage, const char *label)
{
	if (early_disabled || early_fb == NULL || sweet_quiet || stage > 20) {
		return;
	}
	if ((stage + 1u) * 48u <= early_width && early_height >= 32u) {
		uint32_t color = 0xff00ff00u | ((stage & 7u) * 32u << 16);
		for (unsigned int y = early_height - 32u; y < early_height; y++) {
			for (unsigned int x = stage * 48u; x < (stage + 1u) * 48u; x++) {
				early_fb[y * early_stride_px + x] = color;
			}
		}
		__asm__ volatile("dsb sy" ::: "memory");
	}
	sweet_early_string("SWEET EARLY ");
	if (stage >= 10) {
		sweet_early_putc((char)('0' + stage / 10));
	}
	sweet_early_putc((char)('0' + stage % 10));
	sweet_early_string(": ");
	sweet_early_string(label);
	sweet_early_putc('\n');
}

void
sweet_early_panic(const char *fmt, va_list *args)
{
	if (early_disabled || early_fb == NULL || early_panicking) {
		return;
	}
	early_panicking = 1;
	sweet_early_string("\nSWEET EARLY PANIC: ");
	va_list copy;
	va_copy(copy, *args);
	_doprnt(fmt, &copy, sweet_early_putc, 16);
	va_end(copy);
	sweet_early_putc('\n');
	__asm__ volatile("dsb sy" ::: "memory");
}

void
sweet_early_relocate(uint64_t base)
{
	if (early_disabled || early_fb == NULL || base == 0) {
		return;
	}
	sweet_early_mark(8, "leaving bootstrap TTBR0");
	early_fb = (volatile uint32_t *)(uintptr_t)base;
	__asm__ volatile("dsb sy" ::: "memory");
	sweet_early_mark(9, "kernel framebuffer VA live");
}

void
sweet_early_disable(void)
{
	early_disabled = 1;
	__asm__ volatile("dsb sy" ::: "memory");
}

int
nami_resolve_cpu_cluster_type(int dt_cluster_type, uint64_t phys_id, uint32_t cpu_id,
    uint32_t amp_on, int ampp_present, uint32_t amp_first_p)
{
	int cluster_type = dt_cluster_type;
	if (!amp_on) {
		cluster_type = 0;
	} else if (ampp_present) {
		cluster_type = (cpu_id >= amp_first_p) ? 'P' : 'E';
	} else if (cluster_type != 'E' && cluster_type != 'P' && cluster_type != 'M') {
#if defined(ARM64_BOARD_CONFIG_NAMI)
		int fdt_ct = nami_board_cpu_cluster_type(phys_id, cpu_id);
		cluster_type = (fdt_ct >= 0) ? fdt_ct : 0;
#else
		(void)phys_id;
		cluster_type = 0;
#endif
	}
#if !HAS_MCORE
	if (cluster_type == 'M') {
		cluster_type = 'P';
	}
#endif
	return cluster_type;
}

uint32_t
nami_resolve_phys_cluster_id(uint32_t default_id, uint64_t phys_id, uint32_t cpu_id,
    uint32_t amp_on, int ampp_present, uint32_t max_phy_id)
{
	uint32_t phys_cluster_id = default_id;
#if defined(ARM64_BOARD_CONFIG_NAMI) && (MAX_CPU_CLUSTERS > 2)
	if (amp_on && !ampp_present) {
		int tier = nami_board_cpu_tier_index(phys_id, cpu_id);
		if (tier >= 0) {
			phys_cluster_id = (uint32_t)tier;
			if (phys_cluster_id > max_phy_id) {
				phys_cluster_id = max_phy_id;
			}
		}
	}
#else
	(void)phys_id;
	(void)cpu_id;
	(void)amp_on;
	(void)ampp_present;
	(void)max_phy_id;
#endif
	return phys_cluster_id;
}
#endif /* SWEET */
