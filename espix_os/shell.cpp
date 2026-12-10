#include "shell.h"
#include "commands.h"
#include "kernel.h"
#include "vfs.h"
#include "jobs.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>

void SessionIO::writeStr(const char* s) {
    if (!s) return;
    writeBytes((const uint8_t*)s, strlen(s));
}

void SessionIO::writeLine(const char* s) {
    if (s) writeBytes((const uint8_t*)s, strlen(s));
    writeBytes((const uint8_t*)"\r\n", 2);
}

void SessionIO::printf(const char* fmt, ...) {
    char buf[512];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n <= 0) return;
    size_t len = (size_t)n < sizeof(buf) ? (size_t)n : (sizeof(buf) - 1);
    writeBytes((const uint8_t*)buf, len);
}

Shell::Shell(SessionIO* io, const char* ttyName, const char* user)
    : io_(io), activeOut_(io) {
    memset(env_, 0, sizeof(env_));
    memset(history_, 0, sizeof(history_));
    strncpy(tty_, ttyName ? ttyName : "ttyS0", sizeof(tty_) - 1);
    tty_[sizeof(tty_) - 1] = '\0';
    strncpy(user_, user ? user : "root", sizeof(user_) - 1);
    user_[sizeof(user_) - 1] = '\0';

    if (strcmp(user_, "root") == 0) {
        strncpy(cwd_, "/root", sizeof(cwd_) - 1);
    } else {
        snprintf(cwd_, sizeof(cwd_), "/home/%s", user_);
        if (!vfs.isDir(cwd_)) strncpy(cwd_, "/", sizeof(cwd_) - 1);
    }
    cwd_[sizeof(cwd_) - 1] = '\0';

    setEnv("USER", user_);
    setEnv("HOME", cwd_);
    setEnv("PATH", "/bin");
    setEnv("TERM", "xterm-256color");
    setEnv("SHELL", "/bin/sh");
}

void Shell::setCwd(const char* absPath) {
    strncpy(cwd_, absPath, sizeof(cwd_) - 1);
    cwd_[sizeof(cwd_) - 1] = '\0';
    setEnv("PWD", cwd_);
}

void Shell::setUser(const char* u, const char* homeDir) {
    if (!u || !u[0]) return;
    strncpy(user_, u, sizeof(user_) - 1);
    user_[sizeof(user_) - 1] = '\0';
    setEnv("USER", user_);
    if (homeDir && homeDir[0]) {
        setEnv("HOME", homeDir);
        if (vfs.isDir(homeDir)) setCwd(homeDir);
    }
}

const char* Shell::getEnv(const char* key) const {
    if (!key) return nullptr;
    for (int i = 0; i < SHELL_MAX_ENV; i++) {
        if (env_[i].used && strcmp(env_[i].key, key) == 0) {
            return env_[i].val;
        }
    }
    return nullptr;
}

bool Shell::setEnv(const char* key, const char* val) {
    if (!key || !key[0]) return false;
    for (int i = 0; i < SHELL_MAX_ENV; i++) {
        if (env_[i].used && strcmp(env_[i].key, key) == 0) {
            strncpy(env_[i].val, val ? val : "", sizeof(env_[i].val) - 1);
            env_[i].val[sizeof(env_[i].val) - 1] = '\0';
            return true;
        }
    }
    for (int i = 0; i < SHELL_MAX_ENV; i++) {
        if (!env_[i].used) {
            env_[i].used = true;
            strncpy(env_[i].key, key, sizeof(env_[i].key) - 1);
            env_[i].key[sizeof(env_[i].key) - 1] = '\0';
            strncpy(env_[i].val, val ? val : "", sizeof(env_[i].val) - 1);
            env_[i].val[sizeof(env_[i].val) - 1] = '\0';
            return true;
        }
    }
    return false;
}

bool Shell::unsetEnv(const char* key) {
    if (!key) return false;
    for (int i = 0; i < SHELL_MAX_ENV; i++) {
        if (env_[i].used && strcmp(env_[i].key, key) == 0) {
            env_[i].used = false;
            return true;
        }
    }
    return false;
}

