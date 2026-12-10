#include "commands.h"
#include "kernel.h"
#include "vfs.h"
#include "hw.h"
#include "jobs.h"
#include "cron.h"
#include "tui.h"
#include "vnc.h"
#include "editor.h"
#include "ecc.h"
#include "epkg.h"

#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Wire.h>
#include <time.h>
#include <lwip/inet.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include <ping/ping_sock.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_system.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static void printNormalizedNewlines(SessionIO* io, const String& s) {
    // Convert bare \n to \r\n for clean terminal display when interactive
    if (!io->isInteractive()) {
        io->writeBytes((const uint8_t*)s.c_str(), s.length());
        return;
    }
    const char* p = s.c_str();
    const char* chunk = p;
    while (*p) {
        if (*p == '\n' && (p == s.c_str() || *(p - 1) != '\r')) {
            if (p > chunk) io->writeBytes((const uint8_t*)chunk, (size_t)(p - chunk));
            io->writeBytes((const uint8_t*)"\r\n", 2);
            p++;
            chunk = p;
        } else {
            p++;
        }
    }
    if (p > chunk) io->writeBytes((const uint8_t*)chunk, (size_t)(p - chunk));
}

// ---------------- File & Directory Commands ----------------

static int cmd_pwd(Shell& sh, int, char*[]) {
    sh.io()->writeLine(sh.cwd());
    return 0;
}

static int cmd_cd(Shell& sh, int argc, char* argv[]) {
    const char* target = (argc > 1) ? argv[1] : sh.getEnv("HOME");
    if (!target) target = "/";
    char path[SHELL_MAX_PATH];
    VFS::normalizePath(sh.cwd(), target, path, sizeof(path));
    if (!vfs.isDir(path)) {
        sh.io()->printf("cd: %s: No such directory\r\n", target);
        return 1;
    }
    sh.setCwd(path);
    return 0;
}

static int cmd_ls(Shell& sh, int argc, char* argv[]) {
    bool longFmt = false;
    const char* target = ".";
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') {
            if (strchr(argv[i], 'l')) longFmt = true;
        } else {
            target = argv[i];
        }
    }
    char path[SHELL_MAX_PATH];
    VFS::normalizePath(sh.cwd(), target, path, sizeof(path));

    VfsEntryType t = vfs.stat(path);
    if (t == VfsEntryType::NONE) {
        sh.io()->printf("ls: cannot access '%s': No such file or directory\r\n", target);
        return 1;
    }
    if (t != VfsEntryType::DIR) {
        size_t sz = 0;
        vfs.stat(path, &sz);
        if (longFmt) sh.io()->printf("-rw-r--r-- %8u %s\r\n", (unsigned)sz, path);
        else sh.io()->writeLine(path);
        return 0;
    }

    int count = 0;
    bool color = sh.io()->isInteractive();
    vfs.listDir(path, [&](const VfsEntry& ve) {
        if (longFmt) {
            const char* mode = "-rw-r--r--";
            const char* col = "";
            const char* rst = color ? "\x1b[0m" : "";
            if (ve.type == VfsEntryType::DIR) { mode = "drwxr-xr-x"; col = color ? "\x1b[1;34m" : ""; }
            else if (ve.type == VfsEntryType::DEVICE) { mode = "crw-rw----"; col = color ? "\x1b[1;33m" : ""; }
            else if (ve.type == VfsEntryType::VIRTUAL_FILE) { mode = "-r--r--r--"; col = color ? "\x1b[1;36m" : ""; }
            sh.io()->printf("%s %8u %s%s%s\r\n", mode, (unsigned)ve.size, col, ve.name, rst);
        } else {
            const char* col = "";
            const char* suf = "";
            const char* rst = color ? "\x1b[0m" : "";
            if (ve.type == VfsEntryType::DIR) { col = color ? "\x1b[1;34m" : ""; suf = "/"; }
            else if (ve.type == VfsEntryType::DEVICE) { col = color ? "\x1b[1;33m" : ""; }
            else if (ve.type == VfsEntryType::VIRTUAL_FILE) { col = color ? "\x1b[1;36m" : ""; }
            sh.io()->printf("%s%s%s%s  ", col, ve.name, suf, rst);
            if (++count % 6 == 0) sh.io()->writeStr("\r\n");
        }
    });
    if (!longFmt && (count % 6 != 0)) sh.io()->writeStr("\r\n");
    return 0;
}

static int cmd_cat(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) {
        if (sh.hasStdin()) {
            printNormalizedNewlines(sh.io(), sh.stdinBuf());
            return 0;
        }
        sh.io()->writeLine("usage: cat <file> [...]");
        return 1;
    }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        char path[SHELL_MAX_PATH];
        VFS::normalizePath(sh.cwd(), argv[i], path, sizeof(path));
        bool ok = false;
        String s = vfs.readFileString(path, &ok);
        if (!ok) {
            sh.io()->printf("cat: %s: No such file\r\n", argv[i]);
            rc = 1;
        } else {
            printNormalizedNewlines(sh.io(), s);
        }
    }
    return rc;
}

static int cmd_echo(Shell& sh, int argc, char* argv[]) {
    bool noNl = false;
    int start = 1;
    if (argc > 1 && strcmp(argv[1], "-n") == 0) {
        noNl = true;
        start = 2;
    }
    for (int i = start; i < argc; i++) {
        if (i > start) sh.io()->writeStr(" ");
        sh.io()->writeStr(argv[i]);
    }
    if (!noNl) {
        sh.io()->writeStr(sh.io()->isInteractive() ? "\r\n" : "\n");
    }
    return 0;
}

static int cmd_touch(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) { sh.io()->writeLine("usage: touch <file>"); return 1; }
    char path[SHELL_MAX_PATH];
    VFS::normalizePath(sh.cwd(), argv[1], path, sizeof(path));
    if (!vfs.exists(path)) {
        if (!vfs.writeFile(path, (const uint8_t*)"", 0, false)) {
            sh.io()->printf("touch: cannot create '%s'\r\n", argv[1]);
            return 1;
        }
    }
    return 0;
}

static int cmd_mkdir(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) { sh.io()->writeLine("usage: mkdir <dir>"); return 1; }
    char path[SHELL_MAX_PATH];
    VFS::normalizePath(sh.cwd(), argv[1], path, sizeof(path));
    if (!vfs.mkdir(path)) {
        sh.io()->printf("mkdir: cannot create '%s'\r\n", argv[1]);
        return 1;
    }
    return 0;
}

static int cmd_rm(Shell& sh, int argc, char* argv[]) {
    bool rec = false;
    int idx = 1;
    if (argc > 1 && argv[1][0] == '-') {
        if (strchr(argv[1], 'r') || strchr(argv[1], 'R')) rec = true;
        idx = 2;
    }
    if (idx >= argc) { sh.io()->writeLine("usage: rm [-r] <path>"); return 1; }
    int rc = 0;
    for (int i = idx; i < argc; i++) {
        char path[SHELL_MAX_PATH];
        VFS::normalizePath(sh.cwd(), argv[i], path, sizeof(path));
        if (!vfs.remove(path, rec)) {
            sh.io()->printf("rm: cannot remove '%s'\r\n", argv[i]);
            rc = 1;
        }
    }
    return rc;
}

static int cmd_cp(Shell& sh, int argc, char* argv[]) {
    if (argc < 3) { sh.io()->writeLine("usage: cp <src> <dst>"); return 1; }
    char src[SHELL_MAX_PATH], dst[SHELL_MAX_PATH];
    VFS::normalizePath(sh.cwd(), argv[1], src, sizeof(src));
    VFS::normalizePath(sh.cwd(), argv[2], dst, sizeof(dst));
    if (!vfs.copy(src, dst)) {
        sh.io()->printf("cp: failed '%s' -> '%s'\r\n", argv[1], argv[2]);
        return 1;
    }
    return 0;
}

static int cmd_mv(Shell& sh, int argc, char* argv[]) {
    if (argc < 3) { sh.io()->writeLine("usage: mv <src> <dst>"); return 1; }
    char src[SHELL_MAX_PATH], dst[SHELL_MAX_PATH];
    VFS::normalizePath(sh.cwd(), argv[1], src, sizeof(src));
    VFS::normalizePath(sh.cwd(), argv[2], dst, sizeof(dst));
    if (!vfs.rename(src, dst)) {
        sh.io()->printf("mv: failed '%s' -> '%s'\r\n", argv[1], argv[2]);
        return 1;
    }
    return 0;
}

