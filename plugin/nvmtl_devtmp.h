/*
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
// Development request paths. No dependencies, so every translation unit that names one can include it.
#pragma once
/* A development request path (a file in /tmp that turns a trace, a frame dump or an experiment on). A release plugin has no
   such files: the argument is dropped by the preprocessor, so the literal is not in the object at all, and the path is empty,
   so every access or open of it fails the way the release redirect made it fail. Never write the literal outside this macro
   (tools/test_release_no_dev_paths.py preprocesses a release build and looks for it). */
#ifndef NVMTL_RELEASE
#define NVMTL_RELEASE 0
#endif
#if NVMTL_RELEASE
#define NVMTL_DEVTMP(lit) ""
#else
#define NVMTL_DEVTMP(lit) lit
#endif
