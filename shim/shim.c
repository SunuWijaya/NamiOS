/*
 * Generic FDT-driven ARM64 NamiOS boot shim.
 *
 * The bootloader enters here at EL1 with MMU/caches off and x0 = live Linux
 * FDT. Every Qualcomm/platform hardware probe (MDSS/SDE, SPMI PMIC arbiter,
 * UFSHCI, MSM watchdog, IMEM restart reason, PS_HOLD, GICv3, PMIC vol-up key)
 * is strictly opt-in via live FDT discovery — never touching hardcoded
 * physical addresses on unknown/non-Qualcomm boards.
 *
 * With an XNU payload in the ramdisk (tools/mkpayload.py) the shim boots it;
 * without one it runs the hardware probe, writes the log to UFS scratch if
 * available, and resets cleanly via PSCI_SYSTEM_RESET.
 */
#include <stdint.h>
#include "bootscreen.h"
#include "console.h"
#include "fdt.h"
#include "loader.h"
#include "ramlog.h"
#include "log.h"
#include "sde.h"
#include "showlog.h"
#include "diag.h"
#include "disptest.h"
#include "gpuprobe.h"
#include "smmuprobe.h"
#include "spmi.h"
#include "ufs.h"
#include "util.h"

#define RESTART_BOOTLOADER	0x77665500U
#define PON_SOFT_RB_SPARE	0x88f		/* PMIC PON soft reboot spare, reason in [7:1] */
#define PON_REASON_BOOTLOADER	0x02
#define PON_PS_HOLD_RESET_CTL	0x85a		/* [3:0] type */
#define PON_PS_HOLD_RESET_CTL2	0x85b		/* [7] enable */
#define PON_RESET_EN		0x80
#define PON_HARD_RESET		0x7
#define WDT_HZ			32765

#define PSCI_VERSION		0x84000000UL
#define PSCI_CPU_ON		0xc4000003UL
#define PSCI_SYSTEM_RESET	0x84000009UL
#define PSCI_FEATURES		0x8400000aUL
#define PSCI_SYSTEM_SUSPEND	0xc400000eUL
#define PSCI_SYSTEM_RESET2	0xc4000012UL
#define SMCCC_VERSION		0x80000000UL

#define ERROR_SHOW_MS		10000	/* below the watchdog's 30 s */
#define FDT_MAX_BYTES		(8U * 1024U * 1024U)
#define APPENDED_DTB_SCAN_BYTES	(64U * 1024U)	/* alignment slack after _end */

extern char _head[], _end[];

struct shim_hw {
	char model[128];
	char compat[256];
	uint32_t compat_len;

	struct fdt_mem_region mem[FDT_MAX_MEM_REGIONS];
	int n_mem;

	uint64_t mdp_base;
	uint64_t ufs_base;
	uint64_t wdt_base;
	uint64_t imem_reason;
	uint64_t pshold_base;

	int has_spmi;
	struct fdt_spmi_info spmi;

	int has_gic;
	struct fdt_gic_info gic;

	int has_splash;
	uint64_t splash_base, splash_size;

	int has_simple_fb;
	struct fdt_fb_info simple_fb;

	int has_volup;
	struct fdt_volup_info volup;
};

static struct shim_hw hw;
static int ufs_ok;
static int spmi_ok;
static int verbose;		/* volume up held: log and XNU console on screen */
static volatile int in_exception;

