// stremio_fg.dll: runs DLSS Frame Generation on mpv's D3D11 video frames.
//
// mpv decodes and renders through D3D11; DLSS-G only exists for D3D12 (and
// Vulkan). Per real frame:
//
//   D3D11  video processor: decoder YUV slice -> shared RGB texture
//          Signal(fence)                                       --+
//   D3D12  Wait(fence); DLSS-G evaluate x (multiplier-1)         |  same shared
//          -> shared RGB outputs; Signal(fence)                  |  fence, values
//   D3D11  Wait(fence); video processor: RGB outputs -> YUV    --+  only increase
//          textures supplied by mpv
//
// Every wait is queued on the GPU; the CPU only waits when it reuses a D3D12
// command allocator from two frames back. Real frames are never touched, only
// the generated ones go through RGB and back.
//
// GPL-3.0-or-later. DLSS-G parameter handling adapted from Veyra-NRVideo,
// see veyra/NOTICE.md.

#define STREMIO_FG_BUILD
#include "stremio_fg.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <string>
#include <vector>

#include "veyra/dlssg.h"

using Microsoft::WRL::ComPtr;

namespace {

// Identifies this application to NGX (ENGINE_TYPE_CUSTOM wants a GUID).
constexpr const char* kNgxProjectId = "5d6b3a8e-2f41-4c7b-9e0d-6a1f3c8b2e57";
constexpr const char* kNgxEngineVersion = "1.0";
constexpr int kMaxGenerated = 5;  // DLSS-G API limit (6x)

struct Logger {
    sfg_log_fn fn = nullptr;
    void* user = nullptr;
    void operator()(int level, const std::string& msg) const
    {
        if (fn)
            fn(user, level, msg.c_str());
    }
};

std::string hr_str(HRESULT hr) { return std::format("0x{:08X}", unsigned(hr)); }

struct ColorSpaces {
    DXGI_COLOR_SPACE_TYPE yuv;
    DXGI_COLOR_SPACE_TYPE rgb;
    DXGI_FORMAT rgbFormat;
    bool hdr;
};

bool color_spaces_for(const sfg_create_info& info, ColorSpaces& out)
{
    switch (info.colorspace) {
    case SFG_CSP_BT709:
        out = {info.full_range ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709
                               : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709,
               DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, DXGI_FORMAT_R8G8B8A8_UNORM, false};
        break;
    case SFG_CSP_BT601:
        out = {info.full_range ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_NONE_P709_X601
                               : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601,
               DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, DXGI_FORMAT_R8G8B8A8_UNORM, false};
        break;
    case SFG_CSP_BT2020_PQ:
        if (info.full_range)
            return false;
        out = {DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020,
               DXGI_FORMAT_R10G10B10A2_UNORM, true};
        break;
    default:
        return false;
    }
    // 10-bit SDR keeps 10 bits through DLSS-G.
    if (!out.hdr && info.dxgi_format == DXGI_FORMAT_P010)
        out.rgbFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
    return true;
}

// RGB -> planar YUV (NV12/P010) with two pixel-shader passes: Y at full size
// into plane 0, CbCr from a 2x2 average into plane 1. Used when the video
// processor refuses that direction (NVIDIA: RGB10 PQ -> P010). Runs under a
// private ID3DDeviceContextState, so mpv's own D3D11 state is never touched.
constexpr const char* kYuvShader = R"(
Texture2D<float4> src : register(t0);
cbuffer C : register(b0) { float4 kY; float4 kU; float4 kV; float4 norm; };
// kY/kU/kV.xyz: RGB -> Y'/Cb/Cr; norm: Y scale, Y offset, C scale, C offset
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float ps_y(float4 p : SV_Position) : SV_Target {
    float3 c = src.Load(int3(p.xy, 0)).rgb;
    return dot(c, kY.xyz) * norm.x + norm.y;
}
float2 ps_uv(float4 p : SV_Position) : SV_Target {
    int2 q = int2(p.xy) * 2;
    float3 c = (src.Load(int3(q, 0)).rgb + src.Load(int3(q + int2(1, 0), 0)).rgb +
                src.Load(int3(q + int2(0, 1), 0)).rgb + src.Load(int3(q + int2(1, 1), 0)).rgb) * 0.25;
    return float2(dot(c, kU.xyz), dot(c, kV.xyz)) * norm.z + norm.w;
}
)";

