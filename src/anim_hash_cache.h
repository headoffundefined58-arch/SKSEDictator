#pragma once
#include <windows.h>
#include <string>

namespace SDCacheRuntime {

// Loads SKSEDictator_AnimHash.bin if present and valid for current MO2 modlist.
void init(const std::wstring& cachePath, const std::wstring& modlistPath, bool enabled);
// Installs module-scoped IAT hooks on OpenAnimationReplacer.dll once it is loaded.
void patchOarIat(HMODULE oarModule);
// Human-readable status line for SKSEDictator.log.
std::wstring statusLine();

} // namespace SDCacheRuntime