static int cmd_head_tail(Shell& sh, int argc, char* argv[], bool isTail) {
    int nLines = 10;
    const char* fileArg = nullptr;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            nLines = atoi(argv[++i]);
        } else if (argv[i][0] == '-' && isdigit((unsigned char)argv[i][1])) {
            nLines = atoi(argv[i] + 1);
        } else {
            fileArg = argv[i];
        }
    }
    String text;
    if (fileArg) {
        char path[SHELL_MAX_PATH];
        VFS::normalizePath(sh.cwd(), fileArg, path, sizeof(path));
        bool ok = false;
        text = vfs.readFileString(path, &ok);
        if (!ok) { sh.io()->printf("%s: cannot open '%s'\r\n", isTail ? "tail" : "head", fileArg); return 1; }
    } else if (sh.hasStdin()) {
        text = sh.stdinBuf();
    } else {
        sh.io()->printf("usage: %s [-n N] <file>\r\n", isTail ? "tail" : "head");
        return 1;
    }

    // Count lines
    int total = 0;
    for (size_t i = 0; i < text.length(); i++) if (text[i] == '\n') total++;
    if (text.length() > 0 && text[text.length() - 1] != '\n') total++;

    int skip = isTail ? max(0, total - nLines) : 0;
    int limit = isTail ? total : nLines;
    int cur = 0, pos = 0;
    while (pos < (int)text.length()) {
        int nl = text.indexOf('\n', pos);
        String line = (nl < 0) ? text.substring(pos) : text.substring(pos, nl);
        line.replace("\r", "");
        if (cur >= skip && cur < limit) {
            sh.io()->writeStr(line.c_str());
            sh.io()->writeStr(sh.io()->isInteractive() ? "\r\n" : "\n");
        }
        cur++;
        if (nl < 0) break;
        pos = nl + 1;
    }
    return 0;
}

static int cmd_head(Shell& sh, int argc, char* argv[]) { return cmd_head_tail(sh, argc, argv, false); }
static int cmd_tail(Shell& sh, int argc, char* argv[]) { return cmd_head_tail(sh, argc, argv, true); }

static int cmd_grep(Shell& sh, int argc, char* argv[]) {
    bool ignoreCase = false, showNum = false, invert = false;
    const char* pattern = nullptr;
    const char* fileArg = nullptr;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') {
            if (strchr(argv[i], 'i')) ignoreCase = true;
            if (strchr(argv[i], 'n')) showNum = true;
            if (strchr(argv[i], 'v')) invert = true;
        } else if (!pattern) {
            pattern = argv[i];
        } else {
            fileArg = argv[i];
        }
    }
    if (!pattern) { sh.io()->writeLine("usage: grep [-inv] <pattern> [file]"); return 1; }

    String text;
    if (fileArg) {
        char path[SHELL_MAX_PATH];
        VFS::normalizePath(sh.cwd(), fileArg, path, sizeof(path));
        bool ok = false;
        text = vfs.readFileString(path, &ok);
        if (!ok) { sh.io()->printf("grep: %s: No such file\r\n", fileArg); return 1; }
    } else if (sh.hasStdin()) {
        text = sh.stdinBuf();
    } else {
        sh.io()->writeLine("grep: no input");
        return 1;
    }

    String pat(pattern);
    if (ignoreCase) pat.toLowerCase();

    int lineNo = 0, matches = 0, pos = 0;
    while (pos < (int)text.length()) {
        int nl = text.indexOf('\n', pos);
        String line = (nl < 0) ? text.substring(pos) : text.substring(pos, nl);
        line.replace("\r", "");
        lineNo++;

        String cmp = line;
        if (ignoreCase) cmp.toLowerCase();
        bool found = (cmp.indexOf(pat) >= 0);
        if (invert) found = !found;
        if (found) {
            matches++;
            if (showNum) sh.io()->printf("%d:", lineNo);
            sh.io()->writeStr(line.c_str());
            sh.io()->writeStr(sh.io()->isInteractive() ? "\r\n" : "\n");
        }
        if (nl < 0) break;
        pos = nl + 1;
    }
    return matches > 0 ? 0 : 1;
}

static int cmd_wc(Shell& sh, int argc, char* argv[]) {
    bool linesOnly = false;
    const char* fileArg = nullptr;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-l") == 0) linesOnly = true;
        else fileArg = argv[i];
    }
    String text;
    if (fileArg) {
        char path[SHELL_MAX_PATH];
        VFS::normalizePath(sh.cwd(), fileArg, path, sizeof(path));
        bool ok = false;
        text = vfs.readFileString(path, &ok);
        if (!ok) { sh.io()->printf("wc: %s: No such file\r\n", fileArg); return 1; }
    } else if (sh.hasStdin()) {
        text = sh.stdinBuf();
    } else {
        sh.io()->writeLine("usage: wc [-l] [file]");
        return 1;
    }

    size_t lines = 0, words = 0, bytes = text.length();
    bool inWord = false;
    for (size_t i = 0; i < bytes; i++) {
        char c = text[i];
        if (c == '\n') lines++;
        if (isspace((unsigned char)c)) inWord = false;
        else if (!inWord) { inWord = true; words++; }
    }
    if (linesOnly) sh.io()->printf("%lu\r\n", (unsigned long)lines);
    else sh.io()->printf("%7lu %7lu %7lu %s\r\n",
                         (unsigned long)lines, (unsigned long)words, (unsigned long)bytes,
                         fileArg ? fileArg : "");
    return 0;
}

static int cmd_hexdump(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) { sh.io()->writeLine("usage: hexdump <file> [max_bytes]"); return 1; }
    char path[SHELL_MAX_PATH];
    VFS::normalizePath(sh.cwd(), argv[1], path, sizeof(path));
    size_t limit = (argc > 2) ? (size_t)atoi(argv[2]) : 256;
    if (limit > 1024) limit = 1024;

    uint8_t* buf = (uint8_t*)malloc(limit);
    if (!buf) return 1;
    int n = vfs.readFile(path, buf, limit);
    if (n < 0) {
        free(buf);
        sh.io()->printf("hexdump: cannot read '%s'\r\n", argv[1]);
        return 1;
    }
    for (int off = 0; off < n; off += 16) {
        sh.io()->printf("%04x  ", off);
        for (int i = 0; i < 16; i++) {
            if (off + i < n) sh.io()->printf("%02x ", buf[off + i]);
            else sh.io()->writeStr("   ");
            if (i == 7) sh.io()->writeStr(" ");
        }
        sh.io()->writeStr(" |");
        for (int i = 0; i < 16 && off + i < n; i++) {
            uint8_t b = buf[off + i];
            char ch = (b >= 32 && b < 127) ? (char)b : '.';
            sh.io()->writeBytes((const uint8_t*)&ch, 1);
        }
        sh.io()->writeLine("|");
    }
    free(buf);
    return 0;
}

static int cmd_df(Shell& sh, int, char*[]) {
    size_t tot = vfs.totalBytes();
    size_t used = vfs.usedBytes();
    size_t avail = tot > used ? (tot - used) : 0;
    unsigned pct = tot > 0 ? (unsigned)((used * 100ULL) / tot) : 0;
    sh.io()->writeLine("Filesystem       Size     Used    Avail Use% Mounted on");
    sh.io()->printf("littlefs      %5luKB  %5luKB  %5luKB %3u%% /\r\n",
                    (unsigned long)(tot / 1024), (unsigned long)(used / 1024),
                    (unsigned long)(avail / 1024), pct);
    sh.io()->writeLine("procfs            0KB      0KB      0KB   0% /proc");
    sh.io()->writeLine("devfs             0KB      0KB      0KB   0% /dev");
    return 0;
}

