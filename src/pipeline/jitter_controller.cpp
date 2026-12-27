#include "pipeline/jitter_controller.h"

#include <algorithm>
#include <cmath>

namespace ArkDLSS {

float JitterController::Halton(uint32_t index, uint32_t base) {
    float f = 1.0f;
    float result = 0.0f;
    while (index > 0) {
        f /= static_cast<float>(base);
        result += f * static_cast<float>(index % base);
        index /= base;
    }
    return result;
}

void JitterController::Configure(uint32_t renderWidth, uint32_t displayWidth) {
    if (renderWidth == 0 || displayWidth == 0) {
        m_phaseCount = 8;
        return;
    }
    const float scale = static_cast<float>(displayWidth) / static_cast<float>(renderWidth);
    const uint32_t computed = static_cast<uint32_t>(std::ceil(8.0f * scale * scale));
    m_phaseCount = std::clamp(computed, 8u, 64u);
}

void JitterController::Advance(float& outJitterX, float& outJitterY) {
    const uint32_t sampleIdx = (m_frameIndex % m_phaseCount) + 1;
    outJitterX = Halton(sampleIdx, 2) - 0.5f;
    outJitterY = Halton(sampleIdx, 3) - 0.5f;
    m_frameIndex++;
}

void JitterController::Reset() {
    m_frameIndex = 0;
}

} // namespace ArkDLSS
