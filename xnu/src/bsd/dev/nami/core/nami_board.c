/*
 * nami_board.c — NamiOS runtime board metadata, live FDT observability, and
 * post-VM FDT rebase (SYS-11 + SYS-13).
 *
 * Values are populated once in PE_init_platform(FALSE, ...) from /chosen/nami-board
 * (ADT) with live ABL Linux FDT fallback (core/nami_fdt.c).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/startup.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/nami_board.h>
#include "nami_sysctl.h"
#include "nami_fdt.h"
#include "nami_cpu_topo.h"

static int
sysctl_nami_board_str SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg2)
	const char *(*getter)(void) = (const char *(*)(void))arg1;
	const char *s = getter ? getter() : "";
	if (s == NULL) {
		s = "";
	}
	return SYSCTL_OUT(req, s, strlen(s) + 1);
}

static int
sysctl_nami_board_fdt_size SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t sz = nami_board_fdt_size();
	return SYSCTL_OUT(req, &sz, sizeof(sz));
}

static int
sysctl_nami_sched_cpu_topology SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const ml_topology_info_t *ml = ml_get_topology_info();
	const struct nami_cpu_topo *fdt = nami_board_fdt_cpu_topo();
	struct nami_cpu_runtime rt[NAMI_CPU_TOPO_MAX_CPUS];
	uint32_t n = 0;
	uint32_t ncl = 0;

	if (ml != NULL && ml->num_cpus > 0) {
		ncl = ml->num_clusters;
		for (uint32_t i = 0; i < ml->num_cpus && n < NAMI_CPU_TOPO_MAX_CPUS; i++) {
			rt[n].cpu_id = ml->cpus[i].cpu_id;
			rt[n].mpidr = ml->cpus[i].phys_id;
			rt[n].xnu_cluster_id = ml->cpus[i].cluster_id;
			switch (ml->cpus[i].cluster_type) {
			case CLUSTER_TYPE_E: rt[n].xnu_type = 'E'; break;
			case CLUSTER_TYPE_M: rt[n].xnu_type = 'M'; break;
			case CLUSTER_TYPE_P: rt[n].xnu_type = 'P'; break;
			default:             rt[n].xnu_type = 'S'; break;
			}
			n++;
		}
	}

	const char *src = (fdt != NULL) ? (n > 0 ? "fdt+adt" : "fdt") : (n > 0 ? "adt" : "none");
	char buf[1024];
	size_t len = nami_cpu_topo_format(fdt, rt, n, ncl, src, buf, sizeof(buf));
	return SYSCTL_OUT(req, buf, len + 1);
}

static int
sysctl_nami_sec_hw_pac SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int val = nami_sec_hw_pac() ? 1 : 0;
	return SYSCTL_OUT(req, &val, sizeof(val));
}

static int
sysctl_nami_sec_nopac_compat SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int val = nami_sec_nopac_compat() ? 1 : 0;
	return SYSCTL_OUT(req, &val, sizeof(val));
}

SYSCTL_PROC(_nami_board, OID_AUTO, codename, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_codename, 0, sysctl_nami_board_str, "A",
    "NamiOS board pack codename");
SYSCTL_PROC(_nami_board, OID_AUTO, model, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_model, 0, sysctl_nami_board_str, "A",
    "NamiOS board model name");
SYSCTL_PROC(_nami_board, OID_AUTO, soc, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_soc, 0, sysctl_nami_board_str, "A",
    "NamiOS SoC name");
SYSCTL_PROC(_nami_board, OID_AUTO, boot_fish, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_boot_fish, 0, sysctl_nami_board_str, "A",
    "NamiOS bootfish species identifier");
SYSCTL_PROC(_nami_board, OID_AUTO, wlan_bdf, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_wlan_bdf, 0, sysctl_nami_board_str, "A",
    "NamiOS board WLAN BDF filename");
SYSCTL_PROC(_nami_board, OID_AUTO, defaults, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_default_bootargs, 0, sysctl_nami_board_str, "A",
    "NamiOS board-default boot-args");
SYSCTL_PROC(_nami_board, OID_AUTO, source, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_source, 0, sysctl_nami_board_str, "A",
    "NamiOS board data source (adt, adt+fdt, fdt, or *-partial)");
SYSCTL_PROC(_nami_board, OID_AUTO, missing, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_missing, 0, sysctl_nami_board_str, "A",
    "Board keys absent from both /chosen/nami-board and live FDT");
SYSCTL_PROC(_nami_board, OID_AUTO, fdt_size, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_board_fdt_size, "IU",
    "Size in bytes of ABL live Linux FDT handed over by shim (0 if absent)");
SYSCTL_PROC(_nami_board, OID_AUTO, fdt_model, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_fdt_model, 0, sysctl_nami_board_str, "A",
    "Root model string from ABL live Linux FDT");
SYSCTL_PROC(_nami_board, OID_AUTO, fdt_compat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_fdt_compat, 0, sysctl_nami_board_str, "A",
    "First root compatible string from ABL live Linux FDT");
SYSCTL_PROC(_nami_board, OID_AUTO, fdt_counts, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_fdt_counts, 0, sysctl_nami_board_str, "A",
    "Board key counts from ADT vs live FDT and cross-check diffs");
SYSCTL_PROC(_nami_board, OID_AUTO, fdt_diff, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_fdt_diff, 0, sysctl_nami_board_str, "A",
    "Disagreements between /chosen/nami-board and live FDT (empty when all agree)");
SYSCTL_PROC(_nami_sched, OID_AUTO, cpu_topology, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_sched_cpu_topology, "A",
    "Runtime and FDT per-CPU MPIDR, cluster, tier, and capacity-dmips-mhz topology");
SYSCTL_PROC(_nami_sec, OID_AUTO, hw_pac, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_sec_hw_pac, "I",
    "Hardware ARMv8.3+/v9 Pointer Authentication present (ID_AA64ISAR1_EL1.{APA,API,GPA,GPI} / ID_AA64ISAR2_EL1.{APA3,GPA3})");
SYSCTL_PROC(_nami_sec, OID_AUTO, nopac_compat, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_sec_nopac_compat, "I",
    "Non-PAC arm64e compatibility mode active (1 when !hw_pac or nami.sec.force_nopac=1)");

static void
nami_board_post_vm_init(void)
{
	nami_fdt_rebase_post_vm();
	if (nami_fdt_available()) {
		printf("NAMI BOARD: %s (%s/%s) source=%s fdt=%u B @0x%llx (abl 0x%llx) model=\"%s\" [%s]\n",
		    nami_board_codename(), nami_board_model(), nami_board_soc(),
		    nami_board_source(), nami_fdt_size(),
		    (unsigned long long)nami_fdt_pa(), (unsigned long long)nami_fdt_orig_pa(),
		    nami_fdt_model(), nami_board_fdt_counts());
		if (nami_board_fdt_diff()[0] != '\0') {
			printf("NAMI BOARD: FDT diff vs ADT: %s\n", nami_board_fdt_diff());
		}
	} else {
		printf("NAMI BOARD: %s (%s/%s) source=%s fdt=none [%s]\n",
		    nami_board_codename(), nami_board_model(), nami_board_soc(),
		    nami_board_source(), nami_board_fdt_counts());
	}
	if (nami_board_missing()[0] != '\0') {
		printf("NAMI BOARD: missing keys: %s\n", nami_board_missing());
	}
	printf("NAMI SEC: hw_pac=%d nopac_compat=%d isar1=0x%llx isar2=0x%llx\n",
	    nami_sec_hw_pac() ? 1 : 0, nami_sec_nopac_compat() ? 1 : 0,
	    (unsigned long long)nami_sec_isar1(),
	    (unsigned long long)nami_sec_isar2());
}
STARTUP(EARLY_BOOT, STARTUP_RANK_FIRST, nami_board_post_vm_init);
#endif /* ARM64_BOARD_CONFIG_NAMI */
