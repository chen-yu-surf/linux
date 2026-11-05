// SPDX-License-Identifier: GPL-2.0-only
/*
 * Enhanced Resource Director Technology (ERDT)
 *
 * Copyright (C) 2026 Intel Corporation
 */

#define pr_fmt(fmt)	"resctrl: ERDT: " fmt

#include <linux/acpi.h>
#include <linux/overflow.h>
#include <linux/resctrl.h>

#include <asm/apic.h>

#include "internal.h"

static LIST_HEAD(domain_info_list);

/* True when at least one feature is backed by ERDT. */
static bool erdt_enabled;

#define ERDT_VALID_REVISION		1
#define RMDD_FLAG_CPU_L3_DOMAIN		BIT(0)
#define ERDT_DOMAIN_ID_UNSET		-1

/* Bitmask of valid sub-tables found in the first RMDD, used to ensure all RMDDs match. */
static u32 valid_subtbl_mask;

/* Domain ID of the first RMDD that established @valid_subtbl_mask, for diagnostics. */
static u16 first_rmdd_domain_id;

/* Largest RMID that is valid in every ERDT domain. */
static unsigned int erdt_max_rmid;

bool erdt_support(int flag)
{
	return false;
}

/*
 * ERDT can only be used for a feature that the CPU enumerates and the user has
 * not disabled. Keep in sync with erdt_in_use().
 */
static __init bool erdt_may_be_used(void)
{
	return rdt_cpu_has(X86_FEATURE_CQM_OCCUP_LLC);
}

/* ERDT is in use when at least one feature is backed by ERDT. */
static __init bool erdt_in_use(void)
{
	return erdt_cpu_has(X86_FEATURE_CQM_OCCUP_LLC);
}

static void cleanup_one_domain(struct erdt_domain_info *d)
{
	kfree(d);
}

/*
 * Save CACD information for this RMDD:
 * convert the x2APIC IDs to CPUs and save them in a mask.
 */
static __init bool cacd_init(struct acpi_subtbl_hdr_16 *subtbl,
			     struct erdt_domain_info *domain_info)
{
	struct acpi_erdt_cacd *cacd = (struct acpi_erdt_cacd *)subtbl;
	unsigned int num_ids;
	int cpu;

	if (cacd->header.length < struct_size(cacd, X2APICIDS, 1)) {
		pr_warn(FW_BUG "Invalid x2APIC ID CACD table\n");
		return false;
	}

	num_ids = (cacd->header.length - sizeof(*cacd)) / sizeof(cacd->X2APICIDS[0]);

	for (unsigned int i = 0; i < num_ids; i++) {
		cpu = topo_lookup_cpuid(cacd->X2APICIDS[i]);
		/* Skip CPUs not in the possible mask, e.g. excluded by nr_cpus= */
		if (cpu < 0)
			continue;

		cpumask_set_cpu(cpu, &domain_info->cpu_mask);
	}

	return true;
}

static inline struct acpi_subtbl_hdr_16 *next_subtbl(struct acpi_subtbl_hdr_16 *subtbl)
{
	return (void *)subtbl + subtbl->length;
}

static inline bool subtbl_valid(void *end, struct acpi_subtbl_hdr_16 *subtbl)
{
	/* Ensure the header is within bounds before dereferencing it. */
	if ((void *)subtbl + sizeof(*subtbl) > end)
		return false;

	/* A sub-table must be at least as large as its header. */
	if (subtbl->length < sizeof(*subtbl))
		return false;

	/* The entire sub-table (including body) must fit within the parent. */
	if ((void *)subtbl + subtbl->length > end)
		return false;

	return true;
}