static int cmd_edit(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) { sh.io()->writeLine("usage: edit <file>"); return 1; }
    if (!sh.rawIo()->isInteractive()) { sh.io()->writeLine("edit: requires interactive terminal"); return 1; }

    char path[SHELL_MAX_PATH];
    VFS::normalizePath(sh.cwd(), argv[1], path, sizeof(path));

    bool ok = false;
    String content = vfs.readFileString(path, &ok);
    sh.io()->printf("\x1b[1;36m--- Espix Mini Editor: %s ---\x1b[0m\r\n", path);
    sh.io()->writeLine("Commands on a new line: .w (save), .q (quit), .wq (save&quit), .p (print), .c (clear), .d (delete last line)");
    if (ok && content.length() > 0) {
        sh.io()->writeLine("Current content:");
        printNormalizedNewlines(sh.io(), content);
    }

    char line[SHELL_MAX_LINE];
    while (sh.rawIo()->isConnected()) {
        sh.io()->writeStr("> ");
        size_t len = 0;
        while (sh.rawIo()->isConnected()) {
            int c = sh.rawIo()->readByte(100);
            if (c == -1) continue;
            if (c == -2) return 0;
            if (c == '\r' || c == '\n') { sh.io()->writeStr("\r\n"); break; }
            if (c == 0x03) { sh.io()->writeStr("^C\r\nAborted.\r\n"); return 0; }
            if ((c == 0x7F || c == 0x08) && len > 0) { len--; sh.io()->writeStr("\b \b"); continue; }
            if (c >= 32 && c < 127 && len < sizeof(line) - 1) {
                line[len++] = (char)c;
                uint8_t b = (uint8_t)c;
                sh.io()->writeBytes(&b, 1);
            }
        }
        line[len] = '\0';
        if (strcmp(line, ".q") == 0) break;
        if (strcmp(line, ".w") == 0 || strcmp(line, ".wq") == 0) {
            if (vfs.writeFile(path, (const uint8_t*)content.c_str(), content.length(), false)) {
                sh.io()->printf("Saved %u bytes to %s\r\n", (unsigned)content.length(), path);
            } else {
                sh.io()->printf("Error saving %s\r\n", path);
            }
            if (strcmp(line, ".wq") == 0) break;
            continue;
        }
        if (strcmp(line, ".p") == 0) {
            printNormalizedNewlines(sh.io(), content);
            continue;
        }
        if (strcmp(line, ".c") == 0) {
            content = "";
            sh.io()->writeLine("(cleared)");
            continue;
        }
        if (strcmp(line, ".d") == 0) {
            if (content.endsWith("\n")) content.remove(content.length() - 1);
            int idx = content.lastIndexOf('\n');
            if (idx >= 0) content = content.substring(0, idx + 1);
            else content = "";
            sh.io()->writeLine("(last line deleted)");
            continue;
        }
        content += line;
        content += "\n";
    }
    return 0;
}

// ---------------- System & Process Commands ----------------

static int cmd_uname(Shell& sh, int argc, char* argv[]) {
    if (argc > 1 && strcmp(argv[1], "-a") == 0) {
        sh.io()->printf("%s %s %s %s FreeRTOS/%s\r\n",
                        ESPIX_NAME, kernel.getHostname(), ESPIX_VERSION, ESPIX_ARCH, tskKERNEL_VERSION_NUMBER);
    } else {
        sh.io()->writeLine(ESPIX_NAME);
    }
    return 0;
}

static int cmd_uptime(Shell& sh, int, char*[]) {
    char up[32];
    kernel.formatUptime(up, sizeof(up));
    sh.io()->printf("up %s, %d ssh session(s), free RAM %lu KB\r\n",
                    up, kernel.activeSshSessions(), (unsigned long)(ESP.getFreeHeap() / 1024));
    return 0;
}

static int cmd_free(Shell& sh, int argc, char* argv[]) {
    bool human = (argc > 1 && strcmp(argv[1], "-h") == 0);
    size_t tot = ESP.getHeapSize();
    size_t fre = ESP.getFreeHeap();
    size_t used = tot - fre;
    size_t minf = ESP.getMinFreeHeap();
    size_t maxb = ESP.getMaxAllocHeap();
    sh.io()->writeLine("              total        used        free     minfree    maxblock");
    if (human) {
        sh.io()->printf("Mem:       %6luKB    %6luKB    %6luKB    %6luKB    %6luKB\r\n",
                        (unsigned long)(tot / 1024), (unsigned long)(used / 1024),
                        (unsigned long)(fre / 1024), (unsigned long)(minf / 1024),
                        (unsigned long)(maxb / 1024));
    } else {
        sh.io()->printf("Mem:       %8lu    %8lu    %8lu    %8lu    %8lu\r\n",
                        (unsigned long)tot, (unsigned long)used,
                        (unsigned long)fre, (unsigned long)minf, (unsigned long)maxb);
    }
    return 0;
}

static int cmd_ps(Shell& sh, int, char*[]) {
    String s = vfs.readFileString("/proc/tasks");
    printNormalizedNewlines(sh.io(), s);
    return 0;
}

static int cmd_top(Shell& sh, int, char*[]) {
    if (!sh.rawIo()->isInteractive()) {
        return cmd_ps(sh, 0, nullptr);
    }
    while (sh.rawIo()->isConnected()) {
        sh.io()->writeStr("\x1b[2J\x1b[H");
        char up[32];
        kernel.formatUptime(up, sizeof(up));
        sh.io()->printf("\x1b[1;36m%s top\x1b[0m - up %s | Heap: %lu/%lu KB | SSH: %d | (press 'q' or Ctrl+C)\r\n\r\n",
                        ESPIX_NAME, up,
                        (unsigned long)(ESP.getFreeHeap() / 1024),
                        (unsigned long)(ESP.getHeapSize() / 1024),
                        kernel.activeSshSessions());
        String tasks = vfs.readFileString("/proc/tasks");
        printNormalizedNewlines(sh.io(), tasks);

        // Wait 1s while polling for 'q' or Ctrl+C
        for (int i = 0; i < 10; i++) {
            int c = sh.rawIo()->readByte(100);
            if (c == 'q' || c == 'Q' || c == 0x03 || c == -2) {
                sh.io()->writeStr("\r\n");
                return 0;
            }
        }
    }
    return 0;
}

static int cmd_dmesg(Shell& sh, int, char*[]) {
    String s = vfs.readFileString("/proc/dmesg");
    printNormalizedNewlines(sh.io(), s);
    return 0;
}

static int cmd_hostname(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) {
        sh.io()->writeLine(kernel.getHostname());
        return 0;
    }
    if (!kernel.setHostname(argv[1])) {
        sh.io()->writeLine("hostname: invalid name");
        return 1;
    }
    sh.io()->printf("Hostname set to '%s'\r\n", kernel.getHostname());
    return 0;
}

static int cmd_whoami(Shell& sh, int, char*[]) {
    sh.io()->writeLine(sh.user());
    return 0;
}

static int cmd_id(Shell& sh, int, char*[]) {
    UserRecord rec;
    if (kernel.findUser(sh.user(), rec)) {
        sh.io()->printf("uid=%u(%s) gid=%u(%s) home=%s\r\n", rec.uid, rec.username, rec.gid, rec.username, rec.home);
    } else {
        sh.io()->printf("uid=0(%s) gid=0(%s)\r\n", sh.user(), sh.user());
    }
    return 0;
}

static int cmd_passwd(Shell& sh, int argc, char* argv[]) {
    const char* targetUser = (argc > 1) ? argv[1] : sh.user();
    char p1[64], p2[64];
    if (!sh.readMaskedLine("New password: ", p1, sizeof(p1))) return 1;
    if (!sh.readMaskedLine("Retype new password: ", p2, sizeof(p2))) return 1;
    if (strcmp(p1, p2) != 0) {
        sh.io()->writeLine("passwd: passwords do not match");
        return 1;
    }
    if (strlen(p1) < 3) {
        sh.io()->writeLine("passwd: password too short (min 3 chars)");
        return 1;
    }
    if (kernel.setUserPassword(targetUser, p1)) {
        sh.io()->printf("passwd: password updated for '%s'\r\n", targetUser);
        return 0;
    }
    sh.io()->writeLine("passwd: failed to update /etc/shadow");
    return 1;
}

static int cmd_date(Shell& sh, int, char*[]) {
    time_t now = time(nullptr);
    struct tm tmNow;
    localtime_r(&now, &tmNow);
    if (tmNow.tm_year + 1900 < 2020) {
        char up[32];
        kernel.formatUptime(up, sizeof(up));
        sh.io()->printf("RTC unsynced (uptime %s). Run 'ntp' when connected to internet.\r\n", up);
    } else {
        char buf[64];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S UTC", &tmNow);
        sh.io()->writeLine(buf);
    }
    return 0;
}

static int cmd_ntp(Shell& sh, int argc, char* argv[]) {
    const char* server = (argc > 1) ? argv[1] : "pool.ntp.org";
    long tzOffset = (argc > 2) ? atol(argv[2]) * 3600L : 3 * 3600L; // default UTC+3
    sh.io()->printf("Syncing clock with %s...\r\n", server);
    configTime(tzOffset, 0, server, "time.nist.gov");
    struct tm tmNow;
    if (getLocalTime(&tmNow, 6000)) {
        char buf[64];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmNow);
        sh.io()->printf("Clock synced: %s\r\n", buf);
        return 0;
    }
    sh.io()->writeLine("ntp: sync timed out");
    return 1;
}

