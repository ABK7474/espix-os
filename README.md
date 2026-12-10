# EspixOS

**EspixOS** is an ultra-lightweight, Linux-inspired operating system built specifically for the **ESP32**, featuring a POSIX-like Virtual File System (`/`, `/proc`, `/dev`), an interactive shell with 49 built-in Linux/hardware commands, and a custom encrypted remote access protocol (**E-SSH v1**).

> Full Turkish Tutorial & Reference Manual (PDF): [EspixOS_Kullanim_Rehberi.pdf](EspixOS_Kullanim_Rehberi.pdf)

---

## Highlights

- **Fast & Lean:** Boots in `~0.6s`, leaving **~172 KB free heap RAM** while Wi-Fi, mDNS, E-SSH server, LittleFS, and an interactive shell run simultaneously on a classic 520 KB SRAM ESP32 (no PSRAM required).
- **Linux-Style Virtual File System (VFS):**
  - `/` — Persistent **LittleFS** storage (1.92 MB on 4 MB flash with `no_ota` partition scheme) with `/bin`, `/etc`, `/home`, `/root`, `/tmp`, `/var/log`.
  - `/proc` — Live kernel virtual files: `cpuinfo`, `meminfo`, `tasks`, `uptime`, `version`, `net`, `dmesg`.
  - `/dev` — Hardware device files: `/dev/led`, `/dev/gpio<N>`, `/dev/adc<N>`, `/dev/random` (TRNG), `/dev/zero`, `/dev/null`.
- **Interactive Shell & Scripting:**
  - ANSI colored prompt (`root@espix:/root#`), Tab completion (commands + paths), command history, line editing, pipes (`|`), redirections (`>`, `>>`), chaining (`;`, `&&`, `||`), `$VAR` / `$?`, shell scripts (`sh`), `/etc/init.rc` startup script, and a built-in `edit` text editor.
  - **49 Built-in Commands:** `ls`, `cd`, `pwd`, `cat`, `echo`, `touch`, `mkdir`, `rm`, `cp`, `mv`, `head`, `tail`, `grep`, `wc`, `hexdump`, `df`, `edit`, `uname`, `uptime`, `free`, `ps`, `top`, `dmesg`, `date`, `ntp`, `sleep`, `hostname`, `whoami`, `id`, `passwd`, `clear`, `history`, `env`, `export`, `unset`, `sh`, `wifi`, `ifconfig`, `ping`, `nslookup`, `curl`, `gpio`, `i2cscan`, `sysinfo`, `reboot`, `poweroff`, `help`, `exit`.
- **Custom Ultra-Lightweight Encrypted SSH (E-SSH v1):**
  - Ephemeral **X25519** (Curve25519 ECDH) key exchange with Perfect Forward Secrecy.
  - **HKDF-SHA256** directional key derivation bound to the device's persistent host fingerprint (TOFU verification via `~/.espssh_known_hosts`).
  - Hardware-accelerated **AES-256-GCM** framed transport with monotonic sequence nonces.
  - Salted **HMAC-SHA256** challenge-response authentication against `/etc/shadow` (passwords never traverse the wire in plaintext).
  - Supports interactive PTY sessions, one-shot command execution, and encrypted file transfer (`put` / `get`).

---

## Architecture

```text
+-------------------------------------------------------------------+
|  HOST PC                                                          |
|   * espssh root@192.168.x.x   (X25519 + AES-256-GCM E-SSH v1)     |
|   * espssh --serial /dev/ttyUSB0  (USB UART Console)              |
+------------------------------+------------------------------------+
                               | Wi-Fi (TCP :22) or USB UART
+------------------------------v------------------------------------+
|  ESPIXOS (ESP32)                                                  |
|  +------------------------+  +---------------------------------+  |
|  |  Shell Interpreter     |  |  E-SSH v1 Server (sshd)         |  |
|  |  49 cmds, |, >, &&,    |<-|  Up to 2 concurrent sessions,   |  |
|  |  Tab, history, scripts |  |  exec mode, encrypted SCP       |  |
|  +-----------+------------+  +---------------------------------+  |
|              v                                                    |
|  +-------------------------------------------------------------+  |
|  |  Virtual File System (VFS)                                  |  |
|  |  / (LittleFS 1.92MB) | /proc (RAM/CPU/Tasks) | /dev (GPIO)  |  |
|  +-------------------------------------------------------------+  |
|  +-------------------------------------------------------------+  |
|  |  Kernel + FreeRTOS + lwIP Wi-Fi + mbedTLS                   |  |
|  +-------------------------------------------------------------+  |
+-------------------------------------------------------------------+
```

---

## Quick Start

### Prerequisites
- `arduino-cli` with `esp32:esp32` core (`3.x` / ESP-IDF 5.x)
- Python 3 with `cryptography` and `pyserial` (`pip install cryptography pyserial`)

### Build & Flash

```bash
git clone <your-repo-url> espix-os
cd espix-os
make install-client   # installs ~/bin/espssh
make flash            # compiles & uploads to /dev/ttyUSB0
```

### Connect

**1. USB Serial Console:**
```bash
espssh --serial /dev/ttyUSB0
# Press Ctrl+] to exit serial console
```

Configure persistent Wi-Fi from inside the shell:
```bash
wifi scan
wifi connect "YOUR_SSID" "YOUR_PASSWORD" --save
ifconfig
```
*(If no Wi-Fi is saved or STA fails, EspixOS automatically starts SoftAP `EspixOS-AP` / password `espix1234` at `192.168.4.1`.)*

**2. Encrypted E-SSH over Wi-Fi:**
Default credentials: user `root`, password `espix` (**change immediately using `passwd`**).

```bash
# Interactive shell
espssh root@192.168.4.1          # or root@espix.local

# One-shot remote command
espssh root@192.168.4.1 "uname -a && free -h"

# Toggle onboard LED via /dev/led
espssh root@192.168.4.1 "echo 1 > /dev/led"

# Encrypted file upload / download
espssh put ./script.sh root@192.168.4.1:/root/script.sh
espssh get root@192.168.4.1:/proc/meminfo ./meminfo.txt
```

---

## Project Layout

```text
espix-os/
├── espix_os/
│   ├── espix_os.ino      # Boot flow, init.rc, serial ttyS0 task
│   ├── espix_config.h    # Tunable OS & E-SSH constants
│   ├── kernel.h / .cpp   # dmesg, /etc/shadow auth, host key, Wi-Fi
│   ├── vfs.h / .cpp      # LittleFS + virtual /proc and /dev
│   ├── shell.h / .cpp    # Line editor, Tab completion, parser, pipes
│   ├── commands.h / .cpp # 49 built-in Linux & ESP32 commands
│   └── essh.h / .cpp     # E-SSH v1 encrypted TCP server & SCP
├── client/
│   └── espssh            # Python 3 CLI client (SSH, SCP, serial)
├── docs/
│   └── EspixOS_Kullanim_Rehberi.tex
├── EspixOS_Kullanim_Rehberi.pdf
└── Makefile
```

## Security Notice

Default credentials (`root` / `espix`) and fallback SoftAP password (`espix1234`) are intended strictly for initial bring-up. Run `passwd` after first login and configure your own Wi-Fi credentials with `wifi connect ... --save`.

## License

MIT — see [LICENSE](LICENSE).
