/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Small overflow-safe helpers shared by the depth/stencil selector and its
 * process-local GPU regression probe.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

static inline int nvmtl_ds_range_within(size_t start, size_t count, size_t available)
{
    return count != 0 && start <= available && count <= available - start;
}

static inline int nvmtl_ds_cube_face_count(size_t cube_count, size_t *face_count)
{
    if (!face_count || cube_count > SIZE_MAX / 6u) return 0;
    *face_count = cube_count * 6u;
    return 1;
}
