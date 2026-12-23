/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
 *
 * Stand-in for NVIDIA's generated <nvidia/conftest.h>, which JetPack 7 does
 * not ship with its out-of-tree headers.
 *
 * NV_TEGRA_PMC_IO_PAD_POWER_ENABLE_PRESENT gates a field of struct
 * camera_common_data. It must match the prebuilt tegra-camera module.
 * Values checked on L4T r39.2.
 */
#ifndef __IMX500_NVIDIA_CONFTEST_COMPAT_H__
#define __IMX500_NVIDIA_CONFTEST_COMPAT_H__

#define NV_IS_L4T 1
#define NV_TEGRA_PMC_IO_PAD_POWER_ENABLE_PRESENT
#define NV_V4L2_ASYNC_CONNECTION_STRUCT_PRESENT
#define NV_TEGRA_IVC_STRUCT_HAS_IOSYS_MAP

#endif
