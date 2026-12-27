#pragma once

#include <cstdint>

namespace ArkDLSS {

// Generates Halton(2, 3) sub-pixel camera jitter in [-0.5, 0.5]
// following NVIDIA's DLSS phase-count formula: ceil(8 * (displayWidth / renderWidth)^2).
class JitterController {
public:
    void Configure(uint32_t renderWidth, uint32_t displayWidth);
    void Advance(float& outJitterX, float& outJitterY);
    void Reset();

    uint32_t GetPhaseCount() const { return m_phaseCount; }
    uint32_t GetFrameIndex() const { return m_frameIndex; }

    static float Halton(uint32_t index, uint32_t base);

private:
    uint32_t m_phaseCount = 8;
    uint32_t m_frameIndex = 0;
};

} // namespace ArkDLSS