static void fdt_discover_hw(uintptr_t dtb)
{
	vzero(&hw, sizeof(hw));
	if (!fdt_totalsize(dtb, FDT_MAX_BYTES)) {
		log_printf("fdt: invalid/absent at %lx\n", (uint64_t)dtb);
		return;
	}

	fdt_root_model(dtb, hw.model, sizeof(hw.model));
	hw.compat_len = fdt_root_compat(dtb, hw.compat, sizeof(hw.compat));
	hw.n_mem = fdt_memory_ranges(dtb, hw.mem, FDT_MAX_MEM_REGIONS);

	if (!fdt_find_compat_reg(dtb, "qcom,sde-kms", "mdp_phys", 0, &hw.mdp_base, 0))
		fdt_find_compat_reg(dtb, "qcom,mdss_mdp", "mdp_phys", 0, &hw.mdp_base, 0);

	hw.has_spmi = fdt_find_spmi(dtb, &hw.spmi);

	if (!fdt_find_compat_reg(dtb, "qcom,ufshc", "ufs_mem", 0, &hw.ufs_base, 0))
		fdt_find_compat_reg(dtb, "jedec,ufs-2.0", (const char *)0, 0, &hw.ufs_base, 0);

	if (!fdt_find_compat_reg(dtb, "qcom,msm-watchdog", "wdt-base", 0, &hw.wdt_base, 0) &&
	    !fdt_find_compat_reg(dtb, "qcom,apss-wdt", (const char *)0, 0, &hw.wdt_base, 0))
		fdt_find_compat_reg(dtb, "qcom,kpss-wdt", (const char *)0, 0, &hw.wdt_base, 0);

	fdt_find_compat_reg(dtb, "qcom,msm-imem-restart_reason", (const char *)0, 0,
			    &hw.imem_reason, 0);
	fdt_find_compat_reg(dtb, "qcom,pshold", "pshold-base", 0, &hw.pshold_base, 0);

	hw.has_gic = fdt_find_gic(dtb, &hw.gic);
	hw.has_splash = fdt_find_cont_splash(dtb, &hw.splash_base, &hw.splash_size);
	hw.has_simple_fb = fdt_find_simple_fb(dtb, &hw.simple_fb);
	hw.has_volup = fdt_find_pmic_volup(dtb, &hw.volup);

	log_printf("fdt: model=\"%s\" compat=\"%s\" mem=%d\n",
		   hw.model[0] ? hw.model : "(none)",
		   hw.compat_len ? hw.compat : "(none)", hw.n_mem);
	for (int i = 0; i < hw.n_mem; i++)
		log_printf("fdt: mem[%d] %lx+%lx\n", i, hw.mem[i].base, hw.mem[i].size);
	log_printf("fdt: mdp=%lx spmi=%lx ufs=%lx wdt=%lx imem=%lx pshold=%lx gicd=%lx\n",
		   hw.mdp_base, hw.has_spmi ? hw.spmi.core : 0UL, hw.ufs_base,
		   hw.wdt_base, hw.imem_reason, hw.pshold_base,
		   hw.has_gic ? hw.gic.gicd : 0UL);
	if (hw.has_splash)
		log_printf("fdt: cont_splash %lx+%lx\n", hw.splash_base, hw.splash_size);
	if (hw.has_simple_fb)
		log_printf("fdt: simple-fb %lx+%lx %ux%u stride %u\n",
			   hw.simple_fb.base, hw.simple_fb.size,
			   hw.simple_fb.width, hw.simple_fb.height, hw.simple_fb.stride);
	if (hw.has_volup)
		log_printf("fdt: volup sid=%u gpio=%x alow=%d\n",
			   hw.volup.sid, hw.volup.gpio_base, hw.volup.active_low);
}

/* Header line, then the text; zero-padded to whole blocks. */
static void save_log(const char *why)
{
	if (!ufs_ok)
		return;
	log_printf("--- saved (%s) at %lu ms\n", why, ms_now());
	uint32_t blocks = (log_len + 4095) / 4096;
	if (blocks > UFS_SCRATCH_BLOCKS)
		blocks = UFS_SCRATCH_BLOCKS;
	for (uint32_t i = 0; i < blocks; i += 16) {
		uint32_t n = blocks - i < 16 ? blocks - i : 16;
		int rc = ufs_scratch_write(i, n, log_buf + i * 4096);
		if (rc) {
			log_printf("save: write rc %d\n", rc);
			ufs_ok = 0;
			return;
		}
	}
}