class YuvWriter {
public:
    bool init(ID3D11Device* dev, const sfg_create_info& info, const Logger& log)
    {
        ComPtr<ID3D11Device1> dev1;
        if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dev1))))
            return false;
        auto compile = [&](const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
            ComPtr<ID3DBlob> err;
            const HRESULT hr = D3DCompile(kYuvShader, std::strlen(kYuvShader), "sfg_yuv", nullptr, nullptr, entry,
                                          target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out, &err);
            if (FAILED(hr))
                log(SFG_LOG_ERROR, std::format("YUV shader {} failed: {}", entry,
                                               err ? static_cast<const char*>(err->GetBufferPointer()) : hr_str(hr)));
            return SUCCEEDED(hr);
        };
        ComPtr<ID3DBlob> vsb, psy, psuv;
        if (!compile("vs", "vs_5_0", vsb) || !compile("ps_y", "ps_5_0", psy) || !compile("ps_uv", "ps_5_0", psuv))
            return false;
        if (FAILED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs_)) ||
            FAILED(dev->CreatePixelShader(psy->GetBufferPointer(), psy->GetBufferSize(), nullptr, &psY_)) ||
            FAILED(dev->CreatePixelShader(psuv->GetBufferPointer(), psuv->GetBufferSize(), nullptr, &psUV_)))
            return false;

        // BT.709 / BT.601 / BT.2020 NCL luma weights.
        const bool p010 = info.dxgi_format == DXGI_FORMAT_P010;
        const float kr = info.colorspace == SFG_CSP_BT2020_PQ ? 0.2627f
                         : info.colorspace == SFG_CSP_BT601    ? 0.299f
                                                                : 0.2126f;
        const float kb = info.colorspace == SFG_CSP_BT2020_PQ ? 0.0593f
                         : info.colorspace == SFG_CSP_BT601    ? 0.114f
                                                                : 0.0722f;
        const float kg = 1.0f - kr - kb;
        // Code values -> UNORM of the plane format (P010 keeps 10 bits high in 16).
        const float bits = p010 ? 1023.0f : 255.0f;
        const float unorm = p010 ? 64.0f / 65535.0f : 1.0f / 255.0f;
        const float lo = p010 ? 4.0f : 1.0f;  // limited range scales with bit depth
        const float ys = info.full_range ? bits : 219.0f * lo;
        const float yo = info.full_range ? 0.0f : 16.0f * lo;
        const float cs = info.full_range ? bits : 224.0f * lo;
        const float co = 128.0f * lo;
        struct alignas(16) {
            float kY[4], kU[4], kV[4], norm[4];
        } c = {{kr, kg, kb, 0},
               {-kr / (2 * (1 - kb)), -kg / (2 * (1 - kb)), 0.5f, 0},
               {0.5f, -kg / (2 * (1 - kr)), -kb / (2 * (1 - kr)), 0},
               {ys * unorm, yo * unorm, cs * unorm, co * unorm}};
        D3D11_BUFFER_DESC bd{sizeof(c), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA sd{&c, 0, 0};
        if (FAILED(dev->CreateBuffer(&bd, &sd, &cb_)))
            return false;

        yFmt_ = p010 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
        uvFmt_ = p010 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
        w_ = info.width;
        h_ = info.height;
        const D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
        if (FAILED(dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr,
                                                  &state_)))
            return false;
        return true;
    }

    // mpv's VO thread renders on this same immediate context. With
    // multithread protection on (mpv's d3d11va hwdec enables it), holding the
    // device lock across swap-in / draw / swap-out makes the sequence atomic
    // to the VO: its calls land either before or after, always in its own
    // state, never ours.
    bool draw(ID3D11Device* dev, ID3D11DeviceContext1* ctx, ID3D11Texture2D* rgb, ID3D11Texture2D* yuv)
    {
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&mt))))
            mt->Enter();
        const bool ok = drawLocked(dev, ctx, rgb, yuv);
        if (mt)
            mt->Leave();
        return ok;
    }

private:
    bool drawLocked(ID3D11Device* dev, ID3D11DeviceContext1* ctx, ID3D11Texture2D* rgb, ID3D11Texture2D* yuv)
    {
        ComPtr<ID3D11ShaderResourceView> srv;
        ComPtr<ID3D11RenderTargetView> rtvY, rtvUV;
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        rd.Format = yFmt_;
        if (FAILED(dev->CreateShaderResourceView(rgb, nullptr, &srv)) ||
            FAILED(dev->CreateRenderTargetView(yuv, &rd, &rtvY)))
            return false;
        rd.Format = uvFmt_;
        if (FAILED(dev->CreateRenderTargetView(yuv, &rd, &rtvUV)))
            return false;

        ComPtr<ID3DDeviceContextState> previous;
        ctx->SwapDeviceContextState(state_.Get(), &previous);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs_.Get(), nullptr, 0);
        ID3D11ShaderResourceView* srvs[] = {srv.Get()};
        ID3D11Buffer* cbs[] = {cb_.Get()};
        ctx->PSSetShaderResources(0, 1, srvs);
        ctx->PSSetConstantBuffers(0, 1, cbs);

        D3D11_VIEWPORT vp{0, 0, float(w_), float(h_), 0, 1};
        ID3D11RenderTargetView* y[] = {rtvY.Get()};
        ctx->OMSetRenderTargets(1, y, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->PSSetShader(psY_.Get(), nullptr, 0);
        ctx->Draw(3, 0);

        vp.Width = float(w_ / 2);
        vp.Height = float(h_ / 2);
        ID3D11RenderTargetView* uv[] = {rtvUV.Get()};
        ctx->OMSetRenderTargets(1, uv, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->PSSetShader(psUV_.Get(), nullptr, 0);
        ctx->Draw(3, 0);

        // Unbind so the outputs aren't held as render targets in our state.
        ID3D11RenderTargetView* none[] = {nullptr};
        ID3D11ShaderResourceView* noSrv[] = {nullptr};
        ctx->OMSetRenderTargets(1, none, nullptr);
        ctx->PSSetShaderResources(0, 1, noSrv);
        ctx->SwapDeviceContextState(previous.Get(), nullptr);
        return true;
    }

    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> psY_, psUV_;
    ComPtr<ID3D11Buffer> cb_;
    ComPtr<ID3DDeviceContextState> state_;
    DXGI_FORMAT yFmt_ = DXGI_FORMAT_UNKNOWN, uvFmt_ = DXGI_FORMAT_UNKNOWN;
    int w_ = 0, h_ = 0;
};

