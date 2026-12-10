#pragma once

#include "shell.h"

// Full-screen ANSI vi-compatible editor backed by a single contiguous Gap Buffer.
// Zero per-line allocations, zero idle RAM usage when not running.
int runViEditor(Shell& sh, const char* absPath);
