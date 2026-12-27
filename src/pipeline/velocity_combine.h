#pragma once

#include <d3d11.h>
#include <cstdint>

namespace ArkDLSS {

// Stage 1A: Combines UE 4.5 Reversed-Z SceneDepth camera reprojection with dynamic
// SceneVelocity (R16G16_UNORM) into full pixel-space Motion Vectors (R16G16_FLOAT),
// and provides a live fullscreen Debug Visualizer overlay.
class VelocityCombine {
public:
    bool Initialize(ID3D11Device* device);
    void Shutdown();

    bool Dispatch(
        ID3D11DeviceContext* context,
        ID3D11Texture2D* depthTex,
        ID3D11Texture2D* dynamicVelocityTex,
        uint32_t renderWidth,
        uint32_t renderHeight,
        const float clipToPrevClip[16],
        bool invertMVX,
        bool invertMVY
    );

    // mode: 1 = Depth (Reversed-Z), 2 = Dynamic Velocity, 3 = Full Motion Vectors
    bool RenderDebugView(
        ID3D11DeviceContext* context,
        int mode,
        ID3D11Texture2D* depthTex,
        ID3D11Texture2D* dynamicVelocityTex,
        ID3D11RenderTargetView* outputRTV,
        uint32_t displayWidth,
        uint32_t displayHeight
    );

    ID3D11Texture2D* GetFullMotionVectorsTexture() const { return m_fullMVTex; }
    ID3D11Texture2D* GetCleanDepthTexture() const { return m_cleanDepthTex; }
    bool IsInitialized() const { return m_initialized; }

private:
    bool EnsureOutputTexture(uint32_t width, uint32_t height);
    ID3D11ShaderResourceView* GetOrCreateTypedSRV(ID3D11Texture2D* tex, bool isDepth);
    void ReleaseCachedSRVs();
    void ReleaseOutputTexture();

    ID3D11Device* m_device = nullptr;
    ID3D11ComputeShader* m_combineCS = nullptr;
    ID3D11Buffer* m_cameraCB = nullptr;

    ID3D11Texture2D* m_fullMVTex = nullptr;
    ID3D11UnorderedAccessView* m_fullMVUAV = nullptr;
    ID3D11ShaderResourceView* m_fullMVSRV = nullptr;
    ID3D11Texture2D* m_cleanDepthTex = nullptr;
    ID3D11UnorderedAccessView* m_cleanDepthUAV = nullptr;
    uint32_t m_width = 0;
    uint32_t m_height = 0;

    ID3D11Texture2D* m_cachedDepthTex = nullptr;
    ID3D11ShaderResourceView* m_cachedDepthSRV = nullptr;
    ID3D11Texture2D* m_cachedDynVelTex = nullptr;
    ID3D11ShaderResourceView* m_cachedDynVelSRV = nullptr;

    // Fullscreen Debug Visualizer resources
    ID3D11VertexShader* m_debugVS = nullptr;
    ID3D11PixelShader* m_debugPS = nullptr;
    ID3D11SamplerState* m_pointSampler = nullptr;
    ID3D11Buffer* m_debugCB = nullptr;

    bool m_initialized = false;
};

} // namespace ArkDLSS