void Shell::pushHistory(const char* line) {
    if (!line || !line[0]) return;
    if (histCount_ > 0) {
        int lastIdx = (histHead_ + SHELL_HISTORY_LEN - 1) % SHELL_HISTORY_LEN;
        if (strcmp(history_[lastIdx], line) == 0) return;
    }
    strncpy(history_[histHead_], line, SHELL_MAX_LINE - 1);
    history_[histHead_][SHELL_MAX_LINE - 1] = '\0';
    histHead_ = (histHead_ + 1) % SHELL_HISTORY_LEN;
    if (histCount_ < SHELL_HISTORY_LEN) histCount_++;
}

const char* Shell::historyAt(int idx) const {
    if (idx < 0 || idx >= histCount_) return "";
    int start = (histHead_ + SHELL_HISTORY_LEN - histCount_) % SHELL_HISTORY_LEN;
    return history_[(start + idx) % SHELL_HISTORY_LEN];
}

void Shell::printPrompt() {
    const char* colorUser = (strcmp(user_, "root") == 0) ? "\x1b[1;31m" : "\x1b[1;32m";
    const char* sigil = (strcmp(user_, "root") == 0) ? "#" : "$";
    io_->printf("%s%s@%s\x1b[0m:\x1b[1;34m%s\x1b[0m%s ",
                colorUser, user_, kernel.getHostname(), cwd_, sigil);
}

void Shell::redrawLine(const char* buf, size_t len, size_t cursor, size_t& prevLen) {
    io_->writeStr("\r");
    printPrompt();
    if (len > 0) io_->writeBytes((const uint8_t*)buf, len);
    if (prevLen > len) {
        for (size_t i = 0; i < prevLen - len; i++) io_->writeStr(" ");
        for (size_t i = 0; i < prevLen - len; i++) io_->writeStr("\b");
    }
    if (cursor < len) {
        io_->printf("\x1b[%uD", (unsigned)(len - cursor));
    }
    prevLen = len;
}

