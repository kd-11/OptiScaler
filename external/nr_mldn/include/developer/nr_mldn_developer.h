// Generated from the MLDN SDK contract -- do not edit.
// MLDN SDK: the developer build of nr_mldn.dll (contract 0.1.0-dev): its extra entry points, flags and
// setting keys. The public build has none of them: the calls aren't exported, the flags are ignored
// (MLDN_WARN_IGNORED) and the keys read as unknown (MLDN_ERROR_NOT_FOUND). Not part of the public SDK.
#pragma once

#include "nr_mldn.h"

#ifdef __cplusplus
extern "C" {
#endif

// MlDnInstanceFlags: the developer build's values
enum
{
    MLDN_INSTANCE_FLAG_DEVELOPER = 1,  // Enables mldnRegisterModel (external model blobs, status development). Never set by shipping games.
    MLDN_INSTANCE_FLAG_LOCKED_SETTINGS = 2  // With DEVELOPER: also list and accept the settings a model version locks (MLDN_SETTING_FLAG_LOCKED), for tuning an untuned version. Ignored without DEVELOPER.
};

// MlDnModelStatus: the developer build's values
enum
{
    MLDN_MODEL_STATUS_DEVELOPMENT = 2  // Registered through mldnRegisterModel; never the default.
};

// MlDnVerdict: the developer build's values
enum
{
    MLDN_VERDICT_INVALID = 3  // The blob is malformed (registered models only).
};

// MlDnSettingFlags: the developer build's values
enum
{
    MLDN_SETTING_FLAG_LOCKED = 4  // Not a tunable of this model version: held at its default. Listed and settable only on a DEVELOPER | LOCKED_SETTINGS instance; elsewhere the key reads as unknown (MLDN_ERROR_NOT_FOUND).
};

// MLDN_INSTANCE_FLAG_DEVELOPER only: an external v4 or legacy v2 / v3 blob, status development. The bytes are copied.
// (since 0.0.1)
typedef MlDnResult(MLDN_CALL* PFN_mldnRegisterModel)(MlDnInstance instance, const void* data, size_t size, MlDnModelSelector* id);

#ifndef MLDN_NO_PROTOTYPES
MLDN_API MlDnResult MLDN_CALL mldnRegisterModel(MlDnInstance instance, const void* data, size_t size, MlDnModelSelector* id);
#endif

// Setting keys the developer build lists and accepts (tuning and debug); the public build keeps them at
// the model version's default.
#define MLDN_SETTING_SDK_DEBUG_PIPELINE "sdk.debug.pipeline"
#define MLDN_SETTING_SDK_DEBUG_POST_STRENGTH "sdk.debug.post_strength"
#define MLDN_SETTING_SDK_DEBUG_CONV_PATH "sdk.debug.conv_path"
#define MLDN_SETTING_SDK_DEBUG_FUSED_RECURRENT "sdk.debug.fused_recurrent"
#define MLDN_SETTING_SDK_DEBUG_RECURRENT_CONV_MASK "sdk.debug.recurrent_conv_mask"
#define MLDN_SETTING_V7_DISPLAY_ROWS "v7.display.rows"
#define MLDN_SETTING_V7_DISPLAY_FIXED_GRID "v7.display.fixed_grid"
#define MLDN_SETTING_V7_DISPLAY_RADIANCE_FRAMES "v7.display.radiance_frames"
#define MLDN_SETTING_V7_DISPLAY_ALBEDO_FRAMES "v7.display.albedo_frames"
#define MLDN_SETTING_V7_HISTORY_SPARSE_CLAMPS "v7.history.sparse_clamps"
#define MLDN_SETTING_V7_HISTORY_JITTER "v7.history.jitter"
#define MLDN_SETTING_V7_DEBUG_OUTPUT "v7.debug.output"
#define MLDN_SETTING_V7_DEBUG_GATE_LOW "v7.debug.gate_low"
#define MLDN_SETTING_V7_DEBUG_GATE_HIGH "v7.debug.gate_high"
#define MLDN_SETTING_V10_PERF_TILED_DISPATCH "v10.perf.tiled_dispatch"
#define MLDN_SETTING_V10_ALBEDO_STOP "v10.albedo_stop"
#define MLDN_SETTING_V10_HISTORY_JITTER "v10.history.jitter"
#define MLDN_SETTING_V10_DEBUG_REFERENCE "v10.debug.reference"

// The developer entry points of a DLL mldnLoaderOpen opened (include nr_mldn_loader.h first).
// MLDN_ERROR_NOT_FOUND: a public build, which exports none of them.
#ifdef MLDN_LOADER_H
typedef struct MlDnDeveloperLoader
{
    PFN_mldnRegisterModel RegisterModel;
} MlDnDeveloperLoader;

static inline MlDnResult mldnDeveloperLoaderOpen(MlDnDeveloperLoader* developer, const MlDnLoader* loader)
{
    memset(developer, 0, sizeof(*developer));
    if (!loader->module)
        return MLDN_ERROR_NOT_FOUND;
    *(void**)&developer->RegisterModel = (void*)GetProcAddress(loader->module, "mldnRegisterModel");
    if (!developer->RegisterModel) { memset(developer, 0, sizeof(*developer)); return MLDN_ERROR_NOT_FOUND; }
    return MLDN_SUCCESS;
}
#endif

#ifdef __cplusplus
}
#endif
