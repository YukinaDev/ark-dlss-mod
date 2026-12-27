// Stage 1A Compute Shader: Full Screen-Space Motion Vectors for DLSS 4.5
// Combines static camera reprojection (UE 4.5 Reversed-Z SceneDepth via ClipToPrevClip)
// with UE 4.5 dynamic object velocity (R16G16_UNORM SceneVelocity buffer).

cbuffer CameraConstants : register(b0) {
    row_major float4x4 g_ClipToPrevClip;
    uint2    g_RenderSize;
    float2   g_InvRenderSize;
    float2   g_InvertSign; // (1 or -1) for live X/Y calibration
    float2   g_Padding;
};

Texture2D<float>    g_SceneDepth      : register(t0); // R32_FLOAT_X8X24_TYPELESS (Reversed-Z: 1=near, 0=far)
Texture2D<float2>   g_DynamicVelocity : register(t1); // UE 4.5 R16G16_UNORM (0,0 = static pixel)
RWTexture2D<float2> g_FullMotionVecs  : register(u0); // Output: R16G16_FLOAT pixel-space delta (curr -> prev)
RWTexture2D<float>  g_CleanDepthOut   : register(u1); // Output: R32_FLOAT clean non-typeless Reversed-Z depth

float2 DecodeUE4Velocity(float2 encoded) {
    // Exact UE 4.5 velocity encoding formula
    static const float kCenter = 32767.0f / 65535.0f;
    static const float kInvDiv = 1.0f / (0.499f * 0.5f);
    return (encoded - kCenter) * kInvDiv;
}

[numthreads(8, 8, 1)]
void CSMain(uint3 dispatchThreadId : SV_DispatchThreadID) {
    const uint2 pixel = dispatchThreadId.xy;
    if (pixel.x >= g_RenderSize.x || pixel.y >= g_RenderSize.y) {
        return;
    }

    const float2 uv = (float2(pixel) + 0.5f) * g_InvRenderSize;
    const float depth = g_SceneDepth.Load(int3(pixel, 0));

    // Reconstruct current NDC position (DirectX Y-up)
    const float2 currNdc = float2(uv.x * 2.0f - 1.0f, (1.0f - uv.y) * 2.0f - 1.0f);
    const float2 encodedDynVel = g_DynamicVelocity.Load(int3(pixel, 0));

    float2 prevNdc;
    if (encodedDynVel.x > 1e-5f || encodedDynVel.y > 1e-5f) {
        // Dynamic object: UE4 velocity encodes (currNdc - prevNdc)
        const float2 dynNdcDelta = DecodeUE4Velocity(encodedDynVel);
        prevNdc = currNdc - dynNdcDelta;
    } else {
        // Static geometry: reproject current clip point into previous clip space (UE4 row-vector)
        const float4 prevClip = mul(float4(currNdc, depth, 1.0f), g_ClipToPrevClip);
        prevNdc = (abs(prevClip.w) > 1e-6f) ? (prevClip.xy / prevClip.w) : currNdc;
    }

    // Streamline/DLSS expects pixel-space delta (previousPixel - currentPixel)
    const float2 deltaNdc = prevNdc - currNdc;
    float2 motionPixels = float2(
        deltaNdc.x * 0.5f * float(g_RenderSize.x) * g_InvertSign.x,
        -deltaNdc.y * 0.5f * float(g_RenderSize.y) * g_InvertSign.y
    );

    g_FullMotionVecs[pixel] = motionPixels;
    g_CleanDepthOut[pixel] = depth;
}