/* Next boot goes to fastboot: PMIC PON reason (if SPMI present) plus IMEM cookie (if present). */
static void set_reboot_bootloader(void)
{
	uint8_t v = 0xff, after = 0xff;
	int rc = -1;
	if (spmi_ok) {
		rc = spmi_read(0, PON_SOFT_RB_SPARE, &v);
		if (!rc)
			rc = spmi_write(0, PON_SOFT_RB_SPARE, (v & 1) | PON_REASON_BOOTLOADER << 1);
		spmi_read(0, PON_SOFT_RB_SPARE, &after);
	}
	uint32_t imem_val = 0;
	if (hw.imem_reason) {
		wr32((uintptr_t)hw.imem_reason, RESTART_BOOTLOADER);
		imem_val = rd32((uintptr_t)hw.imem_reason);
	}
	if (spmi_ok || hw.imem_reason)
		log_printf("reboot reason: pon spare %x -> %x (rc %d), imem %x\n",
			   v, after, rc, imem_val);
}

/*
 * Make PS_HOLD resets (PSCI SYSTEM_RESET, and TZ after a watchdog bite)
 * PMIC hard resets on Qualcomm SPMI platforms so stale state doesn't survive
 * warm resets. SOFT_RB_SPARE survives a hard reset.
 */
static void set_hard_reset(void)
{
	if (!spmi_ok)
		return;
	uint8_t ctl = 0xff, ctl2 = 0xff, after = 0xff, after2 = 0xff;
	int rc = spmi_read(0, PON_PS_HOLD_RESET_CTL, &ctl);
	rc |= spmi_read(0, PON_PS_HOLD_RESET_CTL2, &ctl2);
	if (!rc) {
		rc |= spmi_write(0, PON_PS_HOLD_RESET_CTL2, ctl2 & ~PON_RESET_EN);
		delay_ms(1);
		rc |= spmi_write(0, PON_PS_HOLD_RESET_CTL, (ctl & ~0xf) | PON_HARD_RESET);
		rc |= spmi_write(0, PON_PS_HOLD_RESET_CTL2, ctl2 | PON_RESET_EN);
	}
	spmi_read(0, PON_PS_HOLD_RESET_CTL, &after);
	spmi_read(0, PON_PS_HOLD_RESET_CTL2, &after2);
	log_printf("ps_hold reset: ctl %x -> %x, ctl2 %x -> %x (rc %d)\n", ctl, after, ctl2, after2,
		   rc);
}

static void __attribute__((noreturn)) reset(void)
{
	__asm__ volatile("dsb sy" ::: "memory");
	smc_call(PSCI_SYSTEM_RESET, 0, 0, 0);
	if (hw.pshold_base)
		wr32((uintptr_t)hw.pshold_base, 0);	/* PS_HOLD low fallback (FDT-gated) */
	for (;;)
		__asm__ volatile("wfe");
}

static void wdt_off(void)
{
	if (!hw.wdt_base) {
		log_printf("wdt: absent in FDT, skipped\n");
		return;
	}
	uintptr_t b = (uintptr_t)hw.wdt_base;
	log_printf("wdt: en %x sts %x bark %x bite %x -> off\n", rd32(b + 0x08),
		   rd32(b + 0x0c), rd32(b + 0x10), rd32(b + 0x14));
	wr32(b + 0x08, 0);
}

static void wdt_arm(unsigned bite_s)
{
	if (!hw.wdt_base)
		return;
	uintptr_t b = (uintptr_t)hw.wdt_base;
	log_printf("wdt: en %x sts %x bark %x bite %x\n", rd32(b + 0x08),
		   rd32(b + 0x0c), rd32(b + 0x10), rd32(b + 0x14));
	wr32(b + 0x08, 0);
	wr32(b + 0x10, (bite_s - 2) * WDT_HZ);	/* bark: nobody listens */
	wr32(b + 0x14, bite_s * WDT_HZ);
	wr32(b + 0x04, 1);
	wr32(b + 0x08, 1);
	log_printf("wdt: armed, bite in %u s (en %x)\n", bite_s, rd32(b + 0x08));
}