bool runtime_present(const sfg_create_info& info, const Logger& log)
{
    if (!info.runtime_dir || !*info.runtime_dir) {
        log(SFG_LOG_ERROR, "no runtime directory given");
        return false;
    }
    std::error_code ec;
    const auto dll = std::filesystem::path(info.runtime_dir) / L"nvngx_dlssg.dll";
    if (!std::filesystem::exists(dll, ec)) {
        log(SFG_LOG_WARN, std::format("nvngx_dlssg.dll not found in {}; frame generation disabled",
                                      std::filesystem::path(info.runtime_dir).string()));
        return false;
    }
    return true;
}

ComPtr<ID3D12Device> create_d3d12_on_same_adapter(ID3D11Device* d11, const Logger& log)
{
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (FAILED(d11->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) || FAILED(dxgiDevice->GetAdapter(&adapter)) ||
        FAILED(adapter->GetDesc(&desc))) {
        log(SFG_LOG_ERROR, "cannot identify the D3D11 adapter");
        return nullptr;
    }
    if (desc.VendorId != 0x10DE) {
        log(SFG_LOG_WARN, std::format("adapter vendor 0x{:04X} is not NVIDIA; DLSS-G unavailable", desc.VendorId));
        return nullptr;
    }
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter12;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumAdapterByLuid(desc.AdapterLuid, IID_PPV_ARGS(&adapter12)))) {
        log(SFG_LOG_ERROR, "cannot open the adapter for D3D12");
        return nullptr;
    }
    ComPtr<ID3D12Device> d12;
    const HRESULT hr = D3D12CreateDevice(adapter12.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d12));
    if (FAILED(hr)) {
        log(SFG_LOG_ERROR, std::format("D3D12CreateDevice failed {}", hr_str(hr)));
        return nullptr;
    }
    return d12;
}

// NGX init/shutdown is per D3D12 device and not reference-counted, and
// D3D12CreateDevice hands back the same device for the same adapter, so every
// session (and sfg_probe) talks to one device. With a core per session, freeing
// any one of them -- e.g. the parked session evicted when the next file parks
// its own -- ran NVSDK_NGX_D3D12_Shutdown1 under the live session, whose next
// evaluate then failed with FAIL_NotInitialized. One core per device instead,
// shut down when its last user lets go.
std::recursive_mutex g_coreMutex;
std::map<ID3D12Device*, std::weak_ptr<sfg::veyra::NgxCoreHost>> g_cores;

void silent_log(int, const std::string&) {}

std::shared_ptr<sfg::veyra::NgxCoreHost> acquire_core(ID3D12Device* d12, const std::wstring& runtimeDir,
                                                      const sfg::veyra::LogFn& log)
{
    std::lock_guard lock(g_coreMutex);
    if (auto it = g_cores.find(d12); it != g_cores.end()) {
        if (auto core = it->second.lock())
            return core;
        g_cores.erase(it);
    }
    // Shutdown runs in the deleter, under the same lock, so a new core can't
    // initialize while an old one on this device is still shutting down.
    // (Recursive: the last reference can drop while this function holds it.)
    std::shared_ptr<sfg::veyra::NgxCoreHost> core(new sfg::veyra::NgxCoreHost(log),
                                                  [](sfg::veyra::NgxCoreHost* c) {
                                                      std::lock_guard l(g_coreMutex);
                                                      delete c;
                                                  });
    const bool ok = core->initialize(d12, runtimeDir, kNgxProjectId, kNgxEngineVersion);
    // `log` belongs to the caller and may not outlive it.
    core->setLog(silent_log);
    if (!ok)
        return nullptr;
    g_cores[d12] = core;
    return core;
}

}  // namespace

struct sfg_context {
    Logger log;
    sfg_create_info info{};
    std::wstring runtimeDir;
    ColorSpaces csp{};
    int multiplier = 1;

