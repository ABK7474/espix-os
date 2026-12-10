#pragma once

#include "shell.h"

// Full-screen ANSI Terminal Dashboard (1980s/90s style split-pane TUI).
// File manager + live RAM/Flash bars + interactive GPIO/PWM/ADC & Jobs monitor.
// Allocates working state only while open (0 bytes idle RAM).
int runTuiDashboard(Shell& sh);
