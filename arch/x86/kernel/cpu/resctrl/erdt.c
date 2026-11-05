// SPDX-License-Identifier: GPL-2.0-only
/*
 * Enhanced Resource Director Technology (ERDT)
 *
 * Copyright (C) 2026 Intel Corporation
 *
 */

#define pr_fmt(fmt)	"resctrl: ERDT: " fmt

#include <linux/acpi.h>
#include <linux/resctrl.h>

#include "internal.h"

bool erdt_support(int flag)
{
	return false;
}
