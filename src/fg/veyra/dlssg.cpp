// Adapted from Veyra-NRVideo (src/ngx/NgxCoreHost.cpp, src/ngx/DlssFgBackend.cpp),
// GPL-3.0. Modified 2026-11-27 for stremio_fg; see dlssg.h and NOTICE.md.

#include "dlssg.h"

#include <windows.h>

#include <cstdio>
#include <format>

// NGX SDK helper headers trigger /W4 warnings; suppress for this TU.
#pragma warning(push, 0)
#include <nvsdk_ngx_defs_dlssg.h>
#include <nvsdk_ngx_helpers_dlssg_d3d.h>
#pragma warning(pop)

namespace sfg::veyra {

const char* ngxResultString(uint64_t result)
{
    thread_local char buffer[32];
    if (result == NVSDK_NGX_Result_Success)
        return "Success";
    std::snprintf(buffer, sizeof(buffer), "0x%08llX", static_cast<unsigned long long>(result));
    return buffer;
}

namespace {

// SEH boundary: no C++ objects with destructors may live in a __try scope, so
// every call into the proprietary runtime sits in its own frame.
__declspec(noinline) NVSDK_NGX_Result CallInit(const char* projectId, const char* engineVersion,
    const wchar_t* dataPath, ID3D12Device* device, const NVSDK_NGX_FeatureCommonInfo* info, uint32_t& seh)
{
    seh = 0;
    __try {
        return NVSDK_NGX_D3D12_Init_with_ProjectID(projectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, engineVersion,
            dataPath, device, info, NVSDK_NGX_Version_API);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        seh = GetExceptionCode();
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

__declspec(noinline) NVSDK_NGX_Result CallShutdown(ID3D12Device* device, uint32_t& seh)
{
    seh = 0;
    __try {
        return NVSDK_NGX_D3D12_Shutdown1(device);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        seh = GetExceptionCode();
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

__declspec(noinline) NVSDK_NGX_Result CallAllocateParameters(NVSDK_NGX_Parameter** out, uint32_t& seh)
{
    seh = 0;
    __try {
        return NVSDK_NGX_D3D12_AllocateParameters(out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        seh = GetExceptionCode();
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

__declspec(noinline) NVSDK_NGX_Result CallGetCapabilityParameters(NVSDK_NGX_Parameter** out, uint32_t& seh)
{
    seh = 0;
    __try {
        return NVSDK_NGX_D3D12_GetCapabilityParameters(out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        seh = GetExceptionCode();
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

__declspec(noinline) NVSDK_NGX_Result CallDestroyParameters(NVSDK_NGX_Parameter* params, uint32_t& seh)
{
    seh = 0;
    __try {
        return NVSDK_NGX_D3D12_DestroyParameters(params);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        seh = GetExceptionCode();
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

__declspec(noinline) NVSDK_NGX_Result CallCreateDlssg(ID3D12GraphicsCommandList* cmdList,
    NVSDK_NGX_Handle** handle, NVSDK_NGX_Parameter* params, NVSDK_NGX_DLSSG_Create_Params* createParams,
    uint32_t& seh)
{
    seh = 0;
    __try {
        return NGX_D3D12_CREATE_DLSSG(cmdList, 1, 1, handle, params, createParams);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        seh = GetExceptionCode();
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

__declspec(noinline) NVSDK_NGX_Result CallEvaluateDlssg(ID3D12GraphicsCommandList* cmdList,
    NVSDK_NGX_Handle* handle, NVSDK_NGX_Parameter* params, NVSDK_NGX_D3D12_DLSSG_Eval_Params* evalParams,
    NVSDK_NGX_DLSSG_Opt_Eval_Params* optParams, uint32_t& seh)
{
    seh = 0;
    __try {
        return NGX_D3D12_EVALUATE_DLSSG(cmdList, handle, params, evalParams, optParams);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        seh = GetExceptionCode();
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

__declspec(noinline) NVSDK_NGX_Result CallReleaseFeature(NVSDK_NGX_Handle* handle, uint32_t& seh)
{
    seh = 0;
    __try {
        return NVSDK_NGX_D3D12_ReleaseFeature(handle);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        seh = GetExceptionCode();
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

}  // namespace

// ---------------------------------------------------------------- core host

NgxCoreHost::~NgxCoreHost() { shutdown(); }

bool NgxCoreHost::initialize(ID3D12Device* device, const std::wstring& runtimeDir,
                             const char* projectId, const char* engineVersion)
{
    if (initialized_ || !device || runtimeDir.empty())
        return false;

    const wchar_t* paths[] = {runtimeDir.c_str()};
    NVSDK_NGX_FeatureCommonInfo common{};
    common.PathListInfo.Path = paths;
    common.PathListInfo.Length = 1;

    uint32_t seh = 0;
    const NVSDK_NGX_Result result = CallInit(projectId, engineVersion, runtimeDir.c_str(), device, &common, seh);
    log_(result == NVSDK_NGX_Result_Success ? 2 : 0,
         std::format("NGX Init_with_ProjectID result={} seh=0x{:X}", ngxResultString(uint64_t(result)), seh));
    if (result != NVSDK_NGX_Result_Success)
        return false;
    device_ = device;
    initialized_ = true;
    return true;
}

void NgxCoreHost::shutdown()
{
    if (!initialized_)
        return;
    uint32_t seh = 0;
    const NVSDK_NGX_Result result = CallShutdown(device_, seh);
    log_(3, std::format("NGX Shutdown1 result={} seh=0x{:X}", ngxResultString(uint64_t(result)), seh));
    device_ = nullptr;
    initialized_ = false;
}

NVSDK_NGX_Parameter* NgxCoreHost::allocateParameters()
{
    if (!initialized_)
        return nullptr;
    NVSDK_NGX_Parameter* params = nullptr;
    uint32_t seh = 0;
    const NVSDK_NGX_Result result = CallAllocateParameters(&params, seh);
    if (result != NVSDK_NGX_Result_Success || !params || seh) {
        log_(0, std::format("NGX AllocateParameters result={} seh=0x{:X}", ngxResultString(uint64_t(result)), seh));
        return nullptr;
    }
    return params;
}

void NgxCoreHost::destroyParameters(NVSDK_NGX_Parameter* params)
{
    if (!params)
        return;
    uint32_t seh = 0;
    CallDestroyParameters(params, seh);
}

// ------------------------------------------------------------ FG backend

bool DlssFgBackend::queryCapability(Capability& caps)
{
    caps = Capability{};
    NVSDK_NGX_Parameter* p = nullptr;
    uint32_t seh = 0;
    const NVSDK_NGX_Result r = CallGetCapabilityParameters(&p, seh);
    if (r != NVSDK_NGX_Result_Success || !p) {
        log_(0, std::format("NGX GetCapabilityParameters result={} seh=0x{:X}", ngxResultString(uint64_t(r)), seh));
        return false;
    }

    // The runtime answers some keys as unsigned long long and others as int
    // depending on version; read both, as Veyra does.
    unsigned long long u = 0;
    int i = 0;
    caps.available = (p->Get(NVSDK_NGX_Parameter_FrameGeneration_Available, &u) == NVSDK_NGX_Result_Success && u) ||
                     (p->Get(NVSDK_NGX_Parameter_FrameGeneration_Available, &i) == NVSDK_NGX_Result_Success && i);
    u = 0;
    if (p->Get(NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult, &u) == NVSDK_NGX_Result_Success)
        caps.featureInitResult = int64_t(u);
    i = 0;
    if (p->Get(NVSDK_NGX_Parameter_FrameGeneration_NeedsUpdatedDriver, &i) == NVSDK_NGX_Result_Success)
        caps.needsUpdatedDriver = i != 0;
    p->Get(NVSDK_NGX_Parameter_FrameGeneration_MinDriverVersionMajor, &caps.minDriverMajor);
    p->Get(NVSDK_NGX_Parameter_FrameGeneration_MinDriverVersionMinor, &caps.minDriverMinor);
    u = 0;
    i = 0;
    if (p->Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &u) == NVSDK_NGX_Result_Success)
        caps.multiFrameCountMax = uint32_t(u);
    else if (p->Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &i) == NVSDK_NGX_Result_Success)
        caps.multiFrameCountMax = uint32_t(i);
    uint32_t destroySeh = 0;
    CallDestroyParameters(p, destroySeh);

    // DLSS-G refuses to run without hardware-accelerated GPU scheduling; the
    // registry value turns a vague create failure into an actionable message.
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers", 0, KEY_READ,
                      &key) == ERROR_SUCCESS) {
        DWORD value = 0, size = sizeof(value), type = 0;
        if (RegQueryValueExW(key, L"HwSchMode", nullptr, &type, reinterpret_cast<LPBYTE>(&value), &size) ==
                ERROR_SUCCESS && type == REG_DWORD)
            caps.hagsMode = int(value);
        RegCloseKey(key);
    }

    log_(2, std::format("DLSS-G available={} initResult=0x{:X} needsDriver={} minDriver={}.{} "
                        "multiFrameCountMax={} HwSchMode={}",
                        caps.available, uint64_t(caps.featureInitResult), caps.needsUpdatedDriver,
                        caps.minDriverMajor, caps.minDriverMinor, caps.multiFrameCountMax, caps.hagsMode));
    return caps.available;
}

bool DlssFgBackend::create(ID3D12GraphicsCommandList* cmdList, NVSDK_NGX_Parameter* params, const CreateDesc& desc)
{
    release();
    fatal_ = false;
    width_ = desc.width;
    height_ = desc.height;

    // Declare every resource up front: backbuffer/mvecs/depth always, the
    // HUD/UI inputs never (no dangling textures are ever passed).
    params->Set(NVSDK_NGX_DLSSG_Parameter_ResourceAlwaysProvided_Flags,
                unsigned(NVSDK_NGX_DLSSG_ResourceFlags_Backbuffer | NVSDK_NGX_DLSSG_ResourceFlags_MVecs |
                         NVSDK_NGX_DLSSG_ResourceFlags_Depth));
    params->Set(NVSDK_NGX_DLSSG_Parameter_ResourceNeverProvided_Flags,
                unsigned(NVSDK_NGX_DLSSG_ResourceFlags_HUDLess | NVSDK_NGX_DLSSG_ResourceFlags_UI |
                         NVSDK_NGX_DLSSG_ResourceFlags_UIAlpha |
                         NVSDK_NGX_DLSSG_ResourceFlags_BidirectionalDistortionField));

    NVSDK_NGX_DLSSG_Create_Params cp{};
    cp.Width = desc.width;
    cp.Height = desc.height;
    cp.NativeBackbufferFormat = desc.backbufferFormat;
    cp.RenderWidth = desc.width;
    cp.RenderHeight = desc.height;
    cp.DynamicResolutionScaling = 0;

    uint32_t seh = 0;
    const NVSDK_NGX_Result result = CallCreateDlssg(cmdList, &handle_, params, &cp, seh);
    log_(result == NVSDK_NGX_Result_Success ? 2 : 0,
         std::format("DLSS-G create {}x{} fmt={} result={} seh=0x{:X}", desc.width, desc.height,
                     desc.backbufferFormat, ngxResultString(uint64_t(result)), seh));
    if (result != NVSDK_NGX_Result_Success || !handle_) {
        unsigned long long init = 0;
        params->Get(NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult, &init);
        log_(0, std::format("DLSS-G FeatureInitResult=0x{:X}", init));
        handle_ = nullptr;
        fatal_ = true;
        return false;
    }
    return true;
}

bool DlssFgBackend::release()
{
    if (!handle_)
        return true;
    uint32_t seh = 0;
    const NVSDK_NGX_Result result = CallReleaseFeature(handle_, seh);
    log_(3, std::format("DLSS-G release result={} evaluates={} seh=0x{:X}", ngxResultString(uint64_t(result)),
                        evaluateCount_, seh));
    handle_ = nullptr;
    return result == NVSDK_NGX_Result_Success && !seh;
}

bool DlssFgBackend::evaluate(ID3D12GraphicsCommandList* cmdList, NVSDK_NGX_Parameter* params, const EvalDesc& desc)
{
    if (fatal_ || !handle_ || desc.multiFrameCount < 1 || desc.multiFrameCount > 5 || desc.multiFrameIndex < 1 ||
        desc.multiFrameIndex > desc.multiFrameCount)
        return false;

    NVSDK_NGX_D3D12_DLSSG_Eval_Params ep{};
    ep.pBackbuffer = desc.backbuffer;
    ep.pDepth = desc.depth;
    ep.pMVecs = desc.mvecs;
    ep.pOutputInterpFrame = desc.outputInterpolated;

    NVSDK_NGX_DLSSG_Opt_Eval_Params op{};
    op.multiFrameCount = desc.multiFrameCount;
    op.multiFrameIndex = desc.multiFrameIndex;

    // A stationary synthetic camera: all temporal motion lives in the mvec
    // buffer, but projection/inverse and the camera basis must still agree.
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            const float v = r == c ? 1.0f : 0.0f;
            op.cameraViewToClip[r][c] = v;
            op.clipToCameraView[r][c] = v;
            op.clipToLensClip[r][c] = v;
            op.clipToPrevClip[r][c] = v;
            op.prevClipToClip[r][c] = v;
        }
    op.mvecScale[0] = desc.mvecScaleX;
    op.mvecScale[1] = desc.mvecScaleY;
    op.cameraNear = 0.1f;
    op.cameraFar = 1000.0f;
    op.cameraFOV = 1.5707963f;  // pi/2, so tan(FOV/2) = 1
    op.cameraAspectRatio = float(width_) / float(height_);
    op.cameraUp[1] = 1.0f;
    op.cameraRight[0] = 1.0f;
    op.cameraFwd[2] = 1.0f;
    const float px = 1.0f / op.cameraAspectRatio;
    const float pz = op.cameraFar / (op.cameraFar - op.cameraNear);
    const float pw = -op.cameraNear * pz;
    op.cameraViewToClip[0][0] = px;
    op.cameraViewToClip[2][2] = pz;
    op.cameraViewToClip[2][3] = 1.0f;
    op.cameraViewToClip[3][2] = pw;
    op.cameraViewToClip[3][3] = 0.0f;
    op.clipToCameraView[0][0] = 1.0f / px;
    op.clipToCameraView[2][2] = 0.0f;
    op.clipToCameraView[2][3] = 1.0f / pw;
    op.clipToCameraView[3][2] = 1.0f;
    op.clipToCameraView[3][3] = -pz / pw;
    op.colorBuffersHDR = desc.hdr;
    op.depthInverted = false;
    op.cameraMotionIncluded = true;
    op.reset = desc.reset;
    op.orthoProjection = false;
    op.motionVectorsDilated = false;
    // Zero is valid stationary motion, so pick a value that never occurs.
    op.motionVectorsInvalidValue = 3.402823466e38f;
    op.menuDetectionEnabled = false;
    op.backbufferSubrectSize = {width_, height_};
    op.outputInterpSubrectSize = {width_, height_};
    op.mvecsSubrectSize = {width_, height_};
    op.depthSubrectSize = {width_, height_};

    params->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, static_cast<unsigned long long>(desc.frameId));

    uint32_t seh = 0;
    const NVSDK_NGX_Result result = CallEvaluateDlssg(cmdList, handle_, params, &ep, &op, seh);
    if (result != NVSDK_NGX_Result_Success) {
        log_(0, std::format("DLSS-G evaluate #{} frameId={} sub={}/{} result={} seh=0x{:X}", evaluateCount_ + 1,
                            desc.frameId, desc.multiFrameIndex, desc.multiFrameCount,
                            ngxResultString(uint64_t(result)), seh));
        fatal_ = true;
        return false;
    }
    ++evaluateCount_;
    return true;
}

}  // namespace sfg::veyra
