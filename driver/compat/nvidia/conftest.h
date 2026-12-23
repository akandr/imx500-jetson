/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
 *
 * Stand-in for NVIDIA's generated <nvidia/conftest.h>. JetPack 6 and 7 do
 * not ship that file with their out-of-tree headers.
 *
 * The macros select struct layouts in the camera headers. They must match
 * the prebuilt tegra-camera module. Values checked on L4T r36.5 and r39.2.
 */
#ifndef __IMX500_NVIDIA_CONFTEST_COMPAT_H__
#define __IMX500_NVIDIA_CONFTEST_COMPAT_H__

#include <linux/version.h>

#define NV_IS_L4T 1
#define NV_TEGRA_PMC_IO_PAD_POWER_ENABLE_PRESENT

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
#define NV_V4L2_ASYNC_CONNECTION_STRUCT_PRESENT
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 2, 0)
#define NV_TEGRA_IVC_STRUCT_HAS_IOSYS_MAP
#endif

#endif
