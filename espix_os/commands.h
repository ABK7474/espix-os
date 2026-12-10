#pragma once

#include "shell.h"
#include <stddef.h>

typedef int (*CommandFn)(Shell& sh, int argc, char* argv[]);

struct CommandSpec {
    const char* name;
    const char* help;
    CommandFn fn;
};

int dispatchCommand(Shell& sh, int argc, char* argv[]);
size_t getCommandCount();
const CommandSpec& getCommandAt(size_t idx);
