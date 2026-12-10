#pragma once

#include "espix_config.h"
#include <stdint.h>
#include <stddef.h>
#include <functional>

enum class VfsEntryType : uint8_t {
    NONE = 0,
    FILE,
    DIR,
    VIRTUAL_FILE,
    DEVICE
};

struct VfsEntry {
    char name[48];
    VfsEntryType type;
    size_t size;
};

class VFS {
public:
    bool init();

    // Normalize path relative to cwd into absolute clean path (e.g. /root/a/../b -> /root/b)
    static void normalizePath(const char* cwd, const char* input, char* out, size_t outLen);

    bool exists(const char* absPath);
    bool isDir(const char* absPath);
    VfsEntryType stat(const char* absPath, size_t* outSize = nullptr);

    // Read file (works for LittleFS, /proc/*, /dev/*)
    // Returns bytes read, or -1 on error
    int readFile(const char* absPath, uint8_t* buf, size_t maxLen);
    String readFileString(const char* absPath, bool* ok = nullptr);

    // Write file (works for LittleFS and /dev/*)
    bool writeFile(const char* absPath, const uint8_t* data, size_t len, bool append = false);

    // Directory operations
    bool mkdir(const char* absPath);
    bool remove(const char* absPath, bool recursive = false);
    bool rename(const char* oldAbs, const char* newAbs);
    bool copy(const char* srcAbs, const char* dstAbs);

    // List directory (works for /, /proc, /dev, and LittleFS dirs)
    bool listDir(const char* absPath, std::function<void(const VfsEntry&)> cb);

    // Flash stats
    size_t totalBytes() const;
    size_t usedBytes() const;

private:
    bool isProcPath(const char* p) const;
    bool isDevPath(const char* p) const;
    int readProc(const char* absPath, uint8_t* buf, size_t maxLen);
    int readDev(const char* absPath, uint8_t* buf, size_t maxLen);
    bool writeDev(const char* absPath, const uint8_t* data, size_t len);
    bool removeRecursive(const char* absPath);
};

extern VFS vfs;