static int cmd_sleep(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) { sh.io()->writeLine("usage: sleep <seconds>"); return 1; }
    float sec = atof(argv[1]);
    if (sec <= 0) return 0;
    uint32_t ms = (uint32_t)(sec * 1000.0f);
    uint32_t elapsed = 0;
    while (elapsed < ms) {
        if (!sh.rawIo()->isConnected()) return 130;
        uint32_t step = (ms - elapsed > 50) ? 50 : (ms - elapsed);
        if (sh.rawIo()->isInteractive()) {
            int c = sh.rawIo()->readByte(step);
            if (c == 0x03) { sh.io()->writeStr("^C\r\n"); return 130; }
        } else {
            vTaskDelay(pdMS_TO_TICKS(step));
        }
        elapsed += step;
    }
    return 0;
}

static int cmd_clear(Shell& sh, int, char*[]) {
    sh.io()->writeStr("\x1b[2J\x1b[H");
    return 0;
}

static int cmd_history(Shell& sh, int, char*[]) {
    for (int i = 0; i < sh.historyCount(); i++) {
        sh.io()->printf("%4d  %s\r\n", i + 1, sh.historyAt(i));
    }
    return 0;
}

static int cmd_env(Shell& sh, int, char*[]) {
    const EnvVar* tbl = sh.envTable();
    for (int i = 0; i < SHELL_MAX_ENV; i++) {
        if (tbl[i].used) sh.io()->printf("%s=%s\r\n", tbl[i].key, tbl[i].val);
    }
    return 0;
}

static int cmd_export(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) return cmd_env(sh, argc, argv);
    for (int i = 1; i < argc; i++) {
        char* eq = strchr(argv[i], '=');
        if (!eq) continue;
        *eq = '\0';
        sh.setEnv(argv[i], eq + 1);
    }
    return 0;
}

static int cmd_unset(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) return 1;
    sh.unsetEnv(argv[1]);
    return 0;
}

static int cmd_sh(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) { sh.io()->writeLine("usage: sh <script.sh>"); return 1; }
    char path[SHELL_MAX_PATH];
    VFS::normalizePath(sh.cwd(), argv[1], path, sizeof(path));
    return sh.execScript(path);
}

static int cmd_reboot(Shell& sh, int, char*[]) {
    sh.io()->writeLine("Rebooting EspixOS...");
    vTaskDelay(pdMS_TO_TICKS(250));
    ESP.restart();
    return 0;
}

static int cmd_poweroff(Shell& sh, int argc, char* argv[]) {
    uint64_t sec = (argc > 1) ? (uint64_t)atoll(argv[1]) : 0;
    if (sec > 0) {
        sh.io()->printf("Entering deep sleep for %llu s...\r\n", (unsigned long long)sec);
        esp_sleep_enable_timer_wakeup(sec * 1000000ULL);
    } else {
        sh.io()->writeLine("Halting into deep sleep (reset button to wake)...");
    }
    vTaskDelay(pdMS_TO_TICKS(250));
    esp_deep_sleep_start();
    return 0;
}

static int cmd_exit(Shell& sh, int, char*[]) {
    sh.requestExit();
    return 0;
}

// ---------------- Networking Commands ----------------

static int cmd_ifconfig(Shell& sh, int, char*[]) {
    String s = vfs.readFileString("/proc/net");
    printNormalizedNewlines(sh.io(), s);
    char fp[65];
    kernel.getHostFingerprintHex(fp);
    sh.io()->printf("Host Fingerprint: %s\r\n", fp);
    return 0;
}

static int cmd_wifi(Shell& sh, int argc, char* argv[]) {
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        return cmd_ifconfig(sh, 0, nullptr);
    }
    if (strcmp(argv[1], "scan") == 0) {
        sh.io()->writeLine("Scanning Wi-Fi networks...");
        int n = WiFi.scanNetworks();
        if (n <= 0) {
            sh.io()->writeLine("No networks found.");
            return 0;
        }
        sh.io()->writeLine("RSSI  CH  ENC   SSID");
        for (int i = 0; i < n; i++) {
            const char* enc = (WiFi.encryptionType(i) == WIFI_AUTH_OPEN) ? "OPEN" : "WPA*";
            sh.io()->printf("%4d  %2d  %-4s  %s\r\n",
                            WiFi.RSSI(i), WiFi.channel(i), enc, WiFi.SSID(i).c_str());
        }
        WiFi.scanDelete();
        return 0;
    }
    if (strcmp(argv[1], "connect") == 0) {
        if (argc < 3) { sh.io()->writeLine("usage: wifi connect <ssid> [password] [--save]"); return 1; }
        const char* ssid = argv[2];
        const char* pass = (argc >= 4 && strcmp(argv[3], "--save") != 0) ? argv[3] : "";
        bool save = false;
        for (int i = 3; i < argc; i++) if (strcmp(argv[i], "--save") == 0) save = true;

        sh.io()->printf("Connecting to '%s'...\r\n", ssid);
        if (kernel.connectWifi(ssid, pass, 12000)) {
            sh.io()->printf("Connected! IP: %s\r\n", WiFi.localIP().toString().c_str());
            if (save) {
                kernel.saveWifiConfig(ssid, pass, false);
                sh.io()->writeLine("Saved to /etc/wifi.conf");
            }
            return 0;
        }
        sh.io()->writeLine("wifi: connection failed");
        return 1;
    }
    if (strcmp(argv[1], "ap") == 0) {
        const char* ssid = (argc >= 3) ? argv[2] : "EspixOS-AP";
        const char* pass = (argc >= 4 && strcmp(argv[3], "--save") != 0) ? argv[3] : "espix1234";
        bool save = false;
        for (int i = 3; i < argc; i++) if (strcmp(argv[i], "--save") == 0) save = true;
        if (kernel.startSoftAP(ssid, pass)) {
            sh.io()->printf("SoftAP '%s' started. IP: %s\r\n", ssid, WiFi.softAPIP().toString().c_str());
            if (save) {
                kernel.saveWifiConfig(ssid, pass, true);
                sh.io()->writeLine("Saved to /etc/wifi.conf");
            }
            return 0;
        }
        return 1;
    }
    if (strcmp(argv[1], "disconnect") == 0) {
        WiFi.disconnect(true);
        sh.io()->writeLine("Wi-Fi disconnected.");
        return 0;
    }
    sh.io()->writeLine("usage: wifi [status|scan|connect <ssid> [pass] [--save]|ap [ssid] [pass] [--save]|disconnect]");
    return 1;
}

struct PingCtx {
    SessionIO* io;
    SemaphoreHandle_t done;
    int rxCount;
};

static void onPingSuccess(esp_ping_handle_t hdl, void* args) {
    PingCtx* ctx = (PingCtx*)args;
    uint16_t seqno; uint32_t elapsed, recvLen; uint8_t ttl; ip_addr_t target;
    esp_ping_get_profile(hdl, ESP_PING_PROF_SEQNO, &seqno, sizeof(seqno));
    esp_ping_get_profile(hdl, ESP_PING_PROF_TTL, &ttl, sizeof(ttl));
    esp_ping_get_profile(hdl, ESP_PING_PROF_IPADDR, &target, sizeof(target));
    esp_ping_get_profile(hdl, ESP_PING_PROF_SIZE, &recvLen, sizeof(recvLen));
    esp_ping_get_profile(hdl, ESP_PING_PROF_TIMEGAP, &elapsed, sizeof(elapsed));
    ctx->rxCount++;
    ctx->io->printf("%lu bytes from %s: icmp_seq=%u ttl=%u time=%lu ms\r\n",
                    (unsigned long)recvLen, ipaddr_ntoa(&target), seqno, ttl, (unsigned long)elapsed);
}

static void onPingTimeout(esp_ping_handle_t hdl, void* args) {
    PingCtx* ctx = (PingCtx*)args;
    uint16_t seqno;
    esp_ping_get_profile(hdl, ESP_PING_PROF_SEQNO, &seqno, sizeof(seqno));
    ctx->io->printf("Request timeout for icmp_seq=%u\r\n", seqno);
}

static void onPingEnd(esp_ping_handle_t hdl, void* args) {
    PingCtx* ctx = (PingCtx*)args;
    uint32_t tx = 0, rx = 0, totalTime = 0;
    esp_ping_get_profile(hdl, ESP_PING_PROF_REQUEST, &tx, sizeof(tx));
    esp_ping_get_profile(hdl, ESP_PING_PROF_REPLY, &rx, sizeof(rx));
    esp_ping_get_profile(hdl, ESP_PING_PROF_DURATION, &totalTime, sizeof(totalTime));
    ctx->io->printf("--- %lu transmitted, %lu received, time %lu ms ---\r\n",
                    (unsigned long)tx, (unsigned long)rx, (unsigned long)totalTime);
    xSemaphoreGive(ctx->done);
}

