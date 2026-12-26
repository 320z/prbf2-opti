#pragma once

#include <windows.h>
#include <cstdint>
#include <string>

namespace prbench {

// Enable DPI awareness early so 125%/150% Windows laptop scaling renders 1:1 physical pixels.
void applyDpiAwarenessFromEnv();

// Redirect SHGetFolderPath{A,W} / SHGetSpecialFolderPath{A,W} / SHGetKnownFolderPath
// (CSIDL_PERSONAL / FOLDERID_Documents) to PRBENCH_DOCS_DIR via IAT hooks across game modules.
int installDocsRedirectFromEnv();

// Strip window borders and pin to (0, 0, width, height) when PRBENCH_BORDERLESS=1.
void applyBorderlessStyleIfRequested(HWND hwnd, UINT width, UINT height);

// True when PRBENCH_FORCE_VSYNC_OFF=1 (forces D3DPRESENT_INTERVAL_IMMEDIATE).
bool shouldForceVsyncOff();

// Atomic counter of auto-continued "BF2 Error" dialogs.
void incrementAssertCount();
uint32_t getAssertCount();

// Write lightweight phase heartbeat (`prbench_phase.txt`) for external watchdog & live progress UI.
void writePhaseHeartbeat(const std::string& outDir, const char* phase, int progress, int total, bool force = false);

// Sample current process Working Set / Private Bytes / 32-bit Virtual Address headroom (MB).
struct ProcessMemSample {
    double workingSetMb = 0.0;
    double privateMb = 0.0;
    double freeVaMb = 0.0;
};
ProcessMemSample sampleProcessMemory();

} // namespace prbench
