#pragma once

namespace audio_fix {

// Install the zero-delay guard that recovers missed
// sMhWwiseManager::triggerAreaTransition(..., type=1) calls after fast loads
// (such as direct quest resets or warm cached quest re-entries).
void Install();

bool Installed();

} // namespace audio_fix
