// Offline proof for the mirror blit, with no window, no game and no GPU display path.
// Builds a 3024x1680 source the way the engine does (left half one colour, right half
// another), runs the exact shader and constant layout the module uses, reads the result
// back, and checks which eye landed in the window and whether the channels survived.
//
// WARP only. This touches no display and cannot leave the desktop in a bad state.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace {

constexpr char kBlitHlsl[] =
    "cbuffer Blit : register(b0) { float eye; float zoom; float2 pad; };\n"
    "Texture2D source : register(t0);\n"
    "SamplerState samp0 : register(s0);\n"
    "struct Varyings { float4 position : SV_Position; float2 uv : TEXCOORD0; };\n"
    "Varyings vs_main(uint id : SV_VertexID)\n"
    "{\n"
    "    Varyings v;\n"
    "    v.uv = float2((id << 1) & 2, id & 2);\n"
    "    v.position = float4(v.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
    "    return v;\n"
    "}\n"
    "float4 ps_main(Varyings v) : SV_Target\n"
    "{\n"
    "    float2 uv = (v.uv - 0.5) / zoom + 0.5;\n"
    "    uv = saturate(uv);\n"
    "    uv.x = uv.x * 0.5 + eye;\n"
    "    return source.Sample(samp0, uv);\n"
    "}\n";

struct Rgba { unsigned char r, g, b, a; };

int g_failures = 0;

void check(const char* what, bool ok, const char* detail = "")
{
    std::printf("  %-46s %s%s%s\n", what, ok ? "ok" : "FAIL",
                detail[0] ? "  " : "", detail);
    if (!ok) {
        ++g_failures;
    }
}

bool withinTolerance(unsigned char a, unsigned char b, int tolerance = 6)
{
    return (a > b ? a - b : b - a) <= tolerance;
}

} // namespace

