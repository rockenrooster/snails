#pragma once

#include "cpu.h"

namespace snails {

// Replaces the engine's hot C runtime routines with native code (see natives.cpp).
void install_natives(Cpu& cpu);

}  // namespace snails
