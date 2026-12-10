#pragma once

#include <Arduino.h>
#include <stdint.h>
#include <stddef.h>

// EspixOS Identity & Version
#define ESPIX_NAME          "EspixOS"
#define ESPIX_VERSION       "0.2.0"
#define ESPIX_ARCH          "xtensa-esp32"
#define ESPIX_DEFAULT_HOST  "espix"

// Networking & E-SSH Settings
#define ESSH_DEFAULT_PORT   22
#define ESSH_MAX_SESSIONS   2
#define ESSH_TASK_STACK     10240
#define ESSH_MAX_FRAME_LEN  1024

// Shell & Terminal Settings
#define SHELL_MAX_LINE      256
#define SHELL_MAX_ARGS      24
#define SHELL_HISTORY_LEN   16
#define SHELL_MAX_ENV       16
#define SHELL_MAX_PATH      128

// Kernel Ring Buffer (dmesg)
#define DMESG_MAX_LINES     48
#define DMESG_LINE_LEN      96

// Hardware Defaults
#define ESPIX_LED_PIN       2
#define ESPIX_SERIAL_BAUD   115200

// Default Root Credentials (stored hashed in /etc/shadow on first boot)
#define ESPIX_DEFAULT_USER  "root"
#define ESPIX_DEFAULT_PASS  "espix"
