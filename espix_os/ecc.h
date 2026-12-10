#pragma once

#include "shell.h"
#include <stdint.h>

// Single-pass Mini-C bytecode compiler (ecc) and compact stack VM (EPX1 format).
// Allocates working buffers only while compiling/running (0 bytes idle RAM).

bool eccIsBinary(const char* absPath);
int  eccCompileFile(Shell& sh, const char* srcAbsPath, const char* outAbsPath);
int  eccRunFile(Shell& sh, const char* epxAbsPath);
