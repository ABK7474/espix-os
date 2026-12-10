#pragma once

#include <stdint.h>

static constexpr uint16_t VNC_DEFAULT_PORT = 5900;

class VncServer {
public:
    bool start(uint16_t port = VNC_DEFAULT_PORT);
    void stop();
    bool isRunning() const { return running_; }
    bool hasClient() const { return clientActive_; }
    uint16_t port() const { return port_; }

private:
    static void acceptTask(void* arg);
    static void clientTask(void* arg);

    int listenFd_ = -1;
    uint16_t port_ = VNC_DEFAULT_PORT;
    volatile bool running_ = false;
    volatile bool clientActive_ = false;
};

extern VncServer vncServer;