static int cmd_ping(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) { sh.io()->writeLine("usage: ping <host> [count]"); return 1; }
    int count = (argc > 2) ? atoi(argv[2]) : 4;
    if (count < 1) count = 1;
    if (count > 20) count = 20;

    IPAddress ip;
    if (!WiFi.hostByName(argv[1], ip)) {
        sh.io()->printf("ping: cannot resolve '%s'\r\n", argv[1]);
        return 1;
    }

    ip_addr_t target;
    IP_ADDR4(&target, ip[0], ip[1], ip[2], ip[3]);

    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.target_addr = target;
    cfg.count = count;
    cfg.interval_ms = 1000;
    cfg.timeout_ms = 1500;

    PingCtx ctx{sh.io(), xSemaphoreCreateBinary(), 0};
    esp_ping_callbacks_t cbs{};
    cbs.on_ping_success = onPingSuccess;
    cbs.on_ping_timeout = onPingTimeout;
    cbs.on_ping_end = onPingEnd;
    cbs.cb_args = &ctx;

    esp_ping_handle_t hdl = nullptr;
    if (esp_ping_new_session(&cfg, &cbs, &hdl) != ESP_OK) {
        vSemaphoreDelete(ctx.done);
        sh.io()->writeLine("ping: failed to start session");
        return 1;
    }
    sh.io()->printf("PING %s (%s): %d packets\r\n", argv[1], ip.toString().c_str(), count);
    esp_ping_start(hdl);
    xSemaphoreTake(ctx.done, pdMS_TO_TICKS((count + 2) * 2000));
    esp_ping_stop(hdl);
    esp_ping_delete_session(hdl);
    vSemaphoreDelete(ctx.done);
    return ctx.rxCount > 0 ? 0 : 1;
}

static int cmd_curl(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) { sh.io()->writeLine("usage: curl <http(s)://url> [-o file]"); return 1; }
    const char* url = argv[1];
    const char* outFile = nullptr;
    for (int i = 2; i < argc - 1; i++) {
        if (strcmp(argv[i], "-o") == 0) outFile = argv[i + 1];
    }

    if (outFile) {
        char path[SHELL_MAX_PATH];
        VFS::normalizePath(sh.cwd(), outFile, path, sizeof(path));
        if (epkgDownloadToFile(url, path, sh.io())) {
            size_t sz = 0;
            vfs.stat(path, &sz);
            sh.io()->printf("Saved %u bytes to %s\r\n", (unsigned)sz, path);
            return 0;
        }
        return 1;
    }

    HTTPClient http;
    http.setTimeout(8000);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    WiFiClientSecure* sec = nullptr;
    bool ok = false;
    if (strncmp(url, "https://", 8) == 0) {
        sec = new WiFiClientSecure();
        if (sec) { sec->setInsecure(); ok = http.begin(*sec, url); }
    } else {
        ok = http.begin(url);
    }
    if (!ok) {
        if (sec) delete sec;
        sh.io()->writeLine("curl: invalid URL");
        return 1;
    }
    int code = http.GET();
    if (code <= 0) {
        sh.io()->printf("curl: request failed (%s)\r\n", http.errorToString(code).c_str());
        http.end();
        if (sec) delete sec;
        return 1;
    }
    String body = http.getString();
    http.end();
    if (sec) delete sec;

    printNormalizedNewlines(sh.io(), body);
    if (!body.endsWith("\n")) sh.io()->writeStr("\r\n");
    return (code >= 200 && code < 400) ? 0 : 1;
}

static int cmd_nslookup(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) { sh.io()->writeLine("usage: nslookup <domain>"); return 1; }
    IPAddress ip;
    if (WiFi.hostByName(argv[1], ip)) {
        sh.io()->printf("Name:    %s\r\nAddress: %s\r\n", argv[1], ip.toString().c_str());
        return 0;
    }
    sh.io()->printf("nslookup: can't resolve '%s'\r\n", argv[1]);
    return 1;
}

// ---------------- Hardware (ESP32) Commands ----------------

static int cmd_gpio(Shell& sh, int argc, char* argv[]) {
    if (argc < 3) {
        sh.io()->writeLine("usage: gpio read <pin> | write <pin> <0|1> | mode <pin> <in|out|pullup> | adc <pin> | adc_mv <pin>");
        return 1;
    }
    int pin = atoi(argv[2]);
    if (!hw::isSafePin(pin)) {
        sh.io()->printf("gpio: invalid or flash-reserved pin %d\r\n", pin);
        return 1;
    }
    if (strcmp(argv[1], "read") == 0) {
        sh.io()->printf("%d\r\n", digitalRead(pin));
        return 0;
    }
    if (strcmp(argv[1], "write") == 0 && argc >= 4) {
        if (!hw::isSafeOutputPin(pin)) { sh.io()->writeLine("gpio: pins 34-39 are input-only"); return 1; }
        int val = atoi(argv[3]) ? HIGH : LOW;
        pinMode(pin, OUTPUT);
        digitalWrite(pin, val);
        sh.io()->printf("GPIO%d = %d\r\n", pin, val);
        return 0;
    }
    if (strcmp(argv[1], "mode") == 0 && argc >= 4) {
        if (strcmp(argv[3], "out") == 0 && pin <= 33) pinMode(pin, OUTPUT);
        else if (strcmp(argv[3], "pullup") == 0) pinMode(pin, INPUT_PULLUP);
        else pinMode(pin, INPUT);
        sh.io()->printf("GPIO%d mode -> %s\r\n", pin, argv[3]);
        return 0;
    }
    if (strcmp(argv[1], "adc") == 0) {
        sh.io()->printf("%d\r\n", analogRead(pin));
        return 0;
    }
    if (strcmp(argv[1], "adc_mv") == 0) {
        sh.io()->printf("%d mV\r\n", hw::adcReadMv(pin));
        return 0;
    }
    sh.io()->writeLine("gpio: unknown subcommand");
    return 1;
}

static int cmd_pwm(Shell& sh, int argc, char* argv[]) {
    if (argc < 3) {
        sh.io()->writeLine("usage: pwm <pin> <duty 0..255> [freq_hz] | pwm stop <pin>");
        return 1;
    }
    if (strcmp(argv[1], "stop") == 0) {
        int pin = atoi(argv[2]);
        if (hw::pwmStop(pin)) { sh.io()->printf("PWM stopped on GPIO%d\r\n", pin); return 0; }
        sh.io()->printf("pwm: GPIO%d not active\r\n", pin);
        return 1;
    }
    int pin = atoi(argv[1]);
    int duty = atoi(argv[2]);
    uint32_t freq = (argc >= 4) ? (uint32_t)atol(argv[3]) : 5000;
    if (duty < 0) duty = 0; if (duty > 255) duty = 255;
    if (hw::pwmSet(pin, (uint8_t)duty, freq)) {
        sh.io()->printf("PWM GPIO%d: duty=%d/255 freq=%luHz\r\n", pin, duty, (unsigned long)freq);
        return 0;
    }
    sh.io()->writeLine("pwm: failed (check pin/channels)");
    return 1;
}

static int cmd_tone(Shell& sh, int argc, char* argv[]) {
    if (argc < 3) { sh.io()->writeLine("usage: tone <pin> <freq_hz> [duration_ms]"); return 1; }
    int pin = atoi(argv[1]);
    uint32_t freq = (uint32_t)atol(argv[2]);
    uint32_t ms = (argc >= 4) ? (uint32_t)atol(argv[3]) : 200;
    return hw::tonePlay(pin, freq, ms) ? 0 : 1;
}