void exc_handler(uint64_t slot, uint64_t *regs)
{
	if (in_exception++)
		reset();
	log_printf("\n*** EXCEPTION slot %lu esr %lx elr %lx far %lx spsr %lx x0 %lx x1 %lx lr %lx\n",
		   slot, rsr("esr_el1"), rsr("elr_el1"), rsr("far_el1"), rsr("spsr_el1"),
		   regs[0], regs[1], regs[31]);
	save_log("exception");
	bs_error("the boot shim crashed");
	delay_ms(ERROR_SHOW_MS);
	reset();
}

void secondary_main(uint64_t idx)
{
	(void)idx;
	for (;;)
		__asm__ volatile("wfe");
}

static void log_cpu(uintptr_t dtb)
{
	uint64_t mmfr0 = rsr("id_aa64mmfr0_el1");
	log_printf("cpu: el %lu midr %lx mpidr %lx\n", rsr("currentel") >> 2, rsr("midr_el1"),
		   rsr("mpidr_el1"));
	log_printf("cpu: mmfr0 %lx (tgran16=%lu parange=%lu) mmfr1 %lx mmfr2 %lx\n",
		   mmfr0, (mmfr0 >> 20) & 0xfUL, mmfr0 & 0xfUL,
		   rsr("id_aa64mmfr1_el1"), rsr("id_aa64mmfr2_el1"));
	log_printf("cpu: pfr0 %lx isar0 %lx isar1 %lx isar2 %lx\n", rsr("id_aa64pfr0_el1"),
		   rsr("id_aa64isar0_el1"), rsr("id_aa64isar1_el1"), rsr("s3_0_c0_c6_2"));
	log_printf("cpu: sctlr at entry %lx\n", sctlr_enter);
	log_printf("cpu: sctlr %lx ctr %lx cntfrq %lu vbar %lx\n", rsr("sctlr_el1"),
		   rsr("ctr_el0"), rsr("cntfrq_el0"), rsr("vbar_el1"));
	uint64_t lo = 0, hi = 0;
	fdt_chosen_u64(dtb, "linux,initrd-start", &lo);
	fdt_chosen_u64(dtb, "linux,initrd-end", &hi);
	log_printf("boot: dtb %lx magic %x initrd %lx-%lx shim %p\n", (uint64_t)dtb,
		   dtb ? __builtin_bswap32(rd32(dtb)) : 0, lo, hi, (void *)log_cpu);
	log_printf("psci: version %lx smccc %lx\n", smc_call(PSCI_VERSION, 0, 0, 0),
		   smc_call(SMCCC_VERSION, 0, 0, 0));
	/* No pointer tables: the image runs unrelocated wherever the bootloader put it. */
	log_printf("psci: features cpu_on %lx reset %lx reset2 %lx suspend %lx\n",
		   smc_call(PSCI_FEATURES, PSCI_CPU_ON, 0, 0),
		   smc_call(PSCI_FEATURES, PSCI_SYSTEM_RESET, 0, 0),
		   smc_call(PSCI_FEATURES, PSCI_SYSTEM_RESET2, 0, 0),
		   smc_call(PSCI_FEATURES, PSCI_SYSTEM_SUSPEND, 0, 0));
}

static void log_pmic(void)
{
	if (!spmi_ok)
		return;
	static const uint16_t regs[] = { 0x808, 0x809, 0x80a, 0x80c, 0x810, 0x85a, 0x85b, 0x88c, 0x88f };
	log_printf("pon:");
	for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
		uint8_t v = 0;
		int rc = spmi_read(0, regs[i], &v);
		log_printf(" %x=%x%s", regs[i], v, rc ? "!" : "");
	}
	log_printf("\n");
}

static void log_gic(void)
{
	if (!hw.has_gic)
		return;
	uintptr_t gicd = (uintptr_t)hw.gic.gicd;
	log_printf("gic: ctlr %x typer %x iidr %x\n", rd32(gicd), rd32(gicd + 4), rd32(gicd + 8));
	uint64_t stride = hw.gic.gicr_stride ? hw.gic.gicr_stride : 0x20000ULL;
	uint64_t max_r = hw.gic.gicr_size ? hw.gic.gicr_size / stride : 8;
	if (max_r > 8)
		max_r = 8;
	for (uint64_t i = 0; i < max_r; i++) {
		uintptr_t r = (uintptr_t)(hw.gic.gicr + stride * i);
		uint32_t lo = rd32(r + 8), hi = rd32(r + 0xc);
		log_printf("gicr%lu: typer %x:%x waker %x\n", i, hi, lo, rd32(r + 0x14));
		if (lo & (1u << 4))	/* GICR_TYPER.Last */
			break;
	}
}

