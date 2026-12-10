# EspixOS

**EspixOS**, **ESP32** için sıfırdan tasarlanmış, Linux mantığıyla çalışan çok hafif bir işletim sistemidir. POSIX benzeri Sanal Dosya Sistemi (`/`, `/proc`, `/dev`), 49 dahili Linux/donanım komutu içeren etkileşimli kabuk ve kendine özel şifreli uzak erişim protokolü (**E-SSH v1**) ile birlikte gelir.

> Detaylı Türkçe Kullanım ve Öğretici Rehber (PDF): [EspixOS_Kullanim_Rehberi.pdf](EspixOS_Kullanim_Rehberi.pdf)

---

## Öne Çıkan Özellikler

- **Hızlı ve Çok Hafif (v0.2.0):** `~0.6 sn` içinde açılır; klasik 520 KB SRAM'li (PSRAM'siz) bir ESP32 üzerinde Wi-Fi, mDNS, E-SSH sunucusu, LittleFS ve kabuk aynı anda çalışırken **~172 KB boş RAM** bırakır. `vi`, `ecc` ve `epkg` yalnızca çalışırken bellek ayırır (**boşta 0 bayt RAM yükü**).
- **Linux Mantığında Sanal Dosya Sistemi (VFS):**
  - `/` — Kalıcı **LittleFS** dosya sistemi (4 MB flash üzerinde `no_ota` bölüm şemasıyla **1.92 MB** alan): `/bin`, `/etc`, `/home`, `/root`, `/tmp`, `/var/log`.
  - `/proc` — Canlı çekirdek dosyaları: `cpuinfo`, `meminfo`, `tasks`, `uptime`, `version`, `net`, `dmesg`.
  - `/dev` — Donanım aygıt dosyaları: `/dev/led`, `/dev/gpio<N>`, `/dev/adc<N>`, `/dev/random` (donanımsal TRNG), `/dev/zero`, `/dev/null`.
- **Etkileşimli Kabuk (Shell) ve Betik Desteği:**
  - ANSI renkli istem (`root@espix:/root#`), Tab tamamlama (komut + dosya yolu), komut geçmişi, satır düzenleme, borulama (`|`), yönlendirme (`>`, `>>`), zincirleme (`;`, `&&`, `||`), `$VAR` / `$?`, kabuk betikleri (`sh`), açılışta otomatik çalışan `/etc/init.rc` ve dahili `edit` metin düzenleyici.
  - **53 Dahili Komut:** `ls`, `cd`, `pwd`, `cat`, `echo`, `touch`, `mkdir`, `rm`, `cp`, `mv`, `head`, `tail`, `grep`, `wc`, `hexdump`, `df`, `vi`, `edit`, `ecc`, `run`, `epkg`, `uname`, `uptime`, `free`, `ps`, `top`, `dmesg`, `date`, `ntp`, `sleep`, `hostname`, `whoami`, `id`, `passwd`, `clear`, `history`, `env`, `export`, `unset`, `sh`, `wifi`, `ifconfig`, `ping`, `nslookup`, `curl`, `gpio`, `i2cscan`, `sysinfo`, `reboot`, `poweroff`, `help`, `exit`.
- **1980'ler Tarzı Optimizasyonlu Geliştirme Araçları:**
  - **`vi` (Gap-Buffer Tam Ekran Editör):** Satır başına dinamik bellek ayırmadan tek parça tamponda $O(1)$ düzenleme (`hjkl`, ok tuşları, `i/a/o`, `dd`, `:w`, `:q`, `:wq`, `Ctrl+S`).
  - **`ecc` (Mini-C Bytecode Derleyici + Sanal Makine):** Tek geçişte 1-baytlık `EPX1` komutlarına derler (özyinelemeli Fibonacci **88 B**, sabit noktalı 3D dönen küp **1.263 B**!). `/bin/` içine derlenen programlar doğrudan Linux komutu gibi çalışır.
  - **`epkg` (Ultra-Hafif Paket Yöneticisi):** JSON yükü olmadan düz metin depo indeksinden (`packages/index.txt`) paket arar, GitHub'dan HTTPS ile indirir, `.c` paketlerini ESP32 üzerinde derleyip `/bin/` içine kurar (`epkg update`, `epkg search`, `epkg install cube3d`, `epkg list`, `epkg remove`).
- **Özel Ultra-Hafif Şifreli SSH Protokolü (E-SSH v1):**
  - Geçici **X25519** (Curve25519 ECDH) anahtar değişimi (Perfect Forward Secrecy).
  - Cihazın kalıcı parmak izine bağlı **HKDF-SHA256** anahtar türetme (`~/.espssh_known_hosts` ile TOFU doğrulaması).
  - ESP32 donanım hızlandırmalı **AES-256-GCM** çerçeve şifrelemesi ve artan sıra numarası ile tekrar saldırısı (replay) koruması.
  - `/etc/shadow` üzerinden tuzlu **HMAC-SHA256** challenge-response kimlik doğrulama (parola ağdan hiçbir zaman düz metin geçmez).
  - Etkileşimli terminal, tek komut çalıştırma ve şifreli dosya aktarımı (`put` / `get`) destekler.

---

## Mimari