static int cmd_i2c(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) {
        sh.io()->writeLine("usage: i2c init [sda] [scl] | scan | read <hex_addr> <hex_reg> [len] | write <hex_addr> <hex_reg> <hex_val>");
        return 1;
    }
    if (strcmp(argv[1], "init") == 0) {
        int sda = (argc > 2) ? atoi(argv[2]) : 21;
        int scl = (argc > 3) ? atoi(argv[3]) : 22;
        if (hw::i2cInit(sda, scl)) { sh.io()->printf("I2C initialized (SDA=%d, SCL=%d)\r\n", sda, scl); return 0; }
        sh.io()->writeLine("i2c: init failed");
        return 1;
    }
    if (strcmp(argv[1], "scan") == 0) {
        if (!hw::i2cIsReady()) hw::i2cInit(21, 22);
        int found = 0;
        for (uint8_t addr = 1; addr < 127; addr++) {
            Wire.beginTransmission(addr);
            if (Wire.endTransmission() == 0) {
                sh.io()->printf("  Found I2C device at 0x%02X\r\n", addr);
                found++;
            }
        }
        if (found == 0) sh.io()->writeLine("No I2C devices found.");
        return 0;
    }
    if (strcmp(argv[1], "read") == 0 && argc >= 4) {
        uint8_t addr = (uint8_t)strtol(argv[2], nullptr, 0);
        uint8_t reg  = (uint8_t)strtol(argv[3], nullptr, 0);
        size_t len   = (argc >= 5) ? (size_t)atoi(argv[4]) : 1;
        if (len < 1) len = 1; if (len > 32) len = 32;
        uint8_t buf[32];
        int r = hw::i2cReadReg(addr, reg, buf, len);
        if (r <= 0) { sh.io()->writeLine("i2c: read failed (NACK)"); return 1; }
        for (int i = 0; i < r; i++) sh.io()->printf("0x%02X ", buf[i]);
        sh.io()->writeStr("\r\n");
        return 0;
    }
    if (strcmp(argv[1], "write") == 0 && argc >= 5) {
        uint8_t addr = (uint8_t)strtol(argv[2], nullptr, 0);
        uint8_t reg  = (uint8_t)strtol(argv[3], nullptr, 0);
        uint8_t val  = (uint8_t)strtol(argv[4], nullptr, 0);
        if (hw::i2cWriteReg(addr, reg, &val, 1)) {
            sh.io()->printf("I2C 0x%02X[0x%02X] <- 0x%02X\r\n", addr, reg, val);
            return 0;
        }
        sh.io()->writeLine("i2c: write failed");
        return 1;
    }
    sh.io()->writeLine("i2c: invalid arguments");
    return 1;
}

static int cmd_irq(Shell& sh, int argc, char* argv[]) {
    if (argc < 3) {
        sh.io()->writeLine("usage: irq attach <pin> <rising|falling|change> | detach <pin> | count <pin> | reset <pin>");
        return 1;
    }
    int pin = atoi(argv[2]);
    if (strcmp(argv[1], "attach") == 0) {
        int m = 1;
        if (argc >= 4) {
            if (strcmp(argv[3], "falling") == 0) m = 2;
            else if (strcmp(argv[3], "change") == 0) m = 3;
        }
        if (hw::irqAttach(pin, m)) { sh.io()->printf("IRAM IRQ attached on GPIO%d\r\n", pin); return 0; }
        sh.io()->writeLine("irq: attach failed");
        return 1;
    }
    if (strcmp(argv[1], "detach") == 0) { return hw::irqDetach(pin) ? 0 : 1; }
    if (strcmp(argv[1], "count") == 0)  { sh.io()->printf("%lu\r\n", (unsigned long)hw::irqCount(pin)); return 0; }
    if (strcmp(argv[1], "reset") == 0)  { hw::irqReset(pin); return 0; }
    return 1;
}

static int cmd_jobs(Shell& sh, int, char*[]) {
    BgJobInfo list[MAX_BG_JOBS];
    int n = jobManager.list(list);
    if (n == 0) { sh.io()->writeLine("No active background jobs."); return 0; }
    sh.io()->writeLine("JOB  UPTIME  STKFREE  COMMAND");
    for (int i = 0; i < n; i++) {
        uint32_t sec = ((uint32_t)kernel.uptimeMs() - list[i].startMs) / 1000;
        sh.io()->printf("[%d]  %5lus  %6luB  %s\r\n",
                        list[i].id, (unsigned long)sec, (unsigned long)list[i].stackFree, list[i].cmd);
    }
    return 0;
}

static int cmd_kill(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) { sh.io()->writeLine("usage: kill <job_id>"); return 1; }
    int id = atoi(argv[1]);
    if (jobManager.kill(id)) {
        sh.io()->printf("Sent termination signal to job [%d]\r\n", id);
        return 0;
    }
    sh.io()->printf("kill: job [%d] not found\r\n", id);
    return 1;
}

static int cmd_dash(Shell& sh, int, char*[]) {
    return runTuiDashboard(sh);
}

static int cmd_vnc(Shell& sh, int argc, char* argv[]) {
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        sh.io()->printf("VNC Desktop (RFB 3.3, 400x240 16-col): %s on TCP :%u | Client: %s\r\n",
                        vncServer.isRunning() ? "RUNNING" : "STOPPED",
                        vncServer.port(),
                        vncServer.hasClient() ? "CONNECTED (48KB FB)" : "none (0B FB)");
        return 0;
    }
    if (strcmp(argv[1], "start") == 0) {
        uint16_t p = (argc >= 3) ? (uint16_t)atoi(argv[2]) : VNC_DEFAULT_PORT;
        if (vncServer.start(p)) {
            sh.io()->printf("VNC server started on TCP :%u\r\n", p);
            return 0;
        }
        sh.io()->writeLine("vnc: failed to start");
        return 1;
    }
    if (strcmp(argv[1], "stop") == 0) {
        vncServer.stop();
        sh.io()->writeLine("VNC server stopped.");
        return 0;
    }
    sh.io()->writeLine("usage: vnc [status|start [port]|stop]");
    return 1;
}

static int cmd_cron(Shell& sh, int argc, char* argv[]) {
    if (argc < 2 || strcmp(argv[1], "list") == 0) {
        sh.io()->printf("Cron scheduler: %s (%d/%d jobs)\r\n",
                        cronSched.isEnabled() ? "ON" : "OFF",
                        cronSched.count(), MAX_CRON_JOBS);
        const CronEntry* e = cronSched.entries();
        int idx = 0;
        for (int i = 0; i < MAX_CRON_JOBS; i++) {
            if (e[i].used) {
                sh.io()->printf("  [%d] every %lus: %s\r\n", ++idx, (unsigned long)e[i].intervalSec, e[i].cmd);
            }
        }
        return 0;
    }
    if (strcmp(argv[1], "add") == 0 && argc >= 4) {
        uint32_t sec = (uint32_t)atol(argv[2]);
        String cmd;
        for (int i = 3; i < argc; i++) { if (i > 3) cmd += " "; cmd += argv[i]; }
        if (cronSched.add(sec, cmd.c_str())) {
            sh.io()->printf("cron: added (every %lus): %s\r\n", (unsigned long)sec, cmd.c_str());
            return 0;
        }
        sh.io()->writeLine("cron: add failed (full or invalid interval)");
        return 1;
    }
    if (strcmp(argv[1], "del") == 0 && argc >= 3) {
        if (cronSched.remove(atoi(argv[2]))) { sh.io()->writeLine("cron: removed"); return 0; }
        sh.io()->writeLine("cron: invalid job index");
        return 1;
    }
    if (strcmp(argv[1], "reload") == 0) { cronSched.reload(); sh.io()->writeLine("cron: reloaded /etc/crontab"); return 0; }
    if (strcmp(argv[1], "on") == 0)  { cronSched.setEnabled(true);  sh.io()->writeLine("cron: ON");  return 0; }
    if (strcmp(argv[1], "off") == 0) { cronSched.setEnabled(false); sh.io()->writeLine("cron: OFF"); return 0; }
    sh.io()->writeLine("usage: cron [list|add <sec> <cmd...>|del <idx>|reload|on|off]");
    return 1;
}

static int cmd_useradd(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) { sh.io()->writeLine("usage: useradd <username> [password]"); return 1; }
    if (strcmp(sh.user(), "root") != 0) { sh.io()->writeLine("useradd: permission denied (root only)"); return 1; }
    const char* name = argv[1];
    char pw[64];
    if (argc >= 3) {
        strncpy(pw, argv[2], sizeof(pw) - 1); pw[sizeof(pw) - 1] = '\0';
    } else {
        if (!sh.readMaskedLine("Password for new user: ", pw, sizeof(pw))) return 1;
    }
    if (strlen(pw) < 3) { sh.io()->writeLine("useradd: password too short (min 3)"); return 1; }
    if (kernel.setUserPassword(name, pw)) {
        sh.io()->printf("useradd: created user '%s' (home /home/%s)\r\n", name, name);
        return 0;
    }
    sh.io()->writeLine("useradd: failed");
    return 1;
}

static int cmd_userdel(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) { sh.io()->writeLine("usage: userdel <username>"); return 1; }
    if (strcmp(sh.user(), "root") != 0) { sh.io()->writeLine("userdel: permission denied (root only)"); return 1; }
    if (kernel.deleteUser(argv[1])) {
        sh.io()->printf("userdel: deleted user '%s'\r\n", argv[1]);
        return 0;
    }
    sh.io()->printf("userdel: cannot delete '%s'\r\n", argv[1]);
    return 1;
}

