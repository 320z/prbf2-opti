#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "config.h"

namespace propti {

using TexPrefetchLogFn = void (*)(const char* fmt, ...);

// Installs L7/L7v2 parallel ZIP prefetch hooks:
// - Sound prefetch during BfSound::handleEvent(5, 3) using hints from L6
// - Geometry prefetch during GeometryTemplateManager::loadUsedTemplates
// - Texture prefetch during TextureManager::sweep & sweepPass2 (ResourceMgr::postLoadLevel)
// Requires L5 (fast_archive_index) so prefetched streams are returned directly from FileManager::open.
bool installTexPrefetchHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, TexPrefetchLogFn logFn);

// Called on DLL shutdown to cleanly join persistent prefetch worker threads.
void shutdownTexPrefetch();

// Called by L6 (console_opt.cpp) when a .wav/.ogg sound path is seen in .con/.tweak files.
void recordSoundPrefetchHint(const char* path, size_t len);

// Called by L5 (file_index_opt.cpp) on archive mount/unmount to drop stale ZIP handles & hints.
void invalidatePrefetchCdCache();

// Called by L5 FileManager::open on read-mode archive lookups with an already-normalized path & hash.
// Returns a newly allocated PrefetchMemStream* (refCount=1) if the normalized path is in the active
// prefetch batch (waiting briefly if a worker is currently inflating it), or nullptr otherwise.
void* tryTakePrefetchedTextureStream(std::string_view normPath, uint64_t normHash);

void logTexPrefetchStats(TexPrefetchLogFn logFn);

} // namespace propti
