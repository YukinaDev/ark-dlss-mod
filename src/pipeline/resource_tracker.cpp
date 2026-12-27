#include "pipeline/resource_tracker.h"

namespace ArkDLSS {

void ResourceTracker::ResetFrame() {
    m_inputs = FrameInputs{};
}

} // namespace ArkDLSS
