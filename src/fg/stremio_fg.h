/*
 * stremio_fg: DLSS Frame Generation bridge for mpv's vf_dlssfg filter.
 *
 * This header is the only contract between libmpv (built with MinGW/clang) and
 * stremio_fg.dll (built with MSVC, links NVIDIA's NGX static library). It is
 * plain C with COM pointers, so either side can be rebuilt independently.
 * Bump SFG_API_VERSION on any incompatible change.
 *
 * The bridge never ships NVIDIA's runtime. NGX loads nvngx_dlssg.dll from
 * sfg_create_info.runtime_dir; if it is missing, sfg_create() fails and the
 * filter passes video through unchanged.
 *
 * Licensed under GPL-3.0-or-later, like the rest of this repository. Parts of
 * the NGX integration are adapted from Veyra-NRVideo; see veyra/NOTICE.md.
 */
#ifndef STREMIO_FG_H
#define STREMIO_FG_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SFG_API_VERSION 1

#if defined(STREMIO_FG_BUILD)
#define SFG_EXPORT __declspec(dllexport)
#else
#define SFG_EXPORT
#endif

struct ID3D11Device;
struct ID3D11Texture2D;

typedef struct sfg_context sfg_context;

enum sfg_log_level {
    SFG_LOG_ERROR = 0,
    SFG_LOG_WARN = 1,
    SFG_LOG_INFO = 2,
    SFG_LOG_DEBUG = 3,
};

typedef void (*sfg_log_fn)(void *user, int level, const char *message);

enum sfg_colorspace {
    SFG_CSP_BT709 = 0,      // SDR, BT.709 matrix, gamma 2.2
    SFG_CSP_BT601 = 1,      // SDR, BT.601 matrix, gamma 2.2
    SFG_CSP_BT2020_PQ = 2,  // HDR10, BT.2020 matrix, PQ
};

typedef struct sfg_create_info {
    int api_version;              // must be SFG_API_VERSION
    struct ID3D11Device *device;  // mpv's D3D11 device (multithread-protected)
    const wchar_t *runtime_dir;   // folder holding nvngx_dlssg.dll
    int width, height;            // visible video size (decoder textures may be padded)
    int dxgi_format;              // DXGI_FORMAT_NV12 (103) or DXGI_FORMAT_P010 (104)
    int colorspace;               // enum sfg_colorspace
    int full_range;               // 1 if the YUV input uses full range
    int multiplier;               // requested output multiplier, 2..6
    sfg_log_fn log;               // optional
    void *log_user;
} sfg_create_info;

// Number of frames the runtime can output per real frame (2 = 2x), or 0 if
// DLSS-G is unavailable. Reports a reason through info->log. Fills
// *max_multiplier when non-NULL. Does not keep any state.
SFG_EXPORT int sfg_probe(const sfg_create_info *info, int *max_multiplier);

// Creates a session. The effective multiplier may be lower than requested;
// read it back with sfg_multiplier(). Returns NULL on failure.
SFG_EXPORT sfg_context *sfg_create(const sfg_create_info *info);

SFG_EXPORT int sfg_multiplier(const sfg_context *ctx);

// Submits one real frame (texture + array slice, as mpv's IMGFMT_D3D11 holds
// it) and writes the frames that go between the previous real frame and this
// one into out[0..nout-1], oldest first. The output textures must match the
// input format and size and have D3D11_BIND_RENDER_TARGET.
//
// All synchronization is GPU-side on the device's immediate context, so the
// outputs are safe to render as soon as this returns.
//
// Returns the number of frames generated: 0 for the first frame after
// creation or when `reset` is set (scene cut, seek), multiplier-1 otherwise,
// or a negative value on failure (the session is then unusable).
SFG_EXPORT int sfg_push(sfg_context *ctx, struct ID3D11Texture2D *texture,
                        int array_slice, int reset,
                        struct ID3D11Texture2D *const *out, int nout);

SFG_EXPORT void sfg_destroy(sfg_context *ctx);

// Function-pointer table for callers that LoadLibrary() the bridge.
typedef int (*sfg_probe_fn)(const sfg_create_info *, int *);
typedef sfg_context *(*sfg_create_fn)(const sfg_create_info *);
typedef int (*sfg_multiplier_fn)(const sfg_context *);
typedef int (*sfg_push_fn)(sfg_context *, struct ID3D11Texture2D *, int, int,
                           struct ID3D11Texture2D *const *, int);
typedef void (*sfg_destroy_fn)(sfg_context *);

#ifdef __cplusplus
}
#endif

#endif
