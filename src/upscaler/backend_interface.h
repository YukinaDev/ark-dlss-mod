#pragma once

#include "pipeline/frame_inputs.h"

#include <cstdint>

namespace ArkDLSS {

enum class UpscalerMode : int {
    DLAA = 0,
    Quality = 1,
    Balanced = 2,
    Performance = 3,
    UltraPerformance = 4
};

enum class DLSSPreset : int {
    Default = 0,
    PresetM = 1, // DLSS 4.5 Transformer preset
    PresetL = 2, // DLSS 4.5 High-clarity preset
    PresetK = 3  // DLSS 4 Transformer preset
};

enum class ReflexMarker : int {
    SimulationStart = 0,
    SimulationEnd = 1,
    RenderSubmitStart = 2,
    RenderSubmitEnd = 3,
    PresentStart = 4,
    PresentEnd = 5
};

struct BackendCapabilities {
    bool supportsDLSSSR = false;
    bool supportsDLSSG = false;
    bool supportsMultiFG = false;
    bool supportsReflex = false;
    uint32_t maxFGMultiplier = 1;
};

// Abstract interface isolating pipeline extraction from the underlying NVIDIA Streamline API
// so Stage 1B (DX11 SR) upgrades cleanly to Stage 3 (DX12 SR + DLSS-G) with zero pipeline changes.
class IFrameBackend {
public:
    virtual ~IFrameBackend() = default;

    virtual const char* GetName() const = 0;
    virtual BackendCapabilities GetCapabilities() const = 0;

    virtual bool Initialize(void* nativeDevice, void* nativeSwapChain) = 0;
    virtual void Shutdown() = 0;
    virtual bool Resize(uint32_t displayWidth, uint32_t displayHeight) = 0;

    virtual bool EvaluateSR(const FrameInputs& inputs, UpscalerMode mode, DLSSPreset preset) = 0;
    virtual bool EvaluateFG(const FrameInputs& inputs, int multiplier) = 0;
    virtual void SetReflexMarker(ReflexMarker marker, uint64_t frameId) = 0;
};

} // namespace ArkDLSS
