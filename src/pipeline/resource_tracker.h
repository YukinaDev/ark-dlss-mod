#pragma once

#include "pipeline/frame_inputs.h"

namespace ArkDLSS {

// Stage 1A scaffold: Tracks UE4.5 render targets (SceneColor, SceneDepth,
// SceneVelocity, HUDless) during each frame using signatures learned in Stage 0.
class ResourceTracker {
public:
    void ResetFrame();
    const FrameInputs& GetCurrentInputs() const { return m_inputs; }

private:
    FrameInputs m_inputs{};
};

} // namespace ArkDLSS