    // D3D11 (mpv's device)
    ComPtr<ID3D11Device> d11;
    ComPtr<ID3D11Device1> d11_1;
    ComPtr<ID3D11Device5> d11_5;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11DeviceContext1> ctx1;
    ComPtr<ID3D11DeviceContext4> ctx4;
    YuvWriter yuvShader;
    bool shaderToYuv = false;  // video processor can't do RGB -> YUV here
    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext1> vctx;
    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum;
    ComPtr<ID3D11VideoProcessor> toRgb, toYuv;
    ComPtr<ID3D11Fence> fence11;

    // D3D12
    ComPtr<ID3D12Device> d12;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc[2];
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence12;
    HANDLE fenceEvent = nullptr;
    uint64_t fenceValue = 0;
    uint64_t allocFence[2] = {};

    // Shared textures: index [i] has a D3D12 resource and its D3D11 view.
    ComPtr<ID3D12Resource> real12[2], gen12[kMaxGenerated];
    ComPtr<ID3D11Texture2D> real11[2], gen11[kMaxGenerated];
    ComPtr<ID3D11VideoProcessorOutputView> realOut[2];
    ComPtr<ID3D11VideoProcessorInputView> genIn[kMaxGenerated];
    ComPtr<ID3D12Resource> depth, mvecs;

    std::shared_ptr<sfg::veyra::NgxCoreHost> core;  // shared per device, see acquire_core
    std::unique_ptr<sfg::veyra::DlssFgBackend> fg;
    NVSDK_NGX_Parameter* params = nullptr;

    uint64_t realFrames = 0;
    bool havePrevious = false;
    bool failed = false;

    ~sfg_context()
    {
        if (d12 && queue && fence12)
            waitIdle();
        if (fg)
            fg->release();
        if (core && params)
            core->destroyParameters(params);
        fg.reset();
        core.reset();
        if (fenceEvent)
            CloseHandle(fenceEvent);
    }

    // Reads `log` at call time, not creation time: a parked session gets a new
    // log target when it's reused, and the old one may point into a freed filter.
    sfg::veyra::LogFn logFn()
    {
        return [this](int level, const std::string& m) { log(level, m); };
    }

    bool waitFor(uint64_t value)
    {
        if (fence12->GetCompletedValue() >= value)
            return true;
        if (FAILED(fence12->SetEventOnCompletion(value, fenceEvent)))
            return false;
        return WaitForSingleObject(fenceEvent, 5000) == WAIT_OBJECT_0;
    }

    bool waitIdle()
    {
        const uint64_t v = ++fenceValue;
        return SUCCEEDED(queue->Signal(fence12.Get(), v)) && waitFor(v);
    }

    bool initD3D12();
    bool initShared();
    bool initVideoProcessors();
    bool initDlssg();
    ComPtr<ID3D12Resource> makeShared(DXGI_FORMAT fmt, ComPtr<ID3D11Texture2D>& view11);
    bool uploadConstant(ID3D12Resource* dst, DXGI_FORMAT fmt, const void* texel, uint32_t texelSize);
    bool beginList(int slot);
    bool submitList(int slot);
    bool blt(ID3D11VideoProcessor* vp, ID3D11VideoProcessorInputView* in, ID3D11VideoProcessorOutputView* out);
    int push(ID3D11Texture2D* tex, int slice, bool reset, ID3D11Texture2D* const* out, int nout);
};

bool sfg_context::initD3D12()
{
    d12 = create_d3d12_on_same_adapter(d11.Get(), log);
    if (!d12)
        return false;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(d12->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))))
        return false;
    for (auto& a : alloc)
        if (FAILED(d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))))
            return false;
    if (FAILED(d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[0].Get(), nullptr,
                                      IID_PPV_ARGS(&list))))
        return false;
    list->Close();

    // One fence, shared with D3D11, carries both directions of the handoff.
    if (FAILED(d12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence12))))
        return false;
    HANDLE handle = nullptr;
    HRESULT hr = d12->CreateSharedHandle(fence12.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
    if (FAILED(hr)) {
        log(SFG_LOG_ERROR, std::format("shared fence handle failed {}", hr_str(hr)));
        return false;
    }
    hr = d11_5->OpenSharedFence(handle, IID_PPV_ARGS(&fence11));
    CloseHandle(handle);
    if (FAILED(hr)) {
        log(SFG_LOG_ERROR, std::format("D3D11 OpenSharedFence failed {}", hr_str(hr)));
        return false;
    }
    fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return fenceEvent != nullptr;
}

