#pragma once
#include "Json.h"
#include <functional>

namespace tv::settings {

// Thread-safe read of %LOCALAPPDATA%\TailRemote\settings.json (returns {} on missing/corrupt).
JsonDoc read();

// Thread-safe atomic read-modify-write of %LOCALAPPDATA%\TailRemote\settings.json.
// Holds a process-wide mutex across read -> mutate -> atomic temp-file replace.
void update(const std::function<void(MutJsonVal)>& mutate);

} // namespace tv::settings
