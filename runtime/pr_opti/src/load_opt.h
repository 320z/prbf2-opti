#pragma once

#include <windows.h>

#include "config.h"

namespace propti {

using LoadOptLogFn = void (*)(const char* fmt, ...);

// Install load-time optimization hooks (L1 GameSpy, L2a/b/c shaders, L9 CPU probe, L10 FX cache, L11 UI tex)
void installLoadOptHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg,
                         const char* cacheFallbackDir, LoadOptLogFn logFn);
void flushLoadOptCaches();
void logLoadOptStats(LoadOptLogFn logFn);

} // namespace propti
