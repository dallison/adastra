// Copyright 2026 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.

#pragma once

#include <cstdint>
#include <string_view>

namespace adastra {

// When DAVEOS_EXEC_PROFILE or ADASTRA_STARTUP_PROFILE is set, buffer
// "adastra: us phase=..." samples and write them on StartupFlushMarks().
// Marking itself does no I/O so SD log writes do not inflate phase deltas.
bool StartupProfileEnabled();
uint64_t StartupNowUs();
void StartupMark(std::string_view phase);
void StartupFlushMarks();

}  // namespace adastra
