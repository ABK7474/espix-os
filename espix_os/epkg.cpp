#include "epkg.h"
#include "ecc.h"
#include "vfs.h"
#include "kernel.h"

#include <LittleFS.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <string.h>
#include <stdio.h>

static constexpr const char* EPKG_CONF_PATH  = "/etc/epkg.conf";
static constexpr const char* EPKG_INDEX_PATH = "/var/epkg.idx";
static constexpr const char* EPKG_DEFAULT_REPO =
    "https://raw.githubusercontent.com/ABK7474/espix-os/main/packages";

static String getRepoUrl() {
    bool ok = false;
    String s = vfs.readFileString(EPKG_CONF_PATH, &ok);
    s.trim();
    if (!ok || s.length() == 0) return String(EPKG_DEFAULT_REPO);
    while (s.endsWith("/")) s.remove(s.length() - 1);
    return s;
}

bool epkgDownloadToFile(const char* url, const char* dstAbsPath, SessionIO* errIo) {
    HTTPClient http;
    http.setTimeout(10000);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

    bool begun = false;
    WiFiClientSecure* secClient = nullptr;
    if (strncmp(url, "https://", 8) == 0) {
        secClient = new WiFiClientSecure();
        if (!secClient) return false;
        secClient->setInsecure();
        begun = http.begin(*secClient, url);
    } else {
        begun = http.begin(url);
    }

    if (!begun) {
        if (secClient) delete secClient;
        if (errIo) errIo->writeLine("epkg: invalid URL");
        return false;
    }

    int code = http.GET();
    if (code != 200) {
        if (errIo) errIo->printf("epkg: HTTP %d (%s)\r\n", code, http.errorToString(code).c_str());
        http.end();
        if (secClient) delete secClient;
        return false;
    }

    File f = LittleFS.open(dstAbsPath, "w");
    if (!f) {
        if (errIo) errIo->printf("epkg: cannot write '%s'\r\n", dstAbsPath);
        http.end();
        if (secClient) delete secClient;
        return false;
    }

    auto* stream = http.getStreamPtr();
    int remaining = http.getSize();
    uint8_t buf[512];
    size_t total = 0;
    uint32_t lastData = millis();

    while (http.connected() && (remaining > 0 || remaining == -1)) {
        size_t avail = stream->available();
        if (avail > 0) {
            int r = stream->readBytes(buf, avail > sizeof(buf) ? sizeof(buf) : avail);
            if (r > 0) {
                f.write(buf, r);
                total += (size_t)r;
                if (remaining > 0) remaining -= r;
                lastData = millis();
            }
        } else {
            if ((millis() - lastData) > 4000) break;
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }

    f.close();
    http.end();
    if (secClient) delete secClient;
    return total > 0;
}

// Parse one index line: name|version|type|desc|file
struct PkgEntry {
    char name[24];
    char ver[12];
    char type[8];
    char desc[64];
    char file[40];
};

static bool parseIndexLine(const char* line, PkgEntry& out) {
    if (!line || line[0] == '\0' || line[0] == '#') return false;
    char tmp[160];
    strncpy(tmp, line, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';

    char* parts[5];
    char* p = tmp;
    for (int i = 0; i < 5; i++) {
        parts[i] = p;
        char* sep = strchr(p, '|');
        if (i < 4) {
            if (!sep) return false;
            *sep = '\0';
            p = sep + 1;
        } else if (sep) {
            *sep = '\0';
        }
    }
    strncpy(out.name, parts[0], sizeof(out.name) - 1); out.name[sizeof(out.name) - 1] = '\0';
    strncpy(out.ver,  parts[1], sizeof(out.ver)  - 1); out.ver[sizeof(out.ver)   - 1] = '\0';
    strncpy(out.type, parts[2], sizeof(out.type) - 1); out.type[sizeof(out.type) - 1] = '\0';
    strncpy(out.desc, parts[3], sizeof(out.desc) - 1); out.desc[sizeof(out.desc) - 1] = '\0';
    strncpy(out.file, parts[4], sizeof(out.file) - 1); out.file[sizeof(out.file) - 1] = '\0';
    // Trim trailing CR/LF on file
    size_t fl = strlen(out.file);
    while (fl > 0 && (out.file[fl - 1] == '\r' || out.file[fl - 1] == '\n' || out.file[fl - 1] == ' ')) {
        out.file[--fl] = '\0';
    }
    return out.name[0] != '\0';
}

int cmd_epkg(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) {
        sh.io()->writeLine("usage: epkg <update|search [q]|install <pkg>|list|remove <pkg>|repo [url]>");
        return 1;
    }

    if (strcmp(argv[1], "repo") == 0) {
        if (argc >= 3) {
            String u(argv[2]);
            u += "\n";
            vfs.writeFile(EPKG_CONF_PATH, (const uint8_t*)u.c_str(), u.length(), false);
            sh.io()->printf("epkg repo set to: %s\r\n", argv[2]);
            return 0;
        }
        sh.io()->writeLine(getRepoUrl().c_str());
        return 0;
    }

    if (strcmp(argv[1], "update") == 0) {
        String url = getRepoUrl() + "/index.txt";
        sh.io()->printf("Fetching %s ...\r\n", url.c_str());
        if (!epkgDownloadToFile(url.c_str(), EPKG_INDEX_PATH, sh.io())) {
            sh.io()->writeLine("epkg: update failed (check Wi-Fi/internet)");
            return 1;
        }
        File f = LittleFS.open(EPKG_INDEX_PATH, "r");
        int count = 0;
        if (f) {
            while (f.available()) {
                String ln = f.readStringUntil('\n');
                ln.trim();
                PkgEntry pe;
                if (parseIndexLine(ln.c_str(), pe)) count++;
            }
            f.close();
        }
        sh.io()->printf("epkg: index updated (%d package(s) available)\r\n", count);
        return 0;
    }

    if (strcmp(argv[1], "search") == 0) {
        const char* query = (argc >= 3) ? argv[2] : "";
        File f = LittleFS.open(EPKG_INDEX_PATH, "r");
        if (!f) {
            sh.io()->writeLine("epkg: no index found. Run 'epkg update' first.");
            return 1;
        }
        sh.io()->writeLine("NAME         VER    TYPE  DESCRIPTION");
        int shown = 0;
        while (f.available()) {
            String ln = f.readStringUntil('\n');
            ln.trim();
            PkgEntry pe;
            if (!parseIndexLine(ln.c_str(), pe)) continue;
            if (query[0] == '\0' || strstr(pe.name, query) || strstr(pe.desc, query)) {
                sh.io()->printf("%-12s %-6s %-5s %s\r\n", pe.name, pe.ver, pe.type, pe.desc);
                shown++;
            }
        }
        f.close();
        if (shown == 0) sh.io()->writeLine("(no matching packages)");
        return 0;
    }

    if (strcmp(argv[1], "list") == 0) {
        sh.io()->writeLine("INSTALLED (/bin)     TYPE    SIZE");
        int count = 0;
        vfs.listDir("/bin", [&](const VfsEntry& ve) {
            if (ve.type != VfsEntryType::FILE) return;
            char p[SHELL_MAX_PATH];
            snprintf(p, sizeof(p), "/bin/%s", ve.name);
            const char* kind = eccIsBinary(p) ? "EPX1" : "SH";
            sh.io()->printf("%-20s %-6s %5u B\r\n", ve.name, kind, (unsigned)ve.size);
            count++;
        });
        if (count == 0) sh.io()->writeLine("(no packages installed)");
        return 0;
    }

    if (strcmp(argv[1], "remove") == 0) {
        if (argc < 3) { sh.io()->writeLine("usage: epkg remove <name>"); return 1; }
        char p[SHELL_MAX_PATH];
        snprintf(p, sizeof(p), "/bin/%s", argv[2]);
        if (vfs.remove(p, false)) {
            sh.io()->printf("epkg: removed '%s'\r\n", argv[2]);
            return 0;
        }
        sh.io()->printf("epkg: '%s' is not installed\r\n", argv[2]);
        return 1;
    }

    if (strcmp(argv[1], "install") == 0) {
        if (argc < 3) { sh.io()->writeLine("usage: epkg install <name>"); return 1; }
        const char* target = argv[2];

        File f = LittleFS.open(EPKG_INDEX_PATH, "r");
        if (!f) {
            sh.io()->writeLine("epkg: no index found. Run 'epkg update' first.");
            return 1;
        }
        PkgEntry pe{};
        bool found = false;
        while (f.available()) {
            String ln = f.readStringUntil('\n');
            ln.trim();
            if (parseIndexLine(ln.c_str(), pe) && strcmp(pe.name, target) == 0) {
                found = true;
                break;
            }
        }
        f.close();

        if (!found) {
            sh.io()->printf("epkg: package '%s' not found in index\r\n", target);
            return 1;
        }

        String url = getRepoUrl() + "/" + pe.file;
        char binPath[SHELL_MAX_PATH];
        snprintf(binPath, sizeof(binPath), "/bin/%s", pe.name);

        sh.io()->printf("Downloading %s (%s)...\r\n", pe.name, pe.ver);
        if (strcmp(pe.type, "c") == 0) {
            char tmpSrc[SHELL_MAX_PATH];
            snprintf(tmpSrc, sizeof(tmpSrc), "/tmp/%s.c", pe.name);
            if (!epkgDownloadToFile(url.c_str(), tmpSrc, sh.io())) return 1;
            int rc = eccCompileFile(sh, tmpSrc, binPath);
            vfs.remove(tmpSrc, false);
            if (rc != 0) return rc;
            sh.io()->printf("epkg: installed '%s' -> %s (run by typing '%s')\r\n", pe.name, binPath, pe.name);
            return 0;
        } else {
            if (!epkgDownloadToFile(url.c_str(), binPath, sh.io())) return 1;
            sh.io()->printf("epkg: installed '%s' -> %s\r\n", pe.name, binPath);
            return 0;
        }
    }

    sh.io()->writeLine("epkg: unknown subcommand");
    return 1;
}
