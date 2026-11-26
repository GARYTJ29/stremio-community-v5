#pragma once

// NGX core host + DLSS Frame Generation backend.
//
// Adapted from Veyra-NRVideo (src/ngx/NgxCoreHost.cpp, src/ngx/DlssFgBackend.cpp,
// include/veyra/ngx/*.h), GPL-3.0. Modified 2026-11-27 for stremio_fg: merged
// into one unit, ANR provider / compatibility session / performance-mode /
// architecture-unlock paths removed, logging routed through a callback.
// See NOTICE.md in this folder.

#include <d3d12.h>
#include <nvsdk_ngx.h>

#include <cstdint>
#include <functional>
#include <string>

namespace sfg::veyra {

// level follows sfg_log_level (0 error .. 3 debug)
using LogFn = std::function<void(int level, const std::string&)>;

// One NGX core per D3D12 device. Feature consumers never call core
// Init/Shutdown themselves; parameter blocks come from here so teardown runs
// in reverse order.
class NgxCoreHost {
public:
    explicit NgxCoreHost(LogFn log) : log_(std::move(log)) {}
    ~NgxCoreHost();
    NgxCoreHost(const NgxCoreHost&) = delete;
    NgxCoreHost& operator=(const NgxCoreHost&) = delete;

    // runtimeDir is both the feature search path (where nvngx_dlssg.dll
    // lives) and the NGX application data path.
    bool initialize(ID3D12Device* device, const std::wstring& runtimeDir,
                    const char* projectId, const char* engineVersion);
    void shutdown();
    bool initialized() const { return initialized_; }
    // stremio_fg shares one core across sessions; it swaps the log target so the
    // core never keeps a callback into a filter that has been freed.
    void setLog(LogFn log) { log_ = std::move(log); }

    NVSDK_NGX_Parameter* allocateParameters();
    void destroyParameters(NVSDK_NGX_Parameter* parameters);

private:
    LogFn log_;
    bool initialized_ = false;
    ID3D12Device* device_ = nullptr;  // non-owning
};

class DlssFgBackend {
public:
    explicit DlssFgBackend(LogFn log) : log_(std::move(log)) {}
    ~DlssFgBackend() { release(); }
    DlssFgBackend(const DlssFgBackend&) = delete;
    DlssFgBackend& operator=(const DlssFgBackend&) = delete;

    struct Capability {
        bool available = false;
        bool needsUpdatedDriver = false;
        int minDriverMajor = -1, minDriverMinor = -1;
        int64_t featureInitResult = 0;
        uint32_t multiFrameCountMax = 0;  // 1 = 2x, 2 = 3x, ...
        int hagsMode = -1;                // HwSchMode registry: 2 = on, 1 = off
    };

    struct CreateDesc {
        uint32_t width, height;
        uint32_t backbufferFormat;  // DXGI_FORMAT
    };

    struct EvalDesc {
        ID3D12Resource* backbuffer;          // current real frame, NON_PIXEL_SHADER_RESOURCE
        ID3D12Resource* depth;               // constant depth (video has none)
        ID3D12Resource* mvecs;               // motion vectors (zero = let DLSS-G's own flow decide)
        ID3D12Resource* outputInterpolated;  // UNORDERED_ACCESS, same format as backbuffer
        bool reset;
        bool hdr;
        uint64_t frameId;  // monotonically increasing real-frame id
        float mvecScaleX, mvecScaleY;
        uint32_t multiFrameCount, multiFrameIndex;  // count excludes the real frame; index is 1-based
    };

    // Needs an initialized NGX core.
    bool queryCapability(Capability& caps);
    bool create(ID3D12GraphicsCommandList* cmdList, NVSDK_NGX_Parameter* params, const CreateDesc& desc);
    bool evaluate(ID3D12GraphicsCommandList* cmdList, NVSDK_NGX_Parameter* params, const EvalDesc& desc);
    bool release();
    bool created() const { return handle_ != nullptr; }

private:
    LogFn log_;
    NVSDK_NGX_Handle* handle_ = nullptr;
    uint32_t width_ = 0, height_ = 0;
    uint64_t evaluateCount_ = 0;
    // A runtime access violation or failed Evaluate poisons the feature;
    // never call the same handle again after that.
    bool fatal_ = false;
};

const char* ngxResultString(uint64_t result);

}  // namespace sfg::veyra