static int cmd_su(Shell& sh, int argc, char* argv[]) {
    const char* target = (argc >= 2) ? argv[1] : "root";
    UserRecord rec;
    if (!kernel.findUser(target, rec)) {
        sh.io()->printf("su: user '%s' does not exist\r\n", target);
        return 1;
    }
    if (strcmp(sh.user(), "root") != 0) {
        char pw[64];
        if (!sh.readMaskedLine("Password: ", pw, sizeof(pw))) return 1;
        if (!kernel.verifyPassword(target, pw)) {
            sh.io()->writeLine("su: authentication failure");
            return 1;
        }
    }
    sh.setUser(rec.username, rec.home);
    return 0;
}

static int cmd_watch(Shell& sh, int argc, char* argv[]) {
    if (argc < 3) { sh.io()->writeLine("usage: watch <sec> <cmd...>"); return 1; }
    float sec = atof(argv[1]);
    if (sec < 0.2f) sec = 0.2f;
    uint32_t ms = (uint32_t)(sec * 1000.0f);
    String cmd;
    for (int i = 2; i < argc; i++) { if (i > 2) cmd += " "; cmd += argv[i]; }

    while (sh.rawIo()->isConnected()) {
        sh.io()->writeStr("\x1b[2J\x1b[H");
        sh.io()->printf("\x1b[1;36mEvery %.1fs: %s\x1b[0m  (q / Ctrl+C to stop)\r\n\r\n", sec, cmd.c_str());
        sh.execLine(cmd.c_str());
        uint32_t waited = 0;
        while (waited < ms) {
            uint32_t step = (ms - waited > 50) ? 50 : (ms - waited);
            int c = sh.rawIo()->readByte(step);
            if (c == 'q' || c == 'Q' || c == 0x03 || c == -2) return 0;
            waited += step;
        }
    }
    return 0;
}

static int cmd_scope(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) { sh.io()->writeLine("usage: scope <pin> [adc|dig]"); return 1; }
    if (!sh.rawIo()->isInteractive()) { sh.io()->writeLine("scope: requires interactive terminal"); return 1; }
    int pin = atoi(argv[1]);
    if (!hw::isSafePin(pin)) { sh.io()->writeLine("scope: invalid pin"); return 1; }
    bool digitalMode = (argc >= 3 && strcmp(argv[2], "dig") == 0);

    static constexpr int W = 60;
    static constexpr int H = 12;
    int samples[W];
    sh.io()->writeStr("\x1b[2J");

    while (sh.rawIo()->isConnected()) {
        int vmin = 99999, vmax = 0, sum = 0;
        for (int i = 0; i < W; i++) {
            int v = digitalMode ? (digitalRead(pin) ? 3300 : 0) : hw::adcReadMv(pin);
            samples[i] = v;
            if (v < vmin) vmin = v;
            if (v > vmax) vmax = v;
            sum += v;
            delayMicroseconds(digitalMode ? 200 : 400);
        }
        sh.io()->writeStr("\x1b[?25l\x1b[H");
        sh.io()->printf("\x1b[1;36mEspixOS Scope\x1b[0m GPIO%d (%s)  min:%4dmV  avg:%4dmV  max:%4dmV  (q:quit)\r\n",
                        pin, digitalMode ? "DIG" : "ADC", vmin, sum / W, vmax);
        for (int r = H - 1; r >= 0; r--) {
            int mvLbl = (r * 3300) / (H - 1);
            sh.io()->printf("\x1b[90m%4d|\x1b[0m\x1b[1;32m", mvLbl);
            for (int c = 0; c < W; c++) {
                int y = (samples[c] * (H - 1)) / 3300;
                if (y < 0) y = 0; if (y >= H) y = H - 1;
                char ch = (y == r) ? (digitalMode ? '_' : '*') : ' ';
                sh.io()->writeBytes((const uint8_t*)&ch, 1);
            }
            sh.io()->writeStr("\x1b[0m\x1b[K\r\n");
        }
        sh.io()->writeStr("    \x1b[90m+------------------------------------------------------------\x1b[0m\x1b[K");

        for (int i = 0; i < 4; i++) {
            int k = sh.rawIo()->readByte(40);
            if (k == 'q' || k == 'Q' || k == 0x03 || k == -2) {
                sh.io()->writeStr("\x1b[?25h\r\n");
                return 0;
            }
        }
    }
    sh.io()->writeStr("\x1b[?25h\r\n");
    return 0;
}

static int cmd_wol(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) { sh.io()->writeLine("usage: wol <AA:BB:CC:DD:EE:FF>"); return 1; }
    unsigned int m[6];
    if (sscanf(argv[1], "%x:%x:%x:%x:%x:%x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6) {
        sh.io()->writeLine("wol: invalid MAC format (expected AA:BB:CC:DD:EE:FF)");
        return 1;
    }
    uint8_t pkt[102];
    memset(pkt, 0xFF, 6);
    for (int i = 0; i < 16; i++) {
        for (int j = 0; j < 6; j++) pkt[6 + i * 6 + j] = (uint8_t)(m[j] & 0xFF);
    }
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) { sh.io()->writeLine("wol: socket failed"); return 1; }
    int bcast = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));
    struct sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(9);
    dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    int r = sendto(fd, pkt, sizeof(pkt), 0, (struct sockaddr*)&dst, sizeof(dst));
    close(fd);
    if (r == (int)sizeof(pkt)) {
        sh.io()->printf("Wake-on-LAN magic packet sent to %s\r\n", argv[1]);
        return 0;
    }
    sh.io()->writeLine("wol: broadcast failed");
    return 1;
}

static int cmd_nc(Shell& sh, int argc, char* argv[]) {
    if (argc < 3) { sh.io()->writeLine("usage: nc <host> <port>"); return 1; }
    IPAddress ip;
    if (!WiFi.hostByName(argv[1], ip)) {
        sh.io()->printf("nc: cannot resolve '%s'\r\n", argv[1]);
        return 1;
    }
    int port = atoi(argv[2]);
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) { sh.io()->writeLine("nc: socket failed"); return 1; }

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = (uint32_t)ip;
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(fd);
        sh.io()->printf("nc: connect to %s:%d failed\r\n", ip.toString().c_str(), port);
        return 1;
    }
    sh.io()->printf("Connected to %s:%d (Ctrl+C to close)\r\n", ip.toString().c_str(), port);

    uint8_t rx[256];
    while (sh.rawIo()->isConnected()) {
        struct timeval tv{0, 20000};
        fd_set rfds; FD_ZERO(&rfds); FD_SET(fd, &rfds);
        if (select(fd + 1, &rfds, nullptr, nullptr, &tv) > 0) {
            int n = recv(fd, rx, sizeof(rx), 0);
            if (n <= 0) break;
            sh.io()->writeBytes(rx, (size_t)n);
        }
        int c = sh.rawIo()->readByte(0);
        if (c == 0x03 || c == -2) break;
        if (c >= 0) {
            uint8_t b = (uint8_t)c;
            if (b == '\r') { send(fd, "\r\n", 2, 0); sh.io()->writeStr("\r\n"); }
            else { send(fd, &b, 1, 0); sh.io()->writeBytes(&b, 1); }
        }
    }
    close(fd);
    sh.io()->writeLine("\r\nnc: closed");
    return 0;
}

static int cmd_i2cscan(Shell& sh, int argc, char* argv[]) {
    int sda = (argc > 1) ? atoi(argv[1]) : 21;
    int scl = (argc > 2) ? atoi(argv[2]) : 22;
    Wire.begin(sda, scl);
    sh.io()->printf("Scanning I2C (SDA=%d, SCL=%d)...\r\n", sda, scl);
    int found = 0;
    for (uint8_t addr = 1; addr < 127; addr++) {
        Wire.beginTransmission(addr);
        if (Wire.endTransmission() == 0) {
            sh.io()->printf("  Found device at 0x%02X\r\n", addr);
            found++;
        }
    }
    if (found == 0) sh.io()->writeLine("No I2C devices found.");
    return 0;
}

static int cmd_sysinfo(Shell& sh, int, char*[]) {
    printNormalizedNewlines(sh.io(), vfs.readFileString("/proc/cpuinfo"));
    sh.io()->writeStr("\r\n");
    printNormalizedNewlines(sh.io(), vfs.readFileString("/proc/meminfo"));
    return 0;
}

static int cmd_vi(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) { sh.io()->writeLine("usage: vi <file>"); return 1; }
    char path[SHELL_MAX_PATH];
    VFS::normalizePath(sh.cwd(), argv[1], path, sizeof(path));
    return runViEditor(sh, path);
}