void Shell::handleTabComplete(char* buf, size_t& len, size_t& cursor, size_t maxLen, size_t& prevLen) {
    // Find current word before cursor
    size_t wordStart = cursor;
    while (wordStart > 0 && buf[wordStart - 1] != ' ' && buf[wordStart - 1] != '\t') {
        wordStart--;
    }
    char prefix[64];
    size_t pLen = cursor - wordStart;
    if (pLen >= sizeof(prefix)) return;
    memcpy(prefix, buf + wordStart, pLen);
    prefix[pLen] = '\0';

    String match;
    int matches = 0;
    String matchList;

    if (wordStart == 0) {
        // Complete built-in commands + executables in /bin
        for (size_t i = 0; i < getCommandCount(); i++) {
            const char* name = getCommandAt(i).name;
            if (strncmp(name, prefix, pLen) == 0) {
                if (matches == 0) match = name;
                else {
                    size_t k = 0;
                    while (k < match.length() && name[k] && match[k] == name[k]) k++;
                    match = match.substring(0, k);
                }
                matchList += name;
                matchList += "  ";
                matches++;
            }
        }
        vfs.listDir("/bin", [&](const VfsEntry& ve) {
            if (ve.type == VfsEntryType::FILE && strncmp(ve.name, prefix, pLen) == 0) {
                if (matches == 0) match = ve.name;
                else {
                    size_t k = 0;
                    while (k < match.length() && ve.name[k] && match[k] == ve.name[k]) k++;
                    match = match.substring(0, k);
                }
                matchList += ve.name;
                matchList += "*  ";
                matches++;
            }
        });
    } else {
        // Complete path
        char dirPart[SHELL_MAX_PATH];
        char basePart[64];
        const char* slash = strrchr(prefix, '/');
        String typedDir;
        if (slash) {
            size_t dlen = (size_t)(slash - prefix);
            char rawDir[SHELL_MAX_PATH];
            if (dlen == 0) strcpy(rawDir, "/");
            else {
                memcpy(rawDir, prefix, dlen);
                rawDir[dlen] = '\0';
            }
            typedDir = String(prefix).substring(0, dlen + 1);
            VFS::normalizePath(cwd_, rawDir, dirPart, sizeof(dirPart));
            strncpy(basePart, slash + 1, sizeof(basePart) - 1);
            basePart[sizeof(basePart) - 1] = '\0';
        } else {
            strncpy(dirPart, cwd_, sizeof(dirPart) - 1);
            dirPart[sizeof(dirPart) - 1] = '\0';
            strncpy(basePart, prefix, sizeof(basePart) - 1);
            basePart[sizeof(basePart) - 1] = '\0';
        }

        size_t bLen = strlen(basePart);
        vfs.listDir(dirPart, [&](const VfsEntry& ve) {
            if (strncmp(ve.name, basePart, bLen) == 0) {
                String candidate = typedDir + ve.name + (ve.type == VfsEntryType::DIR ? "/" : "");
                if (matches == 0) match = candidate;
                else {
                    size_t k = 0;
                    while (k < match.length() && k < candidate.length() && match[k] == candidate[k]) k++;
                    match = match.substring(0, k);
                }
                matchList += ve.name;
                if (ve.type == VfsEntryType::DIR) matchList += "/";
                matchList += "  ";
                matches++;
            }
        });
    }

    if (matches == 0) return;

    if (match.length() > pLen) {
        size_t addLen = match.length() - pLen;
        bool addSpace = (matches == 1 && !match.endsWith("/"));
        if (len + addLen + (addSpace ? 1 : 0) < maxLen - 1) {
            memmove(buf + cursor + addLen + (addSpace ? 1 : 0), buf + cursor, len - cursor + 1);
            memcpy(buf + cursor, match.c_str() + pLen, addLen);
            cursor += addLen;
            len += addLen;
            if (addSpace) {
                buf[cursor++] = ' ';
                len++;
            }
            buf[len] = '\0';
            redrawLine(buf, len, cursor, prevLen);
        }
    } else if (matches > 1) {
        io_->writeStr("\r\n");
        io_->writeLine(matchList.c_str());
        prevLen = 0;
        redrawLine(buf, len, cursor, prevLen);
    }
}

