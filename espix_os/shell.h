#pragma once

#include "espix_config.h"
#include <stdint.h>
#include <stddef.h>
#include <Arduino.h>

class SessionIO {
public:
    virtual ~SessionIO() {}
    virtual bool isConnected() = 0;
    virtual int readByte(uint32_t timeoutMs) = 0; // returns -1 on timeout, -2 on disconnect
    virtual size_t writeBytes(const uint8_t* data, size_t len) = 0;
    virtual bool isInteractive() const { return true; }
    virtual void flush() {}

    void writeStr(const char* s);
    void writeLine(const char* s);
    void printf(const char* fmt, ...);
};

// In-memory capture IO for pipes and redirections
class BufferIO : public SessionIO {
public:
    String buffer;
    bool isConnected() override { return true; }
    int readByte(uint32_t) override { return -2; }
    size_t writeBytes(const uint8_t* data, size_t len) override {
        buffer.concat((const char*)data, len);
        return len;
    }
    bool isInteractive() const override { return false; }
};

struct EnvVar {
    char key[24];
    char val[64];
    bool used;
};

class Shell {
public:
    Shell(SessionIO* io, const char* ttyName = "ttyS0", const char* user = "root");

    // Interactive loop (prints MOTD + prompt until exit/disconnect)
    void runInteractive(bool showMotd = true);

    // Execute a single command line (supports ; && || | > >>)
    int execLine(const char* line);

    // Execute a script file from VFS
    int execScript(const char* absPath);

    // Accessors for commands
    SessionIO* io() { return activeOut_; }
    SessionIO* rawIo() { return io_; }
    const String& stdinBuf() const { return stdinBuf_; }
    bool hasStdin() const { return hasStdin_; }

    const char* cwd() const { return cwd_; }
    void setCwd(const char* absPath);
    const char* user() const { return user_; }
    void setUser(const char* u, const char* homeDir);
    const char* tty() const { return tty_; }
    int lastExitCode() const { return lastExit_; }

    const char* getEnv(const char* key) const;
    bool setEnv(const char* key, const char* val);
    bool unsetEnv(const char* key);
    const EnvVar* envTable() const { return env_; }

    void requestExit() { exitRequested_ = true; }
    bool exitRequested() const { return exitRequested_; }

    // History access
    int historyCount() const { return histCount_; }
    const char* historyAt(int idx) const;

    // Prompt helper for interactive password/input
    bool readMaskedLine(const char* prompt, char* out, size_t maxLen);

private:
    bool readLineInteractive(char* out, size_t maxLen);
    void printPrompt();
    void redrawLine(const char* buf, size_t len, size_t cursor, size_t& prevLen);
    void pushHistory(const char* line);
    void handleTabComplete(char* buf, size_t& len, size_t& cursor, size_t maxLen, size_t& prevLen);

    int execSequence(const char* line);
    int execPipeline(const char* segment);
    int execSingle(const char* cmdStr, const String* pipeIn, bool hasPipeIn, String* pipeOut);
    void expandVars(const char* in, char* out, size_t outLen);
    int tokenize(char* buf, char* argv[], int maxArgs);

    SessionIO* io_;
    SessionIO* activeOut_;
    String stdinBuf_;
    bool hasStdin_ = false;

    char tty_[16];
    char user_[24];
    char cwd_[SHELL_MAX_PATH];
    int lastExit_ = 0;
    bool exitRequested_ = false;

    EnvVar env_[SHELL_MAX_ENV];
    char history_[SHELL_HISTORY_LEN][SHELL_MAX_LINE];
    int histCount_ = 0;
    int histHead_ = 0;
};