```text
+-------------------------------------------------------------------+
|  BILGISAYAR (ISTEMCI)                                             |
|   * espssh root@192.168.x.x   (X25519 + AES-256-GCM E-SSH v1)     |
|   * espssh --serial /dev/ttyUSB0  (USB UART Seri Konsol)          |
+------------------------------+------------------------------------+
                               | Wi-Fi (TCP :22) veya USB UART
+------------------------------v------------------------------------+
|  ESPIXOS (ESP32)                                                  |
|  +------------------------+  +---------------------------------+  |
|  |  Kabuk (Shell)         |  |  E-SSH v1 Sunucusu (sshd)       |  |
|  |  49 komut, |, >, &&,   |<-|  2 eszamanli oturum,            |  |
|  |  Tab, gecmis, script   |  |  exec modu, sifreli SCP         |  |
|  +-----------+------------+  +---------------------------------+  |
|              v                                                    |
|  +-------------------------------------------------------------+  |
|  |  Sanal Dosya Sistemi (VFS)                                  |  |
|  |  / (LittleFS 1.92MB) | /proc (RAM/CPU/Task) | /dev (GPIO)   |  |
|  +-------------------------------------------------------------+  |
|  +-------------------------------------------------------------+  |
|  |  Cekirdek + FreeRTOS + lwIP Wi-Fi + mbedTLS                 |  |
|  +-------------------------------------------------------------+  |
+-------------------------------------------------------------------+
```

---

## Hızlı Kurulum

### Gereksinimler
- `arduino-cli` ve `esp32:esp32` çekirdeği (`3.x` / ESP-IDF 5.x)
- Python 3 + `cryptography` ve `pyserial` (`pip install cryptography pyserial`)

### Derleme ve ESP32'ye Yükleme

```bash
git clone <repo-adresi> espix-os
cd espix-os
make install-client   # ~/bin/espssh istemcisini kurar
make flash            # derler ve /dev/ttyUSB0 portuna yukler
```

### Bağlanma

**1. USB Seri Konsol:**
```bash
espssh --serial /dev/ttyUSB0
# Seri konsoldan cikmak icin Ctrl+] veya Enter ardindan ~. tuslarina basin
```

Kabuk içinden ev Wi-Fi ağına kalıcı olarak bağlanmak için:
```bash
wifi scan
wifi connect "WIFI_ADIN" "WIFI_SIFREN" --save
ifconfig
```
*(Kayıtlı Wi-Fi yoksa veya bağlantı başarısız olursa ESP32 otomatik olarak `EspixOS-AP` / şifre `espix1234` ağını açar ve `192.168.4.1` adresinden yayın yapar.)*

**2. Wi-Fi Üzerinden Şifreli E-SSH:**
Varsayılan giriş bilgileri: kullanıcı `root`, parola `espix` (**ilk girişte mutlaka `passwd` komutuyla değiştirin**).

```bash
# Etkilesimli kabuk
espssh root@192.168.4.1          # veya root@espix.local

# Tek komut calistirma
espssh root@192.168.4.1 "uname -a && free -h"

# /dev/led uzerinden dahili LED kontrolu
espssh root@192.168.4.1 "echo 1 > /dev/led"

# Sifreli dosya yukleme / indirme
espssh put ./betik.sh root@192.168.4.1:/root/betik.sh
espssh get root@192.168.4.1:/proc/meminfo ./meminfo.txt
```

---

## Proje Yapısı

```text
espix-os/
├── espix_os/
│   ├── espix_os.ino      # Acilis akisi, init.rc, seri ttyS0 gorevi
│   ├── espix_config.h    # OS ve E-SSH yapilandirma sabitleri
│   ├── kernel.h / .cpp   # dmesg, /etc/shadow giris, host key, Wi-Fi
│   ├── vfs.h / .cpp      # LittleFS + sanal /proc ve /dev
│   ├── shell.h / .cpp    # Satir duzenleyici, Tab tamamlama, pipe/yonlendirme
│   ├── commands.h / .cpp # 53 dahili Linux ve ESP32 komutu
│   ├── editor.h / .cpp   # Gap-Buffer tam ekran vi editoru
│   ├── ecc.h / .cpp      # Tek gecisli Mini-C derleyici ve EPX1 sanal makinesi
│   ├── epkg.h / .cpp     # Ultra-hafif HTTPS paket yoneticisi
│   └── essh.h / .cpp     # E-SSH v1 sifreli TCP sunucusu ve SCP
├── packages/             # epkg paket deposu (cube3d.c, matrix.c, blink.c, sysmon.sh)
├── client/
│   └── espssh            # Python 3 CLI istemcisi (SSH, SCP, seri konsol)
├── docs/
│   └── EspixOS_Kullanim_Rehberi.tex
├── EspixOS_Kullanim_Rehberi.pdf
└── Makefile
```

## Güvenlik Notu

Varsayılan giriş bilgileri (`root` / `espix`) ve yedek AP parolası (`espix1234`) yalnızca ilk kurulum içindir. İlk bağlantıdan sonra `passwd` ile parolanızı değiştirin ve kendi Wi-Fi bilgilerinizi `wifi connect ... --save` ile kaydedin.

## Lisans

MIT — detaylar için [LICENSE](LICENSE) dosyasına bakın.
