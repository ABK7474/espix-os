#pragma once

#include "espix_config.h"
#include <stdint.h>

enum EsshMsgType : uint8_t {
    MSG_AUTH_REQ    = 0x01,
    MSG_AUTH_SALT   = 0x02,
    MSG_AUTH_RESP   = 0x03,
    MSG_AUTH_OK     = 0x04,
    MSG_AUTH_FAIL   = 0x05,
    MSG_AUTH_KEY_REQ = 0x06,

    MSG_OPEN_SHELL  = 0x10,
    MSG_EXEC        = 0x11,
    MSG_DATA        = 0x12,
    MSG_EXIT_STATUS = 0x13,
    MSG_CLOSE       = 0x14,

    MSG_SCP_PUT_HDR = 0x20,
    MSG_SCP_DATA    = 0x21,
    MSG_SCP_GET_REQ = 0x22,
    MSG_SCP_OK      = 0x23,
    MSG_SCP_ERR     = 0x24,

    MSG_PING        = 0x30,
    MSG_PONG        = 0x31
};

class EsshServer {
public:
    bool start(uint16_t port = ESSH_DEFAULT_PORT);
    bool isRunning() const { return running_; }
    uint16_t port() const { return port_; }

private:
    static void acceptTask(void* arg);
    static void clientTask(void* arg);

    int listenFd_ = -1;
    uint16_t port_ = ESSH_DEFAULT_PORT;
    bool running_ = false;
};

extern EsshServer esshServer;