static void pmic_gpio_dump(const char *what, uint32_t sid, uint32_t base)
{
	uint8_t v[8] = {0}, sub = 0;
	spmi_read(sid, base + 0x05, &sub);
	for (int i = 0; i < 7; i++)
		spmi_read(sid, base + 0x40 + i, &v[i]);
	spmi_read(sid, base + 0x08, &v[7]);	/* STATUS1 (input level in [0]) */
	log_printf("pmic %s sid%u %x: sub %x mode %x vin %x pull %x in %x src %x out %x en %x st %x\n",
		   what, sid, base, sub, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
}

/*
 * Check volume-up key via FDT-discovered PMIC SPMI GPIO (`gpio-keys`).
 * On Pixel 5 if ABL strips the DTBO `gpio-keys` phandle, fall back only when
 * root compatible explicitly matches `google,redfin` (never on unknown devices).
 */
static void check_pmic_volup(uintptr_t dtb)
{
	if (!spmi_ok)
		return;
	uint32_t sid = 0, gpio = 0;
	int active_low = 1;
	const char *src = "fdt";

	if (hw.has_volup) {
		sid = hw.volup.sid;
		gpio = hw.volup.gpio_base;
		active_low = hw.volup.active_low;
	} else if (fdt_root_compat_contains(dtb, "google,redfin")) {
		sid = 4;
		gpio = 0xc400;	/* PM8150L GPIO5 */
		active_low = 1;
		src = "redfin-compat";
	} else {
		log_printf("volume up: no PMIC gpio-keys in FDT (use -v boot-arg for verbose)\n");
		return;
	}

	pmic_gpio_dump("volup", sid, gpio);
	/* Configure as input with 30 uA pull-up */
	spmi_write(sid, gpio + 0x40, 0);
	spmi_write(sid, gpio + 0x41, 0);
	spmi_write(sid, gpio + 0x42, 0);
	spmi_write(sid, gpio + 0x46, 0x80);
	delay_ms(1);
	pmic_gpio_dump("volup", sid, gpio);
	uint8_t st = 1, en = 0;
	if (!spmi_read(sid, gpio + 0x46, &en) && en == 0x80 &&
	    !spmi_read(sid, gpio + 0x08, &st)) {
		int level = st & 1;
		verbose = active_low ? !level : level;
	}
	log_printf("volume up (%s sid%u %x): %s\n", src, sid, gpio,
		   verbose ? "held, verbose boot" : "not held");
}

/* Probe writable DRAM inside FDT /memory (skipping our own shim image). */
static void log_ram(void)
{
	uintptr_t img_lo = (uintptr_t)_head, img_hi = (uintptr_t)_end;
	for (int i = 0; i < hw.n_mem && i < 3; i++) {
		if (hw.mem[i].size < 0x10000ULL)
			continue;
		uint64_t addr = hw.mem[i].base + (hw.mem[i].size / 2ULL);
		addr &= ~7ULL;
		if (addr >= img_lo && addr < img_hi)
			continue;
		volatile uint64_t *p = (volatile uint64_t *)(uintptr_t)addr;
		uint64_t old = p[0];
		p[0] = 0x4e414d4900000000ULL | (uint64_t)i;
		uint64_t back = p[0];
		p[0] = old;
		log_printf("ram %lx: was %lx readback %lx\n", addr, old, back);
	}
}

/* Discover active framebuffer from SDE (if present) or FDT simple-framebuffer. */
static int setup_display(uintptr_t *out_fb, uint32_t *out_stride,
			 uint32_t *out_w, uint32_t *out_h)
{
	uintptr_t fb = 0;
	uint32_t stride = 0, w = 0, h = 0;
	uintptr_t reg_base = 0;
	uint64_t reg_size = 0;
	const char *src = "none";

	if (hw.mdp_base && !sde_probe((uintptr_t)hw.mdp_base) && sde.fb_pa) {
		fb = sde.fb_pa;
		stride = sde.fb_stride;
		w = sde.fb_w;
		h = sde.fb_h;
		if (hw.has_splash) {
			reg_base = (uintptr_t)hw.splash_base;
			reg_size = hw.splash_size;
		}
		src = "sde";
	} else if (hw.has_simple_fb) {
		fb = (uintptr_t)hw.simple_fb.base;
		stride = hw.simple_fb.stride;
		w = hw.simple_fb.width;
		h = hw.simple_fb.height;
		reg_base = (uintptr_t)hw.simple_fb.base;
		reg_size = hw.simple_fb.size;
		src = "simple-fb";
	}

	int ok = (fb != 0 && !con_init(fb, stride, w, h, reg_base, reg_size));
	log_printf("display: %s (%s) fb=%lx %ux%u stride=%u at %lu ms\n",
		   ok ? "ready" : "unavailable", src, (uint64_t)fb, w, h, stride, ms_now());
	if (out_fb) *out_fb = ok ? fb : 0;
	if (out_stride) *out_stride = ok ? stride : 0;
	if (out_w) *out_w = ok ? w : 0;
	if (out_h) *out_h = ok ? h : 0;
	return ok;
}

static void save_before_jump(void)
{
	if (verbose) {
		con_clear(0xff000000);
		con_text(log_buf, log_len, WHITE);
	}
	save_log("jumping to xnu");
}

/*
 * Boot header v1 has no dtb_addr field: if the bootloader does not pass a
 * valid FDT in x0, look for the raw DTB that shim/build.sh appended after the
 * compressed kernel stream. Some bootloaders copy the trailing bytes right
 * after the decompressed image (_end); tolerate alignment padding after it.
 */
static uintptr_t resolve_dtb(uintptr_t dtb)
{
	if (fdt_totalsize(dtb, FDT_MAX_BYTES))
		return dtb;

	uintptr_t after = (uintptr_t)_end;
	uint32_t total = fdt_totalsize(after, FDT_MAX_BYTES);
	if (total) {
		log_printf("fdt: x0 %lx is not an FDT; using appended DTB at %lx (%u bytes)\n",
			   (uint64_t)dtb, (uint64_t)after, total);
		return after;
	}

	uintptr_t off = fdt_find_appended_dtb(after, APPENDED_DTB_SCAN_BYTES);
	if (off != FDT_APPENDED_NOT_FOUND) {
		uintptr_t p = after + off;
		total = fdt_totalsize(p, FDT_MAX_BYTES);
		log_printf("fdt: x0 %lx is not an FDT; using appended DTB at %lx (+%lx, %u bytes)\n",
			   (uint64_t)dtb, (uint64_t)p, (uint64_t)off, total);
		return p;
	}
	return 0;
}

void shim_main(uintptr_t dtb)
{
	ticks_enter = ticks_now();
	uintptr_t x0_dtb = dtb;
	dtb = resolve_dtb(dtb);
	if (!dtb) {
		log_printf("fdt: no valid FDT in x0 (%lx) and none appended after %lx\n",
			   (uint64_t)x0_dtb, (uint64_t)(uintptr_t)_end);
		log_printf("fdt: refusing to boot without a device tree; halting\n");
		for (;;)
			__asm__ volatile("wfe");
	}
	uint64_t pl011_pa = 0;
	if (fdt_find_compat_reg(dtb, "arm,pl011", (const char *)0, 0, &pl011_pa, 0) && pl011_pa)
		log_set_pl011((uintptr_t)pl011_pa);
	psci_set_hvc(fdt_psci_is_hvc(dtb));
	log_printf("NamiOS shim v3 (FDT), entered at %lu ms\n", ms_now());
	log_cpu(dtb);
	fdt_discover_hw(dtb);
	bs_select(hw.compat, hw.compat_len, hw.model);

	if (hw.has_spmi) {
		spmi_ok = !spmi_init((uintptr_t)hw.spmi.core, (uintptr_t)hw.spmi.chnls,
				     (uintptr_t)hw.spmi.obsrvr, (uintptr_t)hw.spmi.cnfg,
				     hw.spmi.ee);
	}
	if (spmi_ok) {
		log_pmic();
		set_hard_reset();
		check_pmic_volup(dtb);
	}
	if (spmi_ok || hw.imem_reason)
		set_reboot_bootloader();

	/* Probe runs reset themselves; only an XNU boot arms the watchdog. */
	wdt_off();

#ifdef SHIM_DIAG
	if (setup_display(0, 0, 0, 0)) {
		sde_autorefresh(1);
		diag_run(spmi_ok, (uintptr_t)hw.wdt_base);
	}
	reset();
#endif

	uint64_t xnu_base = 0, xnu_size = 0;
	loader_peek_memory(dtb, &xnu_base, &xnu_size);
	int ramlog_ok = ramlog_init(hw.mem, hw.n_mem, xnu_base, xnu_size);

	if (hw.ufs_base)
		ufs_ok = !ufs_init((uintptr_t)hw.ufs_base);
	if (ufs_ok && ramlog_ok)
		ramlog_rescue();

#ifdef SHIM_SHOWLOG
	/* Read-only: the shim log on UFS is the previous run's, keep it. */
	if (setup_display(0, 0, 0, 0)) {
		sde_autorefresh(1);
		showlog_run(ufs_ok);
	}
	reset();
#endif
	if (hw.ufs_base)
		log_printf("ufs: done at %lu ms\n", ms_now());
#ifdef SHIM_SMMUPROBE
	wdt_arm(20);
	smmuprobe_run();
	save_log("smmuprobe done");
	reset();
#endif
#ifdef SHIM_GPUPROBE
	wdt_arm(20);	/* a hung GPU register access resets the phone */
	gpuprobe_run(save_log);
	save_log("gpuprobe done");
	reset();
#endif
#ifdef SHIM_DISPTEST
	if (setup_display(0, 0, 0, 0)) {
		save_log("sde probe");
		disptest_run(save_log);
		save_log("disptest done");
	}
	reset();
#endif

	uintptr_t fb = 0;
	uint32_t stride = 0, fb_w = 0, fb_h = 0;
	int con_ok = setup_display(&fb, &stride, &fb_w, &fb_h);
	if (con_ok)
		bs_start();
	sde_autorefresh(1);
	save_log("before loading");

	/* An XNU payload in the ramdisk means: boot it. */
	struct loader_fb lfb = { fb, stride, fb_w, fb_h, save_before_jump, verbose };
	if (loader_has_payload(dtb))
		wdt_arm(30);
	const char *why = loader_boot(dtb, &lfb);
	log_printf("loader: %s\n", why);
	bs_error(why);

	log_gic();
	log_ram();
	log_printf("done, resetting\n");
	save_log("done");
	delay_ms(ERROR_SHOW_MS);
#ifdef SHIM_HOLDLOG
	if (con_ok) {
		unsigned off = 0, page = 0;
		uint64_t page_ticks = ms_to_ticks(20000);
		while (off < log_len) {
			con_clear(0xff203040);
			con_home();
			page++;
			char tag[16] = "-- page ", *t = tag + 8;
			if (page >= 10)
				*t++ = (char)('0' + page / 10);
			*t++ = (char)('0' + page % 10);
			*t++ = ' ';
			*t++ = '-';
			*t++ = '-';
			*t++ = '\n';
			con_text(tag, (unsigned)(t - tag), YELLOW);
			unsigned n = con_text(log_buf + off, log_len - off, WHITE);
			if (n == 0)
				break;
			off += n;
			uint64_t t0 = ticks_now();
			while (ticks_now() - t0 < page_ticks)
				;
		}
	}
#endif
	reset();
}