bool Shell::readLineInteractive(char* out, size_t maxLen) {
    size_t len = 0;
    size_t cursor = 0;
    size_t prevLen = 0;
    int histNav = histCount_;
    out[0] = '\0';

    printPrompt();

    while (io_->isConnected()) {
        int c = io_->readByte(100);
        if (c == -1) continue;
        if (c == -2) return false;

        if (c == '\r' || c == '\n') {
            io_->writeStr("\r\n");
            out[len] = '\0';
            return true;
        }
        if (c == 0x03) { // Ctrl+C
            io_->writeStr("^C\r\n");
            out[0] = '\0';
            return true;
        }
        if (c == 0x04) { // Ctrl+D
            if (len == 0) {
                io_->writeStr("logout\r\n");
                exitRequested_ = true;
                return false;
            }
            continue;
        }
        if (c == 0x0C) { // Ctrl+L
            io_->writeStr("\x1b[2J\x1b[H");
            prevLen = 0;
            redrawLine(out, len, cursor, prevLen);
            continue;
        }
        if (c == 0x01) { // Ctrl+A
            cursor = 0;
            redrawLine(out, len, cursor, prevLen);
            continue;
        }
        if (c == 0x05) { // Ctrl+E
            cursor = len;
            redrawLine(out, len, cursor, prevLen);
            continue;
        }
        if (c == 0x15) { // Ctrl+U
            len = 0; cursor = 0; out[0] = '\0';
            redrawLine(out, len, cursor, prevLen);
            continue;
        }
        if (c == '\t') {
            handleTabComplete(out, len, cursor, maxLen, prevLen);
            continue;
        }
        if (c == 0x7F || c == 0x08) { // Backspace
            if (cursor > 0) {
                memmove(out + cursor - 1, out + cursor, len - cursor + 1);
                cursor--;
                len--;
                redrawLine(out, len, cursor, prevLen);
            }
            continue;
        }
        if (c == 0x1B) { // Escape sequence
            int c1 = io_->readByte(40);
            if (c1 == '[') {
                int c2 = io_->readByte(40);
                if (c2 == 'A') { // Up
                    if (histNav > 0) {
                        histNav--;
                        strncpy(out, historyAt(histNav), maxLen - 1);
                        out[maxLen - 1] = '\0';
                        len = cursor = strlen(out);
                        redrawLine(out, len, cursor, prevLen);
                    }
                } else if (c2 == 'B') { // Down
                    if (histNav < histCount_ - 1) {
                        histNav++;
                        strncpy(out, historyAt(histNav), maxLen - 1);
                        out[maxLen - 1] = '\0';
                        len = cursor = strlen(out);
                        redrawLine(out, len, cursor, prevLen);
                    } else {
                        histNav = histCount_;
                        len = cursor = 0;
                        out[0] = '\0';
                        redrawLine(out, len, cursor, prevLen);
                    }
                } else if (c2 == 'C') { // Right
                    if (cursor < len) {
                        cursor++;
                        io_->writeStr("\x1b[C");
                    }
                } else if (c2 == 'D') { // Left
                    if (cursor > 0) {
                        cursor--;
                        io_->writeStr("\x1b[D");
                    }
                } else if (c2 == '3') {
                    int c3 = io_->readByte(40);
                    if (c3 == '~' && cursor < len) { // Delete
                        memmove(out + cursor, out + cursor + 1, len - cursor);
                        len--;
                        redrawLine(out, len, cursor, prevLen);
                    }
                } else if (c2 == 'H') {
                    cursor = 0;
                    redrawLine(out, len, cursor, prevLen);
                } else if (c2 == 'F') {
                    cursor = len;
                    redrawLine(out, len, cursor, prevLen);
                }
            }
            continue;
        }

        if (c >= 32 && c < 127 && len < maxLen - 1) {
            if (cursor == len) {
                out[len++] = (char)c;
                out[len] = '\0';
                cursor = len;
                uint8_t b = (uint8_t)c;
                io_->writeBytes(&b, 1);
                prevLen = len;
            } else {
                memmove(out + cursor + 1, out + cursor, len - cursor + 1);
                out[cursor++] = (char)c;
                len++;
                redrawLine(out, len, cursor, prevLen);
            }
        }
    }
    return false;
}

bool Shell::readMaskedLine(const char* prompt, char* out, size_t maxLen) {
    io_->writeStr(prompt);
    size_t len = 0;
    out[0] = '\0';
    while (io_->isConnected()) {
        int c = io_->readByte(100);
        if (c == -1) continue;
        if (c == -2) return false;
        if (c == '\r' || c == '\n') {
            io_->writeStr("\r\n");
            out[len] = '\0';
            return true;
        }
        if (c == 0x03) {
            io_->writeStr("^C\r\n");
            return false;
        }
        if ((c == 0x7F || c == 0x08) && len > 0) {
            len--;
            out[len] = '\0';
            io_->writeStr("\b \b");
            continue;
        }
        if (c >= 32 && c < 127 && len < maxLen - 1) {
            out[len++] = (char)c;
            out[len] = '\0';
            io_->writeStr("*");
        }
    }
    return false;
}

void Shell::runInteractive(bool showMotd) {
    if (showMotd) {
        bool ok = false;
        String motd = vfs.readFileString("/etc/motd", &ok);
        if (ok && motd.length() > 0) {
            io_->writeStr(motd.c_str());
        }
    }

    char line[SHELL_MAX_LINE];
    while (!exitRequested_ && io_->isConnected()) {
        if (!readLineInteractive(line, sizeof(line))) break;
        // Trim leading spaces
        char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0' || *p == '#') continue;
        pushHistory(p);
        execLine(p);
    }
}