ComPtr<ID3D12Resource> sfg_context::makeShared(DXGI_FORMAT fmt, ComPtr<ID3D11Texture2D>& view11)
{
    // Created on the D3D11 side and opened in D3D12: the reverse direction
    // (D3D12 committed resource opened by D3D11) fails with E_INVALIDARG for
    // RT+UAV textures on NVIDIA drivers.
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(info.width);
    td.Height = UINT(info.height);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    HRESULT hr = d11->CreateTexture2D(&td, nullptr, &view11);
    if (FAILED(hr)) {
        log(SFG_LOG_ERROR, std::format("shared texture {}x{} fmt={} failed {}", info.width, info.height, int(fmt),
                                       hr_str(hr)));
        return nullptr;
    }
    ComPtr<IDXGIResource1> dxgiRes;
    HANDLE handle = nullptr;
    if (FAILED(view11.As(&dxgiRes)) ||
        FAILED(hr = dxgiRes->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                nullptr, &handle))) {
        log(SFG_LOG_ERROR, std::format("CreateSharedHandle failed {}", hr_str(hr)));
        return nullptr;
    }
    ComPtr<ID3D12Resource> res;
    hr = d12->OpenSharedHandle(handle, IID_PPV_ARGS(&res));
    CloseHandle(handle);
    if (FAILED(hr)) {
        log(SFG_LOG_ERROR, std::format("D3D12 OpenSharedHandle failed {}", hr_str(hr)));
        return nullptr;
    }
    return res;
}

bool sfg_context::uploadConstant(ID3D12Resource* dst, DXGI_FORMAT fmt, const void* texel, uint32_t texelSize)
{
    const uint32_t pitch = (uint32_t(info.width) * texelSize + 255u) & ~255u;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = UINT64(pitch) * UINT64(info.height);
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> upload;
    if (FAILED(d12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                            nullptr, IID_PPV_ARGS(&upload))))
        return false;
    uint8_t* mapped = nullptr;
    if (FAILED(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped))))
        return false;
    for (int y = 0; y < info.height; ++y)
        for (int x = 0; x < info.width; ++x)
            std::memcpy(mapped + size_t(y) * pitch + size_t(x) * texelSize, texel, texelSize);
    upload->Unmap(0, nullptr);

    if (!beginList(0))
        return false;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = upload.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint = {fmt, UINT(info.width), UINT(info.height), 1, pitch};
    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
    dstLoc.pResource = dst;
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&dstLoc, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {dst, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    list->ResourceBarrier(1, &b);
    return submitList(0) && waitIdle();
}

bool sfg_context::initShared()
{
    for (int i = 0; i < 2; ++i)
        if (!(real12[i] = makeShared(csp.rgbFormat, real11[i])))
            return false;
    for (int i = 0; i < multiplier - 1; ++i)
        if (!(gen12[i] = makeShared(csp.rgbFormat, gen11[i])))
            return false;

    // Video has no depth and we pass no motion: DLSS-G then relies on its own
    // optical flow. Constant far depth (0.9) and zero motion, as Veyra uses.
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = UINT64(info.width);
    rd.Height = UINT(info.height);
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Format = DXGI_FORMAT_R32_FLOAT;
    if (FAILED(d12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                            nullptr, IID_PPV_ARGS(&depth))))
        return false;
    rd.Format = DXGI_FORMAT_R16G16_FLOAT;
    if (FAILED(d12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                            nullptr, IID_PPV_ARGS(&mvecs))))
        return false;
    const float farDepth = 0.9f;
    const uint16_t zeroMotion[2] = {0, 0};
    return uploadConstant(depth.Get(), DXGI_FORMAT_R32_FLOAT, &farDepth, 4) &&
           uploadConstant(mvecs.Get(), DXGI_FORMAT_R16G16_FLOAT, zeroMotion, 4);
}

