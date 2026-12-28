/* Screen diagnostics through bootstrap TTBR0 and the final kernel TTBR1. */
#ifndef _ARM64_SWEET_EARLY_H_
#define _ARM64_SWEET_EARLY_H_

#include <pexpert/arm64/board_config.h>
#include <pexpert/arm64/boot.h>
#include <stdarg.h>
#include <stdint.h>

#if defined(SWEET)
void sweet_early_init(const boot_args *args);
void sweet_early_mark(unsigned int stage, const char *label);
void sweet_early_putc(char c);
void sweet_early_panic(const char *fmt, va_list *args);
void sweet_early_relocate(uint64_t base);
void sweet_early_disable(void);
void sweet_early_set_quiet(uint64_t boot_flags);
int nami_resolve_cpu_cluster_type(int dt_cluster_type, uint64_t phys_id, uint32_t cpu_id,
    uint32_t amp_on, int ampp_present, uint32_t amp_first_p);
uint32_t nami_resolve_phys_cluster_id(uint32_t default_id, uint64_t phys_id, uint32_t cpu_id,
    uint32_t amp_on, int ampp_present, uint32_t max_phy_id);
extern int sweet_quiet;
#else
static inline void sweet_early_init(__unused const boot_args *args) {}
static inline void sweet_early_mark(unsigned int stage, const char *label)
{
	(void)stage;
	(void)label;
}
static inline void sweet_early_disable(void) {}
static inline void sweet_early_set_quiet(__unused uint64_t boot_flags) {}
#endif

#endif
