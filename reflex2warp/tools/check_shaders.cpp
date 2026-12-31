// Developer check: compiles the add-on's shaders and creates its root signatures and pipeline states
// on the default GPU, so HLSL or pipeline mistakes show up before the add-on runs in a game.
//   cl /nologo /EHsc /std:c++17 check_shaders.cpp
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
#include "../src/shaders.h"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "d3dcompiler.lib")

using Microsoft::WRL::ComPtr;

static bool compile(const char* src, const char* name, const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
    ComPtr<ID3DBlob> errors;
    const HRESULT hr = D3DCompile(src, std::strlen(src), name, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out, &errors);
    std::printf("%-12s %s 0x%08X\n", name, SUCCEEDED(hr) ? "compiled" : "FAILED", unsigned(hr));
    if (errors) std::printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
    return SUCCEEDED(hr);
}

int main() {
    using namespace r2w::shaders;
    ComPtr<ID3DBlob> depth_copy, depth_convert, clear_seed, fg_hud, fill, coverage, mask, near_mask, cockpit_mask, exposure_fit, split_layers, clear_cockpit_depth, cockpit_env_update, character_mask, layer1_seed, layer1_warp, vs, ps, compose;
    bool ok = compile(kDepthCopy, "depth_copy", "main", "cs_5_1", depth_copy);
    ok &= compile(kFgHud, "fg_hud", "main", "cs_5_1", fg_hud);
    ok &= compile(kDepthConvert, "depth_conv", "main", "cs_5_1", depth_convert);
    ok &= compile(kClearSeedDepth, "clear_seed", "main", "cs_5_1", clear_seed);
    ok &= compile(kFill, "fill", "main", "cs_5_1", fill);
    ok &= compile(kCoverage, "coverage", "main", "cs_5_1", coverage);
    ok &= compile(kMask, "mask", "main", "cs_5_1", mask);
    ok &= compile(kBlit, "blit_vs", "vs_main", "vs_5_1", vs);
    ok &= compile(kBlit, "blit_ps", "ps_main", "ps_5_1", ps);
    ok &= compile(kNearMask, "near_mask", "main", "cs_5_1", near_mask);
    ok &= compile(kCockpitMask, "cockpit_mask", "main", "cs_5_1", cockpit_mask);
    ok &= compile(kExposureFit, "exposure_fit", "main", "cs_5_1", exposure_fit);
    ok &= compile(kSplitLayers, "split_layers", "main", "cs_5_1", split_layers);
    ok &= compile(kClearCockpitDepth, "clear_cp_d", "main", "cs_5_1", clear_cockpit_depth);
    ok &= compile(kCockpitEnvUpdate, "cockpit_env", "main", "cs_5_1", cockpit_env_update);
    ok &= compile(kCharacterMask, "character_mask", "main", "cs_5_1", character_mask);
    ok &= compile(kLayer1Seed, "layer1_seed", "main", "cs_5_1", layer1_seed);
    ok &= compile(kLayer1Warp, "layer1_warp", "main", "cs_5_1", layer1_warp);
    ok &= compile(kBlit, "compose_ps", "ps_compose", "ps_5_1", compose);
    if (!ok) return 1;

    ComPtr<ID3D12Device> dev;
    HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
    std::printf("device       0x%08X\n", unsigned(hr));
    if (FAILED(hr)) return 1;
    ComPtr<ID3D12RootSignature> cs_rs, cs_rs_split, cs_rs_seed, cs_rs_warp, gfx_rs;
    hr = dev->CreateRootSignature(0, coverage->GetBufferPointer(), coverage->GetBufferSize(), IID_PPV_ARGS(&cs_rs));
    std::printf("compute RS   0x%08X\n", unsigned(hr));
    ok &= SUCCEEDED(hr);
    hr = dev->CreateRootSignature(0, split_layers->GetBufferPointer(), split_layers->GetBufferSize(), IID_PPV_ARGS(&cs_rs_split));
    std::printf("split RS     0x%08X\n", unsigned(hr));
    ok &= SUCCEEDED(hr);
    hr = dev->CreateRootSignature(0, layer1_seed->GetBufferPointer(), layer1_seed->GetBufferSize(), IID_PPV_ARGS(&cs_rs_seed));
    std::printf("seed RS      0x%08X\n", unsigned(hr));
    ok &= SUCCEEDED(hr);
    hr = dev->CreateRootSignature(0, layer1_warp->GetBufferPointer(), layer1_warp->GetBufferSize(), IID_PPV_ARGS(&cs_rs_warp));
    std::printf("warp RS      0x%08X\n", unsigned(hr));
    ok &= SUCCEEDED(hr);
    hr = dev->CreateRootSignature(0, vs->GetBufferPointer(), vs->GetBufferSize(), IID_PPV_ARGS(&gfx_rs));
    std::printf("graphics RS  0x%08X\n", unsigned(hr));
    ok &= SUCCEEDED(hr);
    if (!ok) return 1;

    ID3DBlob* cs[] = {depth_copy.Get(), depth_convert.Get(), clear_seed.Get(), fg_hud.Get(), fill.Get(), coverage.Get(), mask.Get(), near_mask.Get(), cockpit_mask.Get(), exposure_fit.Get(), clear_cockpit_depth.Get(), cockpit_env_update.Get(), character_mask.Get()};
    for (ID3DBlob* b : cs) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = cs_rs.Get();
        d.CS = {b->GetBufferPointer(), b->GetBufferSize()};
        ComPtr<ID3D12PipelineState> pso;
        hr = dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso));
        std::printf("compute PSO  0x%08X\n", unsigned(hr));
        ok &= SUCCEEDED(hr);
    }
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = cs_rs_split.Get();
        d.CS = {split_layers->GetBufferPointer(), split_layers->GetBufferSize()};
        ComPtr<ID3D12PipelineState> pso;
        hr = dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso));
        std::printf("split PSO    0x%08X\n", unsigned(hr));
        ok &= SUCCEEDED(hr);
    }
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = cs_rs_seed.Get();
        d.CS = {layer1_seed->GetBufferPointer(), layer1_seed->GetBufferSize()};
        ComPtr<ID3D12PipelineState> pso;
        hr = dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso));
        std::printf("seed PSO     0x%08X\n", unsigned(hr));
        ok &= SUCCEEDED(hr);
    }
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = cs_rs_warp.Get();
        d.CS = {layer1_warp->GetBufferPointer(), layer1_warp->GetBufferSize()};
        ComPtr<ID3D12PipelineState> pso;
        hr = dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso));
        std::printf("warp PSO     0x%08X\n", unsigned(hr));
        ok &= SUCCEEDED(hr);
    }
    const DXGI_FORMAT formats[] = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM,
                                   DXGI_FORMAT_R16G16B16A16_FLOAT};
    // A full-screen pass like warp.cpp's make_gfx_pso: `count` render targets.
    const auto gfx_pso = [&](ID3DBlob* pixel, const DXGI_FORMAT* fmts, UINT count) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = gfx_rs.Get();
        d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        d.PS = {pixel->GetBufferPointer(), pixel->GetBufferSize()};
        D3D12_RENDER_TARGET_BLEND_DESC rt{};
        rt.SrcBlend = D3D12_BLEND_ONE;
        rt.DestBlend = D3D12_BLEND_ZERO;
        rt.BlendOp = D3D12_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.SampleMask = UINT_MAX;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        d.DepthStencilState.StencilReadMask = 0xFF;
        d.DepthStencilState.StencilWriteMask = 0xFF;
        const D3D12_DEPTH_STENCILOP_DESC keep = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                                 D3D12_COMPARISON_FUNC_ALWAYS};
        d.DepthStencilState.FrontFace = keep;
        d.DepthStencilState.BackFace = keep;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = count;
        for (UINT i = 0; i < count; ++i) {
            d.BlendState.RenderTarget[i] = rt;
            d.RTVFormats[i] = fmts[i];
        }
        d.SampleDesc.Count = 1;
        ComPtr<ID3D12PipelineState> pso;
        return dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    };
    for (DXGI_FORMAT f : formats) {
        hr = gfx_pso(ps.Get(), &f, 1);
        std::printf("blit PSO %2d  0x%08X\n", int(f), unsigned(hr));
        ok &= SUCCEEDED(hr);
        // The compose pass: the picture's format and the HUD layer's (kWarpFormat, R16G16B16A16_FLOAT).
        const DXGI_FORMAT two[2] = {f, DXGI_FORMAT_R16G16B16A16_FLOAT};
        hr = gfx_pso(compose.Get(), two, 2);
        std::printf("compose PSO %2d 0x%08X\n", int(f), unsigned(hr));
        ok &= SUCCEEDED(hr);
    }
    std::printf("%s\n", ok ? "ALL OK" : "SOMETHING FAILED");
    return ok ? 0 : 1;
}
