// Smoke test for stremio_fg.dll without mpv.
//
// Feeds NV12 frames with a bright square moving right by `step` pixels per
// real frame, as mpv's d3d11va decoder would hand them over (texture array +
// slice), and checks each generated frame: the square must sit between the
// two real frames around it, at sub/multiplier of the way.
//
// usage: stremio_fg_smoke <dir with nvngx_dlssg.dll> [multiplier=2] [frames=24] [hdr]
//   hdr: P010 BT.2020 PQ frames (HDR10) instead of NV12 BT.709
// exit code 0 = pass.

#include "stremio_fg.h"

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr int W = 1280, H = 720, SQ = 96, STEP = 24, X0 = 160, Y0 = 300;
constexpr int SLICES = 4;  // like a decoder pool
bool g_hdr = false;        // P010 instead of NV12: 16-bit samples, 10 bits used
int bps() { return g_hdr ? 2 : 1; }

// Writes an 8-bit-scale sample; P010 keeps 10 bits in the high bits of 16.
void put(std::vector<uint8_t>& f, size_t i, int v8)
{
    if (!g_hdr) {
        f[i] = uint8_t(v8);
        return;
    }
    const uint16_t v = uint16_t((v8 * 4) << 6);
    std::memcpy(&f[i * 2], &v, 2);
}

void log_cb(void*, int level, const char* msg)
{
    static const char* names[] = {"error", "warn", "info", "debug"};
    std::printf("[fg %s] %s\n", names[level & 3], msg);
}

std::vector<uint8_t> make_frame(int k)
{
    // NV12: Y plane then interleaved UV at half height. Mid grey background
    // with a little texture so the optical flow has something to lock onto.
    std::vector<uint8_t> f(size_t(W) * H * 3 / 2 * bps());
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            put(f, size_t(y) * W + x, 60 + ((x / 16 + y / 16) & 1) * 8);
    const int sx = X0 + k * STEP;
    for (int y = Y0; y < Y0 + SQ; ++y)
        for (int x = sx; x < sx + SQ && x < W; ++x)
            put(f, size_t(y) * W + x, 235);
    for (size_t i = size_t(W) * H; i < size_t(W) * H * 3 / 2; ++i)
        put(f, i, 128);
    return f;
}

// Centroid x of pixels brighter than 160 in the Y plane, or NaN.
double square_x(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex)
{
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &staging)))
        return NAN;
    ctx->CopyResource(staging.Get(), tex);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return NAN;
    double sum = 0, n = 0;
    for (int y = 0; y < H; ++y) {
        const uint8_t* row = static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch;
        for (int x = 0; x < W; ++x) {
            int v = row[x];
            if (g_hdr) {
                uint16_t v16;
                std::memcpy(&v16, row + size_t(x) * 2, 2);
                v = (v16 >> 6) / 4;
            }
            if (v > 160) {
                sum += x;
                n += 1;
            }
        }
    }
    ctx->Unmap(staging.Get(), 0);
    return n > SQ * SQ / 4 ? sum / n : NAN;
}