void Shell::expandVars(const char* in, char* out, size_t outLen) {
    size_t j = 0;
    bool inSingle = false;
    for (size_t i = 0; in[i] && j < outLen - 1; ) {
        if (in[i] == '\'' ) {
            inSingle = !inSingle;
            out[j++] = in[i++];
            continue;
        }
        if (!inSingle && in[i] == '$') {
            if (in[i + 1] == '?') {
                char code[12];
                snprintf(code, sizeof(code), "%d", lastExit_);
                for (size_t k = 0; code[k] && j < outLen - 1; k++) out[j++] = code[k];
                i += 2;
                continue;
            }
            if (isalpha((unsigned char)in[i + 1]) || in[i + 1] == '_') {
                char varName[24];
                size_t vn = 0;
                i++;
                while ((isalnum((unsigned char)in[i]) || in[i] == '_') && vn < sizeof(varName) - 1) {
                    varName[vn++] = in[i++];
                }
                varName[vn] = '\0';
                const char* val = getEnv(varName);
                if (val) {
                    for (size_t k = 0; val[k] && j < outLen - 1; k++) out[j++] = val[k];
                }
                continue;
            }
        }
        out[j++] = in[i++];
    }
    out[j] = '\0';
}

int Shell::tokenize(char* buf, char* argv[], int maxArgs) {
    int argc = 0;
    char* p = buf;
    while (*p && argc < maxArgs) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') break;

        char* dst = p;
        argv[argc++] = dst;
        char quote = 0;

        while (*p) {
            if (!quote && (*p == ' ' || *p == '\t')) {
                p++;
                break;
            }
            if (!quote && (*p == '"' || *p == '\'')) {
                quote = *p++;
                continue;
            }
            if (quote && *p == quote) {
                quote = 0;
                p++;
                continue;
            }
            if (*p == '\\' && quote != '\'' && p[1]) {
                p++;
                if (*p == 'n') *dst++ = '\n';
                else if (*p == 'r') *dst++ = '\r';
                else if (*p == 't') *dst++ = '\t';
                else *dst++ = *p;
                p++;
                continue;
            }
            *dst++ = *p++;
        }
        *dst = '\0';
    }
    return argc;
}

int Shell::execSingle(const char* cmdStr, const String* pipeIn, bool hasPipeIn, String* pipeOut) {
    char expanded[SHELL_MAX_LINE * 2];
    expandVars(cmdStr, expanded, sizeof(expanded));

    // Check output redirection (> or >>) outside quotes
    char* redirPos = nullptr;
    bool appendMode = false;
    char quote = 0;
    for (char* p = expanded; *p; p++) {
        if (!quote && (*p == '"' || *p == '\'')) quote = *p;
        else if (quote && *p == quote) quote = 0;
        else if (!quote && *p == '>') {
            redirPos = p;
            if (p[1] == '>') appendMode = true;
            break;
        }
    }

    char redirTarget[SHELL_MAX_PATH] = {0};
    if (redirPos) {
        *redirPos = '\0';
        char* fStart = redirPos + (appendMode ? 2 : 1);
        while (*fStart == ' ' || *fStart == '\t') fStart++;
        char* fEnd = fStart;
        while (*fEnd && *fEnd != ' ' && *fEnd != '\t' && *fEnd != '\r' && *fEnd != '\n') fEnd++;
        *fEnd = '\0';
        if (*fStart) {
            VFS::normalizePath(cwd_, fStart, redirTarget, sizeof(redirTarget));
        }
    }

    char* argv[SHELL_MAX_ARGS];
    int argc = tokenize(expanded, argv, SHELL_MAX_ARGS);
    if (argc == 0) return 0;

    // Setup stdin/stdout capture if needed
    BufferIO capIO;
    SessionIO* prevOut = activeOut_;
    bool capture = (pipeOut != nullptr) || (redirTarget[0] != '\0');
    if (capture) activeOut_ = &capIO;

    hasStdin_ = hasPipeIn;
    stdinBuf_ = (hasPipeIn && pipeIn) ? *pipeIn : "";

    int rc = dispatchCommand(*this, argc, argv);

    hasStdin_ = false;
    stdinBuf_ = "";
    activeOut_ = prevOut;

    if (redirTarget[0] != '\0') {
        if (!vfs.writeFile(redirTarget, (const uint8_t*)capIO.buffer.c_str(), capIO.buffer.length(), appendMode)) {
            io_->printf("sh: cannot write '%s'\r\n", redirTarget);
            rc = 1;
        }
    } else if (pipeOut) {
        *pipeOut = capIO.buffer;
    }

    lastExit_ = rc;
    return rc;
}

