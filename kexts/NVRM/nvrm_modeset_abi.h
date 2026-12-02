#pragma once

// The fork's color-range patch changes the layout shared by NVRM and NVRMFB,
// even with automatic output range. Stock headers place the flags at 0x128.
#ifdef __cplusplus
#define NVRM_MODESET_ASSERT static_assert
#else
#define NVRM_MODESET_ASSERT _Static_assert
#endif

NVRM_MODESET_ASSERT(
    __builtin_offsetof(struct NvKmsKapiRequestedModeSetConfig, headRequestedConfig) +
    __builtin_offsetof(struct NvKmsKapiHeadRequestedConfig, flags) == 0x130 &&
    sizeof(struct NvKmsKapiHeadRequestedConfig) == 0x1088 &&
    sizeof(struct NvKmsKapiRequestedModeSetConfig) == 0x4228,
    "Use the matching 620.70.06 NVIDIA headers with the fork's output color range patch");
#undef NVRM_MODESET_ASSERT

__attribute__((used)) static const char nvrmModesetABI[] = "nvrm-modeset-abi:620.70.06:130:1088:4228";