static int cmd_ecc(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) { sh.io()->writeLine("usage: ecc <source.c> [-o <out_bin>]"); return 1; }
    char srcPath[SHELL_MAX_PATH];
    VFS::normalizePath(sh.cwd(), argv[1], srcPath, sizeof(srcPath));

    char outPath[SHELL_MAX_PATH];
    if (argc >= 4 && strcmp(argv[2], "-o") == 0) {
        VFS::normalizePath(sh.cwd(), argv[3], outPath, sizeof(outPath));
    } else {
        // Default output: /bin/<stem>
        const char* base = strrchr(srcPath, '/');
        base = base ? (base + 1) : srcPath;
        char stem[40];
        strncpy(stem, base, sizeof(stem) - 1);
        stem[sizeof(stem) - 1] = '\0';
        char* dot = strrchr(stem, '.');
        if (dot) *dot = '\0';
        snprintf(outPath, sizeof(outPath), "/bin/%s", stem);
    }
    return eccCompileFile(sh, srcPath, outPath);
}

static int cmd_run(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) { sh.io()->writeLine("usage: run <file.epx | file.c>"); return 1; }
    char path[SHELL_MAX_PATH];
    VFS::normalizePath(sh.cwd(), argv[1], path, sizeof(path));
    if (eccIsBinary(path)) {
        return eccRunFile(sh, path);
    }
    // Compile .c on the fly to /tmp/_run.epx and execute!
    int rc = eccCompileFile(sh, path, "/tmp/_run.epx");
    if (rc != 0) return rc;
    rc = eccRunFile(sh, "/tmp/_run.epx");
    vfs.remove("/tmp/_run.epx", false);
    return rc;
}

static int cmd_help(Shell& sh, int, char*[]);

// ---------------- Command Registry ----------------

static const CommandSpec kCommands[] = {
    {"cat",      "Print file contents",             cmd_cat},
    {"cd",       "Change directory",                cmd_cd},
    {"clear",    "Clear terminal screen",           cmd_clear},
    {"cp",       "Copy file",                       cmd_cp},
    {"cron",     "Periodic task scheduler",         cmd_cron},
    {"curl",     "HTTP/HTTPS GET request",          cmd_curl},
    {"dash",     "Full-screen ANSI TUI dashboard",  cmd_dash},
    {"date",     "Show system date/time",           cmd_date},
    {"df",       "Show filesystem disk usage",      cmd_df},
    {"dmesg",    "Show kernel log ring buffer",     cmd_dmesg},
    {"ecc",      "Mini-C bytecode compiler",        cmd_ecc},
    {"echo",     "Print text to stdout",            cmd_echo},
    {"edit",     "Simple line text editor",         cmd_edit},
    {"env",      "Show environment variables",      cmd_env},
    {"epkg",     "Lightweight package manager",     cmd_epkg},
    {"exit",     "Close shell session",             cmd_exit},
    {"export",   "Set environment variable",        cmd_export},
    {"free",     "Show RAM usage (-h)",             cmd_free},
    {"gpio",     "Read/write/ADC ESP32 GPIOs",      cmd_gpio},
    {"grep",     "Search text lines (-i -n -v)",    cmd_grep},
    {"head",     "First N lines of file/pipe",      cmd_head},
    {"help",     "List available commands",         cmd_help},
    {"hexdump",  "Hex dump of a file",              cmd_hexdump},
    {"history",  "Show command history",            cmd_history},
    {"hostname", "Get or set hostname",             cmd_hostname},
    {"i2c",      "I2C bus init/scan/read/write",    cmd_i2c},
    {"i2cscan",  "Scan I2C bus for devices",        cmd_i2cscan},
    {"id",       "Show user/group IDs",             cmd_id},
    {"ifconfig", "Show network & E-SSH status",     cmd_ifconfig},
    {"ip",       "Alias for ifconfig",              cmd_ifconfig},
    {"irq",      "Hardware IRAM interrupt manager", cmd_irq},
    {"jobs",     "List active background jobs",     cmd_jobs},
    {"kill",     "Stop a background job by ID",     cmd_kill},
    {"ls",       "List directory (-l)",             cmd_ls},
    {"mkdir",    "Create directory",                cmd_mkdir},
    {"mv",       "Move/rename file",                cmd_mv},
    {"nc",       "Mini TCP netcat client",          cmd_nc},
    {"nslookup", "DNS lookup",                      cmd_nslookup},
    {"ntp",      "Sync system clock via NTP",       cmd_ntp},
    {"passwd",   "Change user password",            cmd_passwd},
    {"ping",     "Send ICMP echo requests",         cmd_ping},
    {"poweroff", "Enter ESP32 deep sleep",          cmd_poweroff},
    {"ps",       "List running FreeRTOS tasks",     cmd_ps},
    {"pwd",      "Print working directory",         cmd_pwd},
    {"pwm",      "Hardware LEDC PWM control",       cmd_pwm},
    {"reboot",   "Reboot ESP32",                    cmd_reboot},
    {"rm",       "Remove file/dir (-r)",            cmd_rm},
    {"run",      "Run .epx binary or .c program",   cmd_run},
    {"scope",    "Live ANSI oscilloscope on pin",   cmd_scope},
    {"sh",       "Execute a shell script",          cmd_sh},
    {"sleep",    "Sleep N seconds",                 cmd_sleep},
    {"su",       "Switch active user",              cmd_su},
    {"sysinfo",  "Detailed hardware & RAM info",    cmd_sysinfo},
    {"tail",     "Last N lines of file/pipe",       cmd_tail},
    {"tone",     "Play PWM buzzer tone on pin",     cmd_tone},
    {"top",      "Live task & RAM monitor",         cmd_top},
    {"touch",    "Create empty file",               cmd_touch},
    {"tui",      "Alias for dash TUI dashboard",    cmd_dash},
    {"uname",    "System name & kernel info (-a)",  cmd_uname},
    {"unset",    "Delete environment variable",     cmd_unset},
    {"uptime",   "Show system uptime",              cmd_uptime},
    {"useradd",  "Create a new user (root only)",   cmd_useradd},
    {"userdel",  "Delete a user (root only)",       cmd_userdel},
    {"vi",       "Full-screen Gap-Buffer vi editor",cmd_vi},
    {"vnc",      "Native RFB 3.3 VNC Desktop",      cmd_vnc},
    {"watch",    "Repeat command periodically",     cmd_watch},
    {"wc",       "Count lines/words/bytes (-l)",    cmd_wc},
    {"whoami",   "Print current user",              cmd_whoami},
    {"wifi",     "Manage Wi-Fi (scan/connect/ap)",  cmd_wifi},
    {"wol",      "Send Wake-on-LAN magic packet",   cmd_wol},
};

static int cmd_help(Shell& sh, int, char*[]) {
    sh.io()->printf("\x1b[1;36m%s %s Built-in Commands (%u):\x1b[0m\r\n",
                    ESPIX_NAME, ESPIX_VERSION, (unsigned)getCommandCount());
    for (size_t i = 0; i < getCommandCount(); i++) {
        sh.io()->printf("  \x1b[1;32m%-10s\x1b[0m %s\r\n", kCommands[i].name, kCommands[i].help);
    }
    sh.io()->writeLine("\r\nSupports pipes (|), redirects (> >>), chaining (; && ||), $VAR, Tab, /proc/*, /dev/*");
    return 0;
}

size_t getCommandCount() {
    return sizeof(kCommands) / sizeof(kCommands[0]);
}

const CommandSpec& getCommandAt(size_t idx) {
    return kCommands[idx];
}

int dispatchCommand(Shell& sh, int argc, char* argv[]) {
    if (argc <= 0) return 0;
    for (size_t i = 0; i < getCommandCount(); i++) {
        if (strcmp(kCommands[i].name, argv[0]) == 0) {
            return kCommands[i].fn(sh, argc, argv);
        }
    }
    // Check explicit path (e.g. ./app or /root/welcome.sh)
    if (strchr(argv[0], '/')) {
        char path[SHELL_MAX_PATH];
        VFS::normalizePath(sh.cwd(), argv[0], path, sizeof(path));
        if (vfs.stat(path) == VfsEntryType::FILE) {
            if (eccIsBinary(path)) return eccRunFile(sh, path);
            return sh.execScript(path);
        }
    } else {
        // Check $PATH (/bin/<cmd>) for compiled EPX1 binaries or scripts!
        char binPath[SHELL_MAX_PATH];
        snprintf(binPath, sizeof(binPath), "/bin/%s", argv[0]);
        if (vfs.stat(binPath) == VfsEntryType::FILE) {
            if (eccIsBinary(binPath)) return eccRunFile(sh, binPath);
            return sh.execScript(binPath);
        }
    }
    sh.io()->printf("sh: %s: command not found\r\n", argv[0]);
    return 127;
}