int main()
{
    std::printf("mirror blit offline check (WARP, offscreen)\n");

    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    D3D_FEATURE_LEVEL level{};
    HRESULT result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                       D3D11_SDK_VERSION, &device, &level, &context);
    if (FAILED(result)) {
        std::printf("  device: FAIL 0x%08X\n", static_cast<unsigned int>(result));
        return 1;
    }
    check("WARP device created", true);

    // ---------------------------------------------------------------- source, 3024x1680
    const int eyeW = 1512;
    const int eyeH = 1680;
    const int srcW = eyeW * 2;
    const int srcH = eyeH;

    // The engine hands over R10G10B10A2_UNORM (dxgi 26). Left eye pure red, right eye
    // pure green, so "split" and "wrong channels" are both instantly visible.
    const Rgba leftColour{ 255, 0, 0, 255 };
    const Rgba rightColour{ 0, 255, 0, 255 };

    std::vector<Rgba> pixels(static_cast<size_t>(srcW) * srcH);
    for (int y = 0; y < srcH; ++y) {
        for (int x = 0; x < srcW; ++x) {
            pixels[static_cast<size_t>(y) * srcW + x] = (x < eyeW) ? leftColour : rightColour;
        }
    }

    D3D11_TEXTURE2D_DESC srcDesc{};
    srcDesc.Width = static_cast<UINT>(srcW);
    srcDesc.Height = static_cast<UINT>(srcH);
    srcDesc.MipLevels = 1;
    srcDesc.ArraySize = 1;
    srcDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    srcDesc.SampleDesc.Count = 1;
    srcDesc.Usage = D3D11_USAGE_DEFAULT;
    srcDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    // Convert the 8-bit test pattern to the 10-bit engine format so the shader is reading
    // the same layout the game produces.
    std::vector<unsigned int> packed(static_cast<size_t>(srcW) * srcH);
    for (size_t i = 0; i < pixels.size(); ++i) {
        const unsigned int r = (pixels[i].r * 1023u + 127u) / 255u;
        const unsigned int g = (pixels[i].g * 1023u + 127u) / 255u;
        const unsigned int b = (pixels[i].b * 1023u + 127u) / 255u;
        const unsigned int a = 3u;
        packed[i] = (r & 0x3FFu) | ((g & 0x3FFu) << 10) | ((b & 0x3FFu) << 20) | (a << 30);
    }

    D3D11_SUBRESOURCE_DATA sourceData{};
    sourceData.pSysMem = packed.data();
    sourceData.SysMemPitch = static_cast<UINT>(srcW * sizeof(unsigned int));

    ID3D11Texture2D* sourceTexture = nullptr;
    result = device->CreateTexture2D(&srcDesc, &sourceData, &sourceTexture);
    if (FAILED(result)) {
        std::printf("  source texture: FAIL 0x%08X\n", static_cast<unsigned int>(result));
        return 1;
    }
    check("3024x1680 R10G10B10A2 source built", true);

    ID3D11ShaderResourceView* sourceView = nullptr;
    result = device->CreateShaderResourceView(sourceTexture, nullptr, &sourceView);
    check("source shader resource view", SUCCEEDED(result));

    // ------------------------------------------------------- target, one eye, one window
    D3D11_TEXTURE2D_DESC dstDesc = srcDesc;
    dstDesc.Width = static_cast<UINT>(eyeW);
    dstDesc.Height = static_cast<UINT>(eyeH);
    dstDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    dstDesc.Usage = D3D11_USAGE_DEFAULT;
    dstDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
    dstDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ID3D11Texture2D* targetTexture = nullptr;
    result = device->CreateTexture2D(&dstDesc, nullptr, &targetTexture);
    check("1512x1680 render target", SUCCEEDED(result));

    ID3D11Texture2D* stagingTexture = nullptr;
    if (targetTexture != nullptr) {
        D3D11_TEXTURE2D_DESC stageDesc = dstDesc;
        stageDesc.BindFlags = 0;
        stageDesc.Usage = D3D11_USAGE_STAGING;
        stageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        result = device->CreateTexture2D(&stageDesc, nullptr, &stagingTexture);
    }
    check("staging texture", stagingTexture != nullptr);

    ID3D11RenderTargetView* targetView = nullptr;
    if (targetTexture != nullptr) {
        result = device->CreateRenderTargetView(targetTexture, nullptr, &targetView);
    }
    check("render target view", targetView != nullptr);

    // ------------------------------------------------------------------ pipeline setup
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;

    result = D3DCompile(kBlitHlsl, sizeof(kBlitHlsl) - 1, "le_blit", nullptr, nullptr,
                        "vs_main", "vs_5_0", 0, 0, &code, &errors);
    if (SUCCEEDED(result)) {
        result = device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(),
                                            nullptr, &vs);
    }
    if (code != nullptr) { code->Release(); code = nullptr; }
    if (errors != nullptr) { errors->Release(); errors = nullptr; }

    result = D3DCompile(kBlitHlsl, sizeof(kBlitHlsl) - 1, "le_blit", nullptr, nullptr,
                        "ps_main", "ps_5_0", 0, 0, &code, &errors);
    if (SUCCEEDED(result)) {
        result = device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(),
                                           nullptr, &ps);
    }
    if (code != nullptr) { code->Release(); code = nullptr; }
    if (errors != nullptr) { errors->Release(); errors = nullptr; }
    check("shader objects created", vs != nullptr && ps != nullptr);

    D3D11_SAMPLER_DESC samplerDesc{};
    samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* sampler = nullptr;
    result = device->CreateSamplerState(&samplerDesc, &sampler);
    check("sampler state", SUCCEEDED(result));

    D3D11_BUFFER_DESC constantDesc{};
    constantDesc.ByteWidth = 16;
    constantDesc.Usage = D3D11_USAGE_DYNAMIC;
    constantDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    constantDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer* constants = nullptr;
    result = device->CreateBuffer(&constantDesc, nullptr, &constants);
    check("constant buffer", SUCCEEDED(result));

    // --------------------------------------------------------------------- the checks
    struct Case {
        const char* name;
        bool        rightEye;
        float       zoom;
        Rgba        expected;
    };

    const Case cases[] = {
        { "left eye, no crop",   false, 1.0f, leftColour },
        { "right eye, no crop",  true,  1.0f, rightColour },
        { "left eye, 2x crop",   false, 2.0f, leftColour },
        { "right eye, 2x crop",  true,  2.0f, rightColour },
    };

    for (const Case& test : cases) {
        if (vs == nullptr || ps == nullptr || targetView == nullptr) {
            break;
        }

        const float values[4] = {
            test.rightEye ? 0.5f : 0.0f,
            test.zoom > 1.0f ? test.zoom : 1.0f,
            0.0f,
            0.0f
        };
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context->Map(constants, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            std::memcpy(mapped.pData, values, sizeof(values));
            context->Unmap(constants, 0);
        }

        D3D11_VIEWPORT viewport{};
        viewport.Width = static_cast<float>(eyeW);
        viewport.Height = static_cast<float>(eyeH);
        viewport.MaxDepth = 1.0f;

        context->OMSetRenderTargets(1, &targetView, nullptr);
        context->RSSetViewports(1, &viewport);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(vs, nullptr, 0);
        context->PSSetShader(ps, nullptr, 0);
        context->PSSetShaderResources(0, 1, &sourceView);
        context->PSSetSamplers(0, 1, &sampler);
        context->PSSetConstantBuffers(0, 1, &constants);
        context->Draw(3, 0);

        ID3D11ShaderResourceView* none = nullptr;
        context->PSSetShaderResources(0, 1, &none);

        if (stagingTexture == nullptr) {
            break;
        }
        context->CopyResource(stagingTexture, targetTexture);
        context->Flush();

        D3D11_MAPPED_SUBRESOURCE read{};
        if (FAILED(context->Map(stagingTexture, 0, D3D11_MAP_READ, 0, &read))) {
            check(test.name, false, "readback failed");
            continue;
        }

        // Sample the middle of the frame and the top-left quadrant, which is where a
        // half-width crop or a wrong eye offset shows up first.
        const auto* row0 = reinterpret_cast<const unsigned int*>(
            static_cast<const unsigned char*>(read.pData) + (eyeH / 2) * read.RowPitch);
        const unsigned int mid = row0[eyeW / 2];
        const auto* row1 = reinterpret_cast<const unsigned int*>(
            static_cast<const unsigned char*>(read.pData) + (eyeH / 4) * read.RowPitch);
        const unsigned int quarter = row1[eyeW / 4];
        context->Unmap(stagingTexture, 0);

        auto unpack = [](unsigned int packedValue, Rgba& out) {
            out.r = static_cast<unsigned char>((packedValue & 0x3FFu) * 255u / 1023u);
            out.g = static_cast<unsigned char>(((packedValue >> 10) & 0x3FFu) * 255u / 1023u);
            out.b = static_cast<unsigned char>(((packedValue >> 20) & 0x3FFu) * 255u / 1023u);
            out.a = static_cast<unsigned char>(((packedValue >> 30) & 0x3u) * 85u);
        };

        Rgba centre{}, corner{};
        unpack(mid, centre);
        unpack(quarter, corner);

        const bool centreOk = withinTolerance(centre.r, test.expected.r) &&
                              withinTolerance(centre.g, test.expected.g) &&
                              withinTolerance(centre.b, test.expected.b);
        const bool cornerOk = withinTolerance(corner.r, test.expected.r) &&
                              withinTolerance(corner.g, test.expected.g) &&
                              withinTolerance(corner.b, test.expected.b);

        char detail[160]{};
        std::snprintf(detail, sizeof(detail), "centre rgb(%u,%u,%u) corner rgb(%u,%u,%u)",
                      centre.r, centre.g, centre.b, corner.r, corner.g, corner.b);
        check(test.name, centreOk && cornerOk, detail);
    }

    std::printf("\n%s\n", g_failures == 0 ? "BLIT OK" : "BLIT FAILED");

    if (constants != nullptr) { constants->Release(); }
    if (sampler != nullptr) { sampler->Release(); }
    if (ps != nullptr) { ps->Release(); }
    if (vs != nullptr) { vs->Release(); }
    if (stagingTexture != nullptr) { stagingTexture->Release(); }
    if (targetView != nullptr) { targetView->Release(); }
    if (targetTexture != nullptr) { targetTexture->Release(); }
    if (sourceView != nullptr) { sourceView->Release(); }
    if (sourceTexture != nullptr) { sourceTexture->Release(); }
    if (context != nullptr) { context->Release(); }
    if (device != nullptr) { device->Release(); }

    return g_failures == 0 ? 0 : 2;
}
