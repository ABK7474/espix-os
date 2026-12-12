#pragma once

#include <Arduino.h>
#include <stdint.h>
#include <stddef.h>

// EspixOS Identity & Version
#define ESPIX_NAME          "EspixOS"
#define ESPIX_VERSION       "0.4.5"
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

// Feature Switches (set 0 to compile out for smaller Flash/RAM)
#define ESPIX_ENABLE_AI     1
#define ESPIX_ENABLE_VNC    1
#define ESPIX_VNC_AUTOSTART 1
#define ESPIX_ENABLE_ECC    1
#define ESPIX_ENABLE_EPKG   1
#define ESPIX_ENABLE_MDNS   1

// Kernel Ring Buffer (dmesg: 24 x 80 = 1920 B static RAM)
#define DMESG_MAX_LINES     24
#define DMESG_LINE_LEN      80

// Hardware Defaults
#define ESPIX_LED_PIN       2
#define ESPIX_SERIAL_BAUD   115200

// Default Root Credentials (stored hashed in /etc/shadow on first boot)
#define ESPIX_DEFAULT_USER  "root"
#define ESPIX_DEFAULT_PASS  "espix"