int Shell::execPipeline(const char* segment) {
    // Split on '|' outside quotes
    String parts[6];
    int count = 0;
    char quote = 0;
    String cur;
    for (const char* p = segment; *p; p++) {
        if (!quote && (*p == '"' || *p == '\'')) { quote = *p; cur += *p; }
        else if (quote && *p == quote) { quote = 0; cur += *p; }
        else if (!quote && *p == '|') {
            if (count < 5) parts[count++] = cur;
            cur = "";
        } else {
            cur += *p;
        }
    }
    if (count < 6) parts[count++] = cur;

    if (count == 1) {
        return execSingle(parts[0].c_str(), nullptr, false, nullptr);
    }

    String pipeBuf;
    int rc = 0;
    for (int i = 0; i < count; i++) {
        bool isFirst = (i == 0);
        bool isLast = (i == count - 1);
        String nextOut;
        rc = execSingle(parts[i].c_str(), isFirst ? nullptr : &pipeBuf, !isFirst, isLast ? nullptr : &nextOut);
        pipeBuf = nextOut;
    }
    return rc;
}

int Shell::execSequence(const char* line) {
    // Support ;, &&, || outside quotes
    const char* p = line;
    int rc = 0;
    int nextOp = 0; // 0=always, 1=AND, 2=OR

    while (*p && !exitRequested_) {
        String seg;
        char quote = 0;
        int opAfter = 0;
        while (*p) {
            if (!quote && (*p == '"' || *p == '\'')) {
                quote = *p;
                seg += *p++;
            } else if (quote && *p == quote) {
                quote = 0;
                seg += *p++;
            } else if (!quote && *p == ';') {
                opAfter = 0;
                p++;
                break;
            } else if (!quote && p[0] == '&' && p[1] == '&') {
                opAfter = 1;
                p += 2;
                break;
            } else if (!quote && p[0] == '|' && p[1] == '|') {
                opAfter = 2;
                p += 2;
                break;
            } else {
                seg += *p++;
            }
        }

        seg.trim();
        bool shouldRun = (nextOp == 0) || (nextOp == 1 && rc == 0) || (nextOp == 2 && rc != 0);
        if (shouldRun && seg.length() > 0 && seg[0] != '#') {
            rc = execPipeline(seg.c_str());
        }
        nextOp = opAfter;
    }
    return rc;
}

int Shell::execLine(const char* line) {
    if (!line) return 0;
    // Check for trailing '&' (not '&&') to spawn a real background FreeRTOS job!
    String s(line);
    s.trim();
    if (s.length() >= 2 && s.endsWith("&") && !s.endsWith("&&")) {
        s.remove(s.length() - 1);
        s.trim();
        if (s.length() == 0) return 0;
        int jid = jobManager.spawn(s.c_str(), cwd_, user_);
        if (jid > 0) {
            io_->printf("[%d] started: %s\r\n", jid, s.c_str());
            lastExit_ = 0;
            return 0;
        }
        io_->writeLine("sh: cannot start background job (max 4 active)");
        lastExit_ = 1;
        return 1;
    }
    return execSequence(s.c_str());
}

int Shell::execScript(const char* absPath) {
    bool ok = false;
    String content = vfs.readFileString(absPath, &ok);
    if (!ok) {
        io_->printf("sh: cannot open script '%s'\r\n", absPath);
        return 1;
    }
    int rc = 0;
    int start = 0;
    while (start < (int)content.length() && !exitRequested_) {
        int nl = content.indexOf('\n', start);
        String line = (nl < 0) ? content.substring(start) : content.substring(start, nl);
        line.trim();
        if (line.length() > 0 && line[0] != '#') {
            rc = execLine(line.c_str());
        }
        if (nl < 0) break;
        start = nl + 1;
    }
    return rc;
}
