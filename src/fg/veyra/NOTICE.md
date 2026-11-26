# Code adapted from Veyra-NRVideo

The files in this folder are derived from **Veyra-NRVideo**
(<https://github.com/Likely7/Veyra-NRVideo>), licensed under the GNU General
Public License v3.0. They remain under GPL-3.0, like this repository.

Source commit: `c4c4be1f` (Veyra 2.2.1).

| File here | Derived from |
|---|---|
| `dlssg.h`, `dlssg.cpp` | `src/ngx/NgxCoreHost.cpp`, `src/ngx/DlssFgBackend.cpp`, `include/veyra/ngx/NgxCoreHost.h`, `include/veyra/ngx/DlssFgBackend.h` |

Also adapted, in `../stremio_fg.cpp`: the constant depth / zero motion inputs
and the DLSS-G call sequence used by Veyra's `src/pipeline/EnhanceGraph.cpp`.

## Changes (2026-11-27)

- Merged the NGX core host and the DLSS-G backend into one unit, in a new
  namespace (`sfg::veyra`).
- Removed the ANR provider, the FG compatibility session, DLSS-G performance
  ("lite") mode, and all architecture-unlock / NVAPI spoofing paths.
  Frame generation only runs where NVIDIA's runtime supports it natively.
- Replaced Veyra's logger and `Status` type with a logging callback and
  `bool` results.
- Updated for DLSS SDK 310.9.16 (`nvsdk_ngx_helpers_dlssg_d3d.h`).

## Not included

No NVIDIA SDK headers, libraries or runtimes are stored in this repository.
The build fetches the public DLSS SDK headers and static library
(`deps/dlss-sdk`, git-ignored), and users supply `nvngx_dlssg.dll` themselves.

This project is not affiliated with or endorsed by Veyra.