static __init bool parse_rmdd_table(struct acpi_subtbl_hdr_16 *rmdd_hdr)
{
	struct acpi_erdt_rmdd *rmdd = (struct acpi_erdt_rmdd *)rmdd_hdr;
	struct erdt_domain_info *domain_info, *d;
	struct acpi_subtbl_hdr_16 *subtbl;
	u32 subtbl_mask = 0;
	bool ret = false;

	if (rmdd->header.length < sizeof(*rmdd)) {
		pr_warn(FW_BUG "Invalid RMDD length %u bytes\n", rmdd->header.length);
		return false;
	}

	/* Quietly ignore non-CPU-based L3 domains */
	if (!(rmdd->flags & RMDD_FLAG_CPU_L3_DOMAIN))
		return true;

	domain_info = kzalloc_obj(*domain_info, GFP_KERNEL);
	if (!domain_info)
		return false;

	domain_info->dom_id = ERDT_DOMAIN_ID_UNSET;

	for (subtbl = (void *)rmdd + sizeof(*rmdd);
	     subtbl_valid((void *)rmdd + rmdd->header.length, subtbl);
	     subtbl = next_subtbl(subtbl)) {
		switch (subtbl->type) {
		/* An RMDD table has one or more CACD sub-table(s) */
		case ACPI_ERDT_TYPE_CACD:
			if (!cacd_init(subtbl, domain_info))
				goto cleanup;

			subtbl_mask |= BIT(ACPI_ERDT_TYPE_CACD);
			break;
		default:
			break;
		}
	}

	if ((void *)subtbl + sizeof(*subtbl) <= (void *)rmdd + rmdd->header.length) {
		pr_warn(FW_BUG "RMDD %u has a malformed sub-table\n", rmdd->domain_id);
		goto cleanup;
	}

	/* A CPU-based L3 RMDD must have at least one CACD sub-table */
	if (!(subtbl_mask & BIT(ACPI_ERDT_TYPE_CACD))) {
		pr_warn(FW_BUG "RMDD %u has no CACD sub-table\n", rmdd->domain_id);
		goto cleanup;
	}

	/* Quietly skip an RMDD without any CPU, e.g. all excluded by nr_cpus= */
	if (cpumask_empty(&domain_info->cpu_mask)) {
		ret = true;
		goto cleanup;
	}

	list_for_each_entry(d, &domain_info_list, entry) {
		if (cpumask_intersects(&d->cpu_mask, &domain_info->cpu_mask)) {
			pr_warn(FW_BUG "RMDD %u shares CPUs with another RMDD\n",
				rmdd->domain_id);
			goto cleanup;
		}
	}

	/* Require all RMDDs to support the same set of sub-tables */
	if (!valid_subtbl_mask) {
		valid_subtbl_mask = subtbl_mask;
		first_rmdd_domain_id = rmdd->domain_id;
	} else if (subtbl_mask != valid_subtbl_mask) {
		pr_warn(FW_BUG "RMDD %u sub-table set does not match the first RMDD %u\n",
			rmdd->domain_id, first_rmdd_domain_id);
		goto cleanup;
	}

	if (!rmdd->max_rmid) {
		pr_warn(FW_BUG "Unreasonable RMDD max_rmid 0\n");
		goto cleanup;
	}

	if (!erdt_max_rmid)
		erdt_max_rmid = rmdd->max_rmid;
	else
		erdt_max_rmid = min(erdt_max_rmid, rmdd->max_rmid);

	list_add(&domain_info->entry, &domain_info_list);

	return true;

cleanup:
	cleanup_one_domain(domain_info);
	return ret;
}

void erdt_exit(void)
{
	struct erdt_domain_info *d, *tmp;

	list_for_each_entry_safe(d, tmp, &domain_info_list, entry) {
		list_del(&d->entry);
		cleanup_one_domain(d);
	}
	erdt_enabled = false;
	valid_subtbl_mask = 0;
	first_rmdd_domain_id = 0;
	erdt_max_rmid = 0;
}

static __init int enumerate_erdt_table(struct acpi_table_header *table_hdr)
{
	struct acpi_table_erdt *erdt = (struct acpi_table_erdt *)table_hdr;
	struct acpi_subtbl_hdr_16 *subtbl;

	/*
	 * ERDT describes monitoring resources per L3 cache domain, while SNC
	 * splits an L3 cache into NUMA node scoped monitoring domains. The two
	 * cannot be matched up, so leave ERDT disabled and fall back to the
	 * MSR based interface.
	 */
	if (snc_nodes_per_l3_cache > 1) {
		pr_info("ERDT not supported with Sub-NUMA Cluster enabled\n");
		return -EIO;
	}

	if (erdt->header.revision != ERDT_VALID_REVISION) {
		pr_info("Unsupported table revision %u (expected %u)\n",
			erdt->header.revision, ERDT_VALID_REVISION);
		return -EIO;
	}

	if (erdt->header.length < sizeof(*erdt)) {
		pr_warn(FW_BUG "Invalid table length %u bytes\n", erdt->header.length);
		return -EIO;
	}

	for (subtbl = (void *)erdt + sizeof(*erdt);
	     subtbl_valid((void *)erdt + erdt->header.length, subtbl);
	     subtbl = next_subtbl(subtbl)) {
		if (subtbl->type == ACPI_ERDT_TYPE_RMDD &&
		    !parse_rmdd_table(subtbl))
			goto cleanup;
	}

	if ((void *)subtbl + sizeof(*subtbl) <= (void *)erdt + erdt->header.length) {
		pr_warn(FW_BUG "Malformed sub-table\n");
		goto cleanup;
	}

	if (list_empty(&domain_info_list))
		goto cleanup;

	erdt_enabled = true;

	return 0;

cleanup:
	erdt_exit();
	return -EIO;
}

__init void erdt_init(void)
{
	if (!erdt_may_be_used())
		return;

	acpi_table_parse(ACPI_SIG_ERDT, enumerate_erdt_table);

	if (!erdt_in_use())
		erdt_exit();
}
