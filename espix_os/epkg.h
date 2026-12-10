#pragma once

#include "shell.h"

// Ultra-lean package manager (zero JSON parser overhead, streaming line index)
int cmd_epkg(Shell& sh, int argc, char* argv[]);

// Shared HTTP/HTTPS download helper (supports http:// and https://)
bool epkgDownloadToFile(const char* url, const char* dstAbsPath, SessionIO* errIo = nullptr);