bool sfg_context::initVideoProcessors()
{
    if (FAILED(d11.As(&vdev)))
        return false;
    ComPtr<ID3D11VideoContext> vc;
    if (FAILED(ctx.As(&vc)) || FAILED(vc.As(&vctx))) {
        log(SFG_LOG_ERROR, "ID3D11VideoContext1 unavailable");
        return false;
    }
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputWidth = UINT(info.width);
    cd.InputHeight = UINT(info.height);
    cd.OutputWidth = UINT(info.width);
    cd.OutputHeight = UINT(info.height);
    cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
    HRESULT hr = vdev->CreateVideoProcessorEnumerator(&cd, &vpEnum);
    if (FAILED(hr)) {
        log(SFG_LOG_ERROR, std::format("CreateVideoProcessorEnumerator failed {}", hr_str(hr)));
        return false;
    }

    // Both directions must be supported without silent approximation.
    ComPtr<ID3D11VideoProcessorEnumerator1> e1;
    if (SUCCEEDED(vpEnum.As(&e1))) {
        const DXGI_FORMAT yuvFmt = DXGI_FORMAT(info.dxgi_format);
        BOOL toRgbOk = FALSE, toYuvOk = FALSE;
        e1->CheckVideoProcessorFormatConversion(yuvFmt, csp.yuv, csp.rgbFormat, csp.rgb, &toRgbOk);
        e1->CheckVideoProcessorFormatConversion(csp.rgbFormat, csp.rgb, yuvFmt, csp.yuv, &toYuvOk);
        if (!toRgbOk) {
            log(SFG_LOG_ERROR, std::format("video processor cannot convert colorspace {} -> {}", int(csp.yuv),
                                           int(csp.rgb)));
            return false;
        }
        if (!toYuvOk) {
            log(SFG_LOG_INFO, std::format("video processor cannot convert colorspace {} -> {}; using shaders",
                                          int(csp.rgb), int(csp.yuv)));
            if (!yuvShader.init(d11.Get(), info, log))
                return false;
            shaderToYuv = true;
        }
    }

    for (ComPtr<ID3D11VideoProcessor>* vp : {std::addressof(toRgb), std::addressof(toYuv)}) {
        hr = vdev->CreateVideoProcessor(vpEnum.Get(), 0, vp->GetAddressOf());
        if (FAILED(hr)) {
            log(SFG_LOG_ERROR, std::format("CreateVideoProcessor failed {}", hr_str(hr)));
            return false;
        }
        ID3D11VideoProcessor* p = vp->Get();
        const RECT rc{0, 0, info.width, info.height};
        vctx->VideoProcessorSetStreamSourceRect(p, 0, TRUE, &rc);
        vctx->VideoProcessorSetStreamDestRect(p, 0, TRUE, &rc);
        vctx->VideoProcessorSetOutputTargetRect(p, TRUE, &rc);
        vctx->VideoProcessorSetStreamFrameFormat(p, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        vctx->VideoProcessorSetStreamOutputRate(p, 0, D3D11_VIDEO_PROCESSOR_OUTPUT_RATE_NORMAL, FALSE, nullptr);
        // Stops drivers from applying their own "enhancements".
        vctx->VideoProcessorSetStreamAutoProcessingMode(p, 0, FALSE);
    }
    vctx->VideoProcessorSetStreamColorSpace1(toRgb.Get(), 0, csp.yuv);
    vctx->VideoProcessorSetOutputColorSpace1(toRgb.Get(), csp.rgb);
    vctx->VideoProcessorSetStreamColorSpace1(toYuv.Get(), 0, csp.rgb);
    vctx->VideoProcessorSetOutputColorSpace1(toYuv.Get(), csp.yuv);

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od{};
    od.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    for (int i = 0; i < 2; ++i)
        if (FAILED(vdev->CreateVideoProcessorOutputView(real11[i].Get(), vpEnum.Get(), &od, &realOut[i])))
            return false;
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC id{};
    id.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    for (int i = 0; i < multiplier - 1; ++i)
        if (FAILED(vdev->CreateVideoProcessorInputView(gen11[i].Get(), vpEnum.Get(), &id, &genIn[i])))
            return false;
    return true;
}

bool sfg_context::beginList(int slot)
{
    if (!waitFor(allocFence[slot]))
        return false;
    return SUCCEEDED(alloc[slot]->Reset()) && SUCCEEDED(list->Reset(alloc[slot].Get(), nullptr));
}

bool sfg_context::submitList(int slot)
{
    if (FAILED(list->Close()))
        return false;
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    allocFence[slot] = ++fenceValue;
    return SUCCEEDED(queue->Signal(fence12.Get(), allocFence[slot]));
}

bool sfg_context::initDlssg()
{
    core = acquire_core(d12.Get(), runtimeDir, logFn());
    if (!core)
        return false;
    fg = std::make_unique<sfg::veyra::DlssFgBackend>(logFn());
    sfg::veyra::DlssFgBackend::Capability caps;
    if (!fg->queryCapability(caps)) {
        if (caps.hagsMode == 1)
            log(SFG_LOG_ERROR, "DLSS-G needs Hardware-accelerated GPU scheduling (Windows Settings > Display > Graphics)");
        else if (caps.needsUpdatedDriver)
            log(SFG_LOG_ERROR, std::format("DLSS-G needs a newer NVIDIA driver ({}.{}+)", caps.minDriverMajor,
                                           caps.minDriverMinor));
        else
            log(SFG_LOG_ERROR, "DLSS-G not available on this GPU (RTX 40 series or newer required)");
        return false;
    }
    const int maxMul = int(std::min<uint32_t>(caps.multiFrameCountMax, kMaxGenerated)) + 1;
    multiplier = std::clamp(info.multiplier, 2, std::max(2, maxMul));
    if (multiplier < info.multiplier)
        log(SFG_LOG_WARN, std::format("{}x requested, this GPU supports up to {}x", info.multiplier, maxMul));
    return true;
}

sfg_context* create_context(const sfg_create_info* info)
{
    Logger log{info ? info->log : nullptr, info ? info->log_user : nullptr};
    if (!info || info->api_version != SFG_API_VERSION || !info->device || info->width < 64 || info->height < 64 ||
        (info->dxgi_format != DXGI_FORMAT_NV12 && info->dxgi_format != DXGI_FORMAT_P010)) {
        log(SFG_LOG_ERROR, "invalid create arguments");
        return nullptr;
    }
    if (!runtime_present(*info, log))
        return nullptr;

    auto c = std::make_unique<sfg_context>();
    c->log = log;
    c->info = *info;
    c->runtimeDir = info->runtime_dir;
    c->info.runtime_dir = c->runtimeDir.c_str();
    if (!color_spaces_for(*info, c->csp)) {
        log(SFG_LOG_ERROR, "unsupported colorspace");
        return nullptr;
    }
    c->d11 = info->device;
    if (FAILED(c->d11.As(&c->d11_1)) || FAILED(c->d11.As(&c->d11_5))) {
        log(SFG_LOG_ERROR, "D3D11.4 device interfaces unavailable (Windows 10 1703+ required)");
        return nullptr;
    }
    c->d11->GetImmediateContext(&c->ctx);
    if (FAILED(c->ctx.As(&c->ctx1)) || FAILED(c->ctx.As(&c->ctx4))) {
        log(SFG_LOG_ERROR, "ID3D11DeviceContext4 unavailable");
        return nullptr;
    }

    if (!c->initD3D12() || !c->initDlssg())
        return nullptr;

    // Veyra found the runtime must create (and first evaluate) before any
    // D3D12 descriptor views exist. This bridge creates no views at all, and
    // the first sfg_push() evaluates with reset set, which is the warm-up.
    if (!c->initShared())
        return nullptr;
    sfg::veyra::DlssFgBackend::CreateDesc fd{uint32_t(info->width), uint32_t(info->height),
                                             uint32_t(c->csp.rgbFormat)};
    c->params = c->core->allocateParameters();
    if (!c->params || !c->beginList(0))
        return nullptr;
    if (!c->fg->create(c->list.Get(), c->params, fd)) {
        c->list->Close();
        return nullptr;
    }
    if (!c->submitList(0) || !c->waitIdle())
        return nullptr;

    if (!c->initVideoProcessors())
        return nullptr;

    log(SFG_LOG_INFO, std::format("DLSS-G ready {}x{} {} {}x", info->width, info->height,
                                  c->csp.hdr ? "HDR10" : "SDR", c->multiplier));
    return c.release();
}

bool sfg_context::blt(ID3D11VideoProcessor* vp, ID3D11VideoProcessorInputView* in,
                      ID3D11VideoProcessorOutputView* out)
{
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = in;
    const HRESULT hr = vctx->VideoProcessorBlt(vp, out, 0, 1, &stream);
    if (FAILED(hr))
        log(SFG_LOG_ERROR, std::format("VideoProcessorBlt failed {}", hr_str(hr)));
    return SUCCEEDED(hr);
}

int sfg_context::push(ID3D11Texture2D* tex, int slice, bool reset, ID3D11Texture2D* const* out, int nout)
{
    const int generated = multiplier - 1;
    const int slot = int(realFrames & 1);

    // 1. Decoder slice -> shared RGB (D3D11).
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC id{};
    id.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    id.Texture2D.ArraySlice = UINT(slice);
    ComPtr<ID3D11VideoProcessorInputView> inView;
    HRESULT hr = vdev->CreateVideoProcessorInputView(tex, vpEnum.Get(), &id, &inView);
    if (FAILED(hr)) {
        log(SFG_LOG_ERROR, std::format("input view failed {}", hr_str(hr)));
        return -1;
    }
    if (!blt(toRgb.Get(), inView.Get(), realOut[slot].Get()))
        return -1;
    const uint64_t rgbReady = ++fenceValue;
    ctx4->Signal(fence11.Get(), rgbReady);
    ctx->Flush();  // D3D12 waits on this signal; don't let it sit in the D3D11 queue

    // 2. DLSS-G (D3D12).
    if (FAILED(queue->Wait(fence12.Get(), rgbReady)) || !beginList(slot))
        return -1;
    const bool generate = havePrevious && !reset;
    D3D12_RESOURCE_BARRIER b[1 + kMaxGenerated]{};
    b[0].Transition = {real12[slot].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    for (int i = 0; i < generated; ++i)
        b[1 + i].Transition = {gen12[i].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    list->ResourceBarrier(UINT(1 + generated), b);

    ++realFrames;
    sfg::veyra::DlssFgBackend::EvalDesc ed{};
    ed.backbuffer = real12[slot].Get();
    ed.depth = depth.Get();
    ed.mvecs = mvecs.Get();
    ed.reset = !generate;
    ed.hdr = csp.hdr;
    ed.frameId = realFrames;
    ed.mvecScaleX = 1.0f;
    ed.mvecScaleY = 1.0f;
    ed.multiFrameCount = uint32_t(generated);
    bool ok = true;
    // On a reset the history is rebuilt and the outputs discarded, matching
    // Veyra's graph: every sub-frame is still evaluated so the runtime's
    // per-pair state stays consistent.
    for (int sub = 1; sub <= generated && ok; ++sub) {
        ed.multiFrameIndex = uint32_t(sub);
        ed.outputInterpolated = gen12[sub - 1].Get();
        ok = fg->evaluate(list.Get(), params, ed);
        D3D12_RESOURCE_BARRIER u{};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        u.UAV.pResource = ed.outputInterpolated;
        list->ResourceBarrier(1, &u);
    }
    for (int i = 0; i < 1 + generated; ++i)
        std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
    list->ResourceBarrier(UINT(1 + generated), b);
    if (!submitList(slot) || !ok)
        return -1;

    // 3. Generated RGB -> mpv's YUV textures (D3D11, after D3D12 finished).
    ctx4->Wait(fence11.Get(), allocFence[slot]);
    havePrevious = true;
    if (!generate)
        return 0;
    const int count = std::min(generated, nout);
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od{};
    od.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    for (int i = 0; i < count; ++i) {
        if (shaderToYuv) {
            if (!yuvShader.draw(d11.Get(), ctx1.Get(), gen11[i].Get(), out[i])) {
                log(SFG_LOG_ERROR, "YUV shader pass failed");
                return -1;
            }
            continue;
        }
        ComPtr<ID3D11VideoProcessorOutputView> outView;
        hr = vdev->CreateVideoProcessorOutputView(out[i], vpEnum.Get(), &od, &outView);
        if (FAILED(hr)) {
            log(SFG_LOG_ERROR, std::format("output view failed {}", hr_str(hr)));
            return -1;
        }
        if (!blt(toYuv.Get(), genIn[i].Get(), outView.Get()))
            return -1;
    }
    return count;
}

namespace {

// Creating a session costs ~2 s (NGX init + DLSS-G create), and mpv rebuilds
// the filter on every vf change, so the FG button would freeze playback each
// press. Keep the last destroyed session parked and hand it back when the
// next one asks for the same device, size, format and multiplier.
std::mutex g_parkMutex;
sfg_context* g_parked = nullptr;

bool same_session(const sfg_context* c, const sfg_create_info* i)
{
    return c->d11.Get() == i->device && c->info.width == i->width && c->info.height == i->height &&
           c->info.dxgi_format == i->dxgi_format && c->info.colorspace == i->colorspace &&
           c->info.full_range == i->full_range && c->info.multiplier == i->multiplier &&
           c->runtimeDir == i->runtime_dir;
}

}  // namespace

extern "C" {

SFG_EXPORT int sfg_probe(const sfg_create_info* info, int* max_multiplier)
{
    if (max_multiplier)
        *max_multiplier = 0;
    Logger log{info ? info->log : nullptr, info ? info->log_user : nullptr};
    if (!info || info->api_version != SFG_API_VERSION || !info->device || !runtime_present(*info, log))
        return 0;
    ComPtr<ID3D12Device> d12 = create_d3d12_on_same_adapter(info->device, log);
    if (!d12)
        return 0;
    sfg::veyra::LogFn fn = [log](int level, const std::string& m) { log(level, m); };
    // Shared: a private core here would shut NGX down under any live session.
    const std::shared_ptr<sfg::veyra::NgxCoreHost> core = acquire_core(d12.Get(), info->runtime_dir, fn);
    if (!core)
        return 0;
    sfg::veyra::DlssFgBackend fg(fn);
    sfg::veyra::DlssFgBackend::Capability caps;
    if (!fg.queryCapability(caps))
        return 0;
    const int maxMul = int(std::min<uint32_t>(caps.multiFrameCountMax, kMaxGenerated)) + 1;
    if (max_multiplier)
        *max_multiplier = maxMul;
    return maxMul;
}

SFG_EXPORT sfg_context* sfg_create(const sfg_create_info* info)
{
    if (info && info->api_version == SFG_API_VERSION && info->device && info->runtime_dir) {
        std::lock_guard lock(g_parkMutex);
        if (g_parked && !g_parked->failed && same_session(g_parked, info)) {
            sfg_context* c = std::exchange(g_parked, nullptr);
            // New log target (the old filter is gone); fresh history.
            c->log = Logger{info->log, info->log_user};
            c->info.log = info->log;
            c->info.log_user = info->log_user;
            c->havePrevious = false;
            c->log(SFG_LOG_INFO, "DLSS-G session reused");
            return c;
        }
    }
    return create_context(info);
}

SFG_EXPORT int sfg_multiplier(const sfg_context* ctx) { return ctx ? ctx->multiplier : 1; }

SFG_EXPORT int sfg_push(sfg_context* ctx, ID3D11Texture2D* texture, int array_slice, int reset,
                        ID3D11Texture2D* const* out, int nout)
{
    if (!ctx || ctx->failed || !texture)
        return -1;
    const int r = ctx->push(texture, array_slice, reset != 0, out, nout);
    if (r < 0)
        ctx->failed = true;
    return r;
}

SFG_EXPORT void sfg_destroy(sfg_context* ctx)
{
    if (!ctx)
        return;
    if (ctx->failed) {
        delete ctx;
        return;
    }
    // Drop the caller's log callback: it may point into a filter that is
    // being freed right now.
    ctx->log = Logger{};
    sfg_context* old = nullptr;
    {
        std::lock_guard lock(g_parkMutex);
        old = std::exchange(g_parked, ctx);
    }
    delete old;
}

}  // extern "C"
