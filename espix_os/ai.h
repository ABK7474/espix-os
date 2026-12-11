#pragma once

#include "espix_config.h"
#include "shell.h"

// Entry point for the 'ai' built-in command (Espix-AI Edge INT8 Neural Engine)
int runAiCommand(Shell& sh, int argc, char* argv[]);
