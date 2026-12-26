#pragma once

#include <windows.h>

#include "config.h"
#include "pr_patch.h"

namespace propti {

using SimOptLogFn = LogFn;

bool installSimOptHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, SimOptLogFn logFn);
void setSimFrameInterpGuards(bool enabled);
void resetSimCaches();
void logSimOptStats(SimOptLogFn logFn);

} // namespace propti
