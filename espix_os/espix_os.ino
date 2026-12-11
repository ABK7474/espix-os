#include "espix_config.h"
#include "kernel.h"
#include "vfs.h"
#include "shell.h"
#include "essh.h"
#if ESPIX_ENABLE_VNC
#include "vnc.h"
#endif
#include "cron.h"

#include <WiFi.h>
#if ESPIX_ENABLE_MDNS
#include <ESPmDNS.h>
#endif
#include <memory>

// Serial UART console adapter (ttyS0)
class SerialIO : public SessionIO {
public:
    bool isConnected() override { return true; }

    int readByte(uint32_t timeoutMs) override {
        uint32_t start = millis();
        while (!Serial.available()) {
            if ((millis() - start) >= timeoutMs) return -1;
            vTaskDelay(pdMS_TO_TICKS(5));
        }
        return Serial.read();
    }

    size_t writeBytes(const uint8_t* data, size_t len) override {
        return Serial.write(data, len);
    }
};

static SerialIO serialIo;

static void serialShellTask(void*) {
    // Run /etc/init.rc on boot (Shell allocated on heap to keep task stack lean)
    {
        std::unique_ptr<Shell> initShell(new Shell(&serialIo, "init", "root"));
        if (initShell && vfs.exists("/etc/init.rc")) {
            initShell->execScript("/etc/init.rc");
        }
    }

    while (true) {
        std::unique_ptr<Shell> sh(new Shell(&serialIo, "ttyS0", "root"));
        if (sh) {
            sh->runInteractive(true);
        }
        serialIo.writeLine("Respawning ttyS0 shell...");
        vTaskDelay(pdMS_TO_TICKS(300));
    }
}

void setup() {
    Serial.begin(ESPIX_SERIAL_BAUD);
    delay(300);

    Serial.println("\r\n[boot] Starting " ESPIX_NAME " " ESPIX_VERSION "...");

    kernel.init();
    cronSched.init();
    kernel.connectSavedWifi();

#if ESPIX_ENABLE_MDNS
    if (MDNS.begin(kernel.getHostname())) {
        MDNS.addService("essh", "tcp", ESSH_DEFAULT_PORT);
#if ESPIX_ENABLE_VNC
        MDNS.addService("rfb", "tcp", VNC_DEFAULT_PORT);
#endif
        kernel.log("mdns", "Advertised %s.local", kernel.getHostname());
    }
#endif

    esshServer.start(ESSH_DEFAULT_PORT);
#if ESPIX_ENABLE_VNC && ESPIX_VNC_AUTOSTART
    vncServer.start(VNC_DEFAULT_PORT);
#endif

    // Print brief boot summary to serial
    String dmesg = vfs.readFileString("/proc/dmesg");
    Serial.print(dmesg);
    Serial.println();

    xTaskCreatePinnedToCore(serialShellTask, "ttyS0", 5120, nullptr, 1, nullptr, 1);
}

void loop() {
    // Tick cron scheduler once per second (zero extra FreeRTOS task stack!)
    cronSched.tick();
    vTaskDelay(pdMS_TO_TICKS(1000));
}