// Color round trip on a static area (rows 16..199, away from the square):
// worst |Y - expected| and |C - 128| in 8-bit codes, for the generated frame.
// Catches a wrong matrix/range in the RGB -> YUV path, which the motion check
// alone would miss.
void static_error(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, double& yErr, double& cErr)
{
    yErr = cErr = 1e9;
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &staging)))
        return;
    ctx->CopyResource(staging.Get(), tex);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return;
    auto sample = [&](const uint8_t* row, int x) {
        if (!g_hdr)
            return double(row[x]);
        uint16_t v16;
        std::memcpy(&v16, row + size_t(x) * 2, 2);
        return (v16 >> 6) / 4.0;
    };
    yErr = cErr = 0;
    const auto* base = static_cast<const uint8_t*>(m.pData);
    for (int y = 16; y < 200; ++y)
        for (int x = 16; x < W - 16; ++x) {
            // Skip the checker edges, where chroma subsampling legitimately blurs.
            if (x % 16 == 0 || x % 16 == 15 || y % 16 == 0 || y % 16 == 15)
                continue;
            const double want = 60 + ((x / 16 + y / 16) & 1) * 8;
            yErr = std::max(yErr, std::fabs(sample(base + size_t(y) * m.RowPitch, x) - want));
        }
    const uint8_t* uv = base + size_t(H) * m.RowPitch;  // the planes share one pitch
    for (int y = 8; y < 100; ++y)
        for (int x = 16; x < W - 16; ++x)
            cErr = std::max(cErr, std::fabs(sample(uv + size_t(y) * m.RowPitch, x) - 128));
    ctx->Unmap(staging.Get(), 0);
}

}  // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) {
        std::printf("usage: stremio_fg_smoke <runtime dir> [multiplier] [frames]\n");
        return 2;
    }
    const int multiplier = argc > 2 ? _wtoi(argv[2]) : 2;
    const int frames = argc > 3 ? _wtoi(argv[3]) : 24;
    g_hdr = argc > 4 && std::wstring(argv[4]) == L"hdr";

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr)) {
        std::printf("D3D11CreateDevice failed 0x%08X\n", unsigned(hr));
        return 1;
    }
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(dev.As(&mt)))
        mt->SetMultithreadProtected(TRUE);  // as mpv's d3d11va hwdec does

    sfg_create_info ci{};
    ci.api_version = SFG_API_VERSION;
    ci.device = dev.Get();
    ci.runtime_dir = argv[1];
    ci.width = W;
    ci.height = H;
    ci.dxgi_format = g_hdr ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
    ci.colorspace = g_hdr ? SFG_CSP_BT2020_PQ : SFG_CSP_BT709;
    ci.multiplier = multiplier;
    ci.log = log_cb;

    int maxMul = 0;
    const int probe = sfg_probe(&ci, &maxMul);
    std::printf("probe: %d (max %dx)\n", probe, maxMul);
    if (!probe)
        return 1;

    // Replay what switching files does in mpv: the previous file's session
    // (another size) is parked, this file's session is created and then parked
    // by a vf rebuild -- which evicts the first -- and handed back. Evicting a
    // session used to shut NGX down for the whole device, so the reused one's
    // first evaluate failed with FAIL_NotInitialized.
    {
        sfg_create_info prev = ci;
        prev.width = W / 2;
        prev.height = H / 2;
        sfg_context* a = sfg_create(&prev);
        sfg_context* b = a ? sfg_create(&ci) : nullptr;
        if (!a || !b) {
            std::printf("file-switch replay: sfg_create failed\n");
            return 1;
        }
        sfg_destroy(a);  // parked
        sfg_destroy(b);  // parked, evicts a
    }

    auto t0 = std::chrono::steady_clock::now();
    sfg_context* fg = sfg_create(&ci);  // reuses b
    if (!fg) {
        std::printf("sfg_create failed\n");
        return 1;
    }
    const int mul = sfg_multiplier(fg);
    std::printf("created %dx in %.1f ms\n", mul,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());

    // Decoder-like texture array (in mpv: D3D11_BIND_DECODER | SHADER_RESOURCE).
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W;
    td.Height = H;
    td.MipLevels = 1;
    td.ArraySize = SLICES;
    td.Format = g_hdr ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> pool;
    if (FAILED(hr = dev->CreateTexture2D(&td, nullptr, &pool))) {
        std::printf("pool texture failed 0x%08X\n", unsigned(hr));
        return 1;
    }
    // Output textures as vf_dlssfg allocates them.
    td.ArraySize = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    std::vector<ComPtr<ID3D11Texture2D>> outs(mul - 1);
    std::vector<ID3D11Texture2D*> outPtrs;
    for (auto& o : outs) {
        if (FAILED(hr = dev->CreateTexture2D(&td, nullptr, &o))) {
            std::printf("output texture failed 0x%08X\n", unsigned(hr));
            return 1;
        }
        outPtrs.push_back(o.Get());
    }

    int failures = 0, checked = 0;
    double pushMs = 0;
    for (int k = 0; k < frames; ++k) {
        const auto data = make_frame(k);
        const UINT slice = UINT(k % SLICES);
        // NV12 subresource upload: Y plane rows then UV rows, same pitch.
        D3D11_TEXTURE2D_DESC sd = td;
        sd.Usage = D3D11_USAGE_DEFAULT;
        sd.BindFlags = 0;
        D3D11_SUBRESOURCE_DATA init{data.data(), UINT(W * bps()), 0};
        ComPtr<ID3D11Texture2D> src;
        if (FAILED(hr = dev->CreateTexture2D(&sd, &init, &src))) {
            std::printf("source texture failed 0x%08X\n", unsigned(hr));
            return 1;
        }
        ctx->CopySubresourceRegion(pool.Get(), slice, 0, 0, 0, src.Get(), 0, nullptr);

        const bool reset = k == 0;
        auto p0 = std::chrono::steady_clock::now();
        const int n = sfg_push(fg, pool.Get(), int(slice), reset, outPtrs.data(), int(outPtrs.size()));
        if (k >= 4)
            pushMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - p0).count();
        if (n < 0) {
            std::printf("frame %d: sfg_push failed\n", k);
            sfg_destroy(fg);
            return 1;
        }
        for (int i = 0; i < n; ++i) {
            const double expect = X0 + SQ / 2.0 - 0.5 + STEP * (k - 1 + double(i + 1) / mul);
            const double got = square_x(dev.Get(), ctx.Get(), outPtrs[i]);
            const double err = std::fabs(got - expect);
            // Let DLSS-G settle for a few frames before judging.
            const bool judged = k >= 4;
            const bool ok = std::isfinite(got) && err <= STEP * 0.25;
            if (judged) {
                ++checked;
                failures += !ok;
            }
            double yErr = 0, cErr = 0;
            static_error(dev.Get(), ctx.Get(), outPtrs[i], yErr, cErr);
            // Pattern is 60/68 on an 8-bit scale; allow 3 codes of rounding.
            const bool colorOk = yErr <= 3.0 && cErr <= 3.0;
            if (judged)
                failures += !colorOk;
            std::printf("frame %2d gen %d/%d: square x=%.1f expected %.1f | static Y err %.1f C err %.1f %s\n", k,
                        i + 1, mul - 1, got, expect, yErr, cErr,
                        judged ? (ok && colorOk ? "ok" : "FAIL") : "(warm-up)");
        }
    }
    if (frames > 4)
        std::printf("sfg_push CPU time: %.2f ms/frame (excludes readback)\n", pushMs / (frames - 4));
    sfg_destroy(fg);
    std::printf("%s: %d/%d generated frames placed correctly\n", failures ? "FAIL" : "PASS", checked - failures,
                checked);
    return failures || !checked ? 1 : 0;
}
