#include "essh.h"
#include "kernel.h"
#include "vfs.h"
#include "shell.h"

#include <LittleFS.h>
#include <lwip/sockets.h>
#include <lwip/netdb.h>
#include <esp_random.h>
#include <mbedtls/ecp.h>
#include <mbedtls/ecdh.h>
#include <mbedtls/ecdsa.h>
#include <mbedtls/gcm.h>
#include <mbedtls/hkdf.h>
#include <mbedtls/md.h>
#include <string.h>
#include <errno.h>
#include <memory>

EsshServer esshServer;

static int espixRng(void*, unsigned char* out, size_t len) {
    esp_fill_random(out, len);
    return 0;
}

static bool sendAll(int fd, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int r = send(fd, data + sent, len - sent, 0);
        if (r <= 0) {
            if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
            }
            return false;
        }
        sent += (size_t)r;
    }
    return true;
}

static bool recvAll(int fd, uint8_t* data, size_t len, uint32_t timeoutMs) {
    size_t got = 0;
    uint32_t start = millis();
    while (got < len) {
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 100000; // 100ms chunks
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        int sel = select(fd + 1, &rfds, nullptr, nullptr, &tv);
        if (sel < 0) return false;
        if (sel == 0) {
            if (timeoutMs > 0 && (millis() - start) >= timeoutMs) return false;
            continue;
        }
        int r = recv(fd, data + got, len - got, 0);
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

static void putBe64(uint8_t* p, uint64_t v) {
    for (int i = 7; i >= 0; i--) {
        p[i] = (uint8_t)(v & 0xFF);
        v >>= 8;
    }
}

static void putBe32(uint8_t* p, uint32_t v) {
    p[0] = (v >> 24) & 0xFF;
    p[1] = (v >> 16) & 0xFF;
    p[2] = (v >> 8) & 0xFF;
    p[3] = v & 0xFF;
}

static uint32_t getBe32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void buildNonce(const uint8_t ivBase[12], uint64_t seq, uint8_t outNonce[12]) {
    memcpy(outNonce, ivBase, 12);
    uint8_t seqBe[8];
    putBe64(seqBe, seq);
    for (int i = 0; i < 8; i++) {
        outNonce[4 + i] ^= seqBe[i];
    }
}

class EsshChannel {
public:
    EsshChannel(int fd) : fd_(fd) {
        mbedtls_gcm_init(&txGcm_);
        mbedtls_gcm_init(&rxGcm_);
    }
    ~EsshChannel() {
        mbedtls_gcm_free(&txGcm_);
        mbedtls_gcm_free(&rxGcm_);
        if (fd_ >= 0) {
            shutdown(fd_, SHUT_RDWR);
            close(fd_);
            fd_ = -1;
        }
    }

    bool handshake() {
        // 1. Generate ephemeral X25519 keypair
        mbedtls_ecp_group grp;
        mbedtls_mpi d, z;
        mbedtls_ecp_point Q, Qp;
        mbedtls_ecp_group_init(&grp);
        mbedtls_mpi_init(&d);
        mbedtls_mpi_init(&z);
        mbedtls_ecp_point_init(&Q);
        mbedtls_ecp_point_init(&Qp);

        bool ok = false;
        uint8_t serverPub[32], serverNonce[16];
        uint8_t clientHello[53];
        uint8_t shared[32];
        size_t olen = 0;

        do {
            if (mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_CURVE25519) != 0) break;
            if (mbedtls_ecdh_gen_public(&grp, &d, &Q, espixRng, nullptr) != 0) break;
            if (mbedtls_ecp_point_write_binary(&grp, &Q, MBEDTLS_ECP_PF_UNCOMPRESSED, &olen, serverPub, sizeof(serverPub)) != 0 || olen != 32) break;
            esp_fill_random(serverNonce, sizeof(serverNonce));

            // 2. Send ServerHello: "ESSH1" (5) + serverPub (32) + serverNonce (16) + hostFingerprint (32) = 85B
            uint8_t serverHello[85];
            memcpy(serverHello, "ESSH1", 5);
            memcpy(serverHello + 5, serverPub, 32);
            memcpy(serverHello + 37, serverNonce, 16);
            memcpy(serverHello + 53, kernel.getHostFingerprint(), 32);
            if (!sendAll(fd_, serverHello, sizeof(serverHello))) break;

            // 3. Receive ClientHello: "ESSH1" (5) + clientPub (32) + clientNonce (16) = 53B
            if (!recvAll(fd_, clientHello, sizeof(clientHello), 10000)) break;
            if (memcmp(clientHello, "ESSH1", 5) != 0) break;

            const uint8_t* clientPub = clientHello + 5;
            const uint8_t* clientNonce = clientHello + 37;

            // 4. Compute X25519 shared secret
            if (mbedtls_ecp_point_read_binary(&grp, &Qp, clientPub, 32) != 0) break;
            if (mbedtls_ecdh_compute_shared(&grp, &z, &Qp, &d, espixRng, nullptr) != 0) break;
            if (mbedtls_mpi_write_binary_le(&z, shared, sizeof(shared)) != 0) break;

            // 5. HKDF-SHA256 key derivation
            uint8_t salt[32];
            memcpy(salt, serverNonce, 16);
            memcpy(salt + 16, clientNonce, 16);

            uint8_t info[42];
            memcpy(info, "ESSH1-KEYS", 10);
            memcpy(info + 10, kernel.getHostFingerprint(), 32);

            uint8_t okm[112];
            const mbedtls_md_info_t* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
            if (mbedtls_hkdf(md, salt, sizeof(salt), shared, sizeof(shared), info, sizeof(info), okm, sizeof(okm)) != 0) break;

            // okm: [0..31] key_c2s, [32..63] key_s2c, [64..75] iv_c2s, [76..87] iv_s2c, [88..111] auth_challenge
            if (mbedtls_gcm_setkey(&rxGcm_, MBEDTLS_CIPHER_ID_AES, okm + 0, 256) != 0) break;
            if (mbedtls_gcm_setkey(&txGcm_, MBEDTLS_CIPHER_ID_AES, okm + 32, 256) != 0) break;
            memcpy(rxIv_, okm + 64, 12);
            memcpy(txIv_, okm + 76, 12);
            memcpy(authChallenge_, okm + 88, 24);

            memset(shared, 0, sizeof(shared));
            memset(okm, 0, sizeof(okm));
            ok = true;
        } while (false);

        mbedtls_ecp_point_free(&Qp);
        mbedtls_ecp_point_free(&Q);
        mbedtls_mpi_free(&z);
        mbedtls_mpi_free(&d);
        mbedtls_ecp_group_free(&grp);
        return ok;
    }

    bool sendFrame(EsshMsgType type, const uint8_t* payload, size_t len) {
        if (!alive_ || len > ESSH_MAX_FRAME_LEN) return false;
        uint8_t hdr[3];
        hdr[0] = (uint8_t)((len >> 8) & 0xFF);
        hdr[1] = (uint8_t)(len & 0xFF);
        hdr[2] = (uint8_t)type;

        uint8_t aad[11];
        putBe64(aad, txSeq_);
        memcpy(aad + 8, hdr, 3);

        uint8_t nonce[12];
        buildNonce(txIv_, txSeq_, nonce);

        uint8_t dummy = 0;
        const uint8_t* inPtr = (len > 0 && payload) ? payload : &dummy;
        uint8_t tag[16];
        if (mbedtls_gcm_crypt_and_tag(&txGcm_, MBEDTLS_GCM_ENCRYPT, len,
                                      nonce, 12, aad, sizeof(aad),
                                      inPtr, txScratch_, 16, tag) != 0) {
            alive_ = false;
            return false;
        }
        txSeq_++;

        if (!sendAll(fd_, hdr, 3) || (len > 0 && !sendAll(fd_, txScratch_, len)) || !sendAll(fd_, tag, 16)) {
            alive_ = false;
            return false;
        }
        return true;
    }

    // Returns 1 if frame received, 0 on timeout, -1 on error/disconnect
    int recvFrame(EsshMsgType& outType, uint8_t* outBuf, size_t maxBuf, size_t& outLen, uint32_t timeoutMs) {
        if (!alive_) return -1;

        struct timeval tv;
        tv.tv_sec = timeoutMs / 1000;
        tv.tv_usec = (timeoutMs % 1000) * 1000;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd_, &rfds);
        int sel = select(fd_ + 1, &rfds, nullptr, nullptr, &tv);
        if (sel < 0) { alive_ = false; return -1; }
        if (sel == 0) return 0;

        uint8_t hdr[3];
        if (!recvAll(fd_, hdr, 3, 5000)) { alive_ = false; return -1; }
        size_t len = ((size_t)hdr[0] << 8) | hdr[1];
        outType = (EsshMsgType)hdr[2];
        if (len > maxBuf || len > ESSH_MAX_FRAME_LEN) { alive_ = false; return -1; }

        uint8_t tag[16];
        if ((len > 0 && !recvAll(fd_, rxScratch_, len, 5000)) || !recvAll(fd_, tag, 16, 5000)) {
            alive_ = false;
            return -1;
        }

        uint8_t aad[11];
        putBe64(aad, rxSeq_);
        memcpy(aad + 8, hdr, 3);

        uint8_t nonce[12];
        buildNonce(rxIv_, rxSeq_, nonce);

        if (mbedtls_gcm_auth_decrypt(&rxGcm_, len, nonce, 12, aad, sizeof(aad),
                                     tag, 16, rxScratch_, outBuf) != 0) {
            alive_ = false;
            return -1;
        }
        rxSeq_++;
        outLen = len;
        return 1;
    }

    bool verifyEcdsaKeyAuth(const char* username, const uint8_t pub65[65], const uint8_t sig64[64]) {
        UserRecord rec;
        if (!kernel.findUser(username, rec)) return false;

        char authPath[SHELL_MAX_PATH];
        snprintf(authPath, sizeof(authPath), "%s/.ssh/authorized_keys", rec.home);
        bool okRead = false;
        String ak = vfs.readFileString(authPath, &okRead);
        if (!okRead || ak.length() < 130) return false;

        char pubHex[131];
        Kernel::toHex(pub65, 65, pubHex);
        ak.toLowerCase();
        if (ak.indexOf(pubHex) < 0) return false;

        // Compute digest = SHA256("ESSH1-KEYAUTH" || authChallenge_(24) || username)
        uint8_t msg[13 + 24 + 24];
        size_t ulen = strlen(username);
        if (ulen > 23) return false;
        memcpy(msg, "ESSH1-KEYAUTH", 13);
        memcpy(msg + 13, authChallenge_, 24);
        memcpy(msg + 37, username, ulen);
        uint8_t digest[32];
        Kernel::sha256(msg, 37 + ulen, digest);

        mbedtls_ecp_group grp;
        mbedtls_ecp_point Q;
        mbedtls_mpi r, s;
        mbedtls_ecp_group_init(&grp);
        mbedtls_ecp_point_init(&Q);
        mbedtls_mpi_init(&r);
        mbedtls_mpi_init(&s);

        bool verified = false;
        do {
            if (mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) != 0) break;
            if (mbedtls_ecp_point_read_binary(&grp, &Q, pub65, 65) != 0) break;
            if (mbedtls_mpi_read_binary(&r, sig64, 32) != 0) break;
            if (mbedtls_mpi_read_binary(&s, sig64 + 32, 32) != 0) break;
            if (mbedtls_ecdsa_verify(&grp, digest, 32, &Q, &r, &s) == 0) verified = true;
        } while (false);

        mbedtls_mpi_free(&s);
        mbedtls_mpi_free(&r);
        mbedtls_ecp_point_free(&Q);
        mbedtls_ecp_group_free(&grp);
        return verified;
    }

    bool authenticate(char* outUser, size_t outUserLen) {
        for (int attempt = 0; attempt < 4; attempt++) {
            EsshMsgType t;
            uint8_t buf[192];
            size_t len = 0;
            int r = recvFrame(t, buf, sizeof(buf) - 1, len, 15000);
            if (r <= 0) return false;

            if (t == MSG_AUTH_KEY_REQ) {
                if (len < 1 + 1 + 65 + 64) return false;
                uint8_t ulen = buf[0];
                if (ulen == 0 || ulen >= 24 || (size_t)(1 + ulen + 65 + 64) != len) return false;
                char username[24];
                memcpy(username, buf + 1, ulen);
                username[ulen] = '\0';
                const uint8_t* pub65 = buf + 1 + ulen;
                const uint8_t* sig64 = pub65 + 65;

                if (verifyEcdsaKeyAuth(username, pub65, sig64)) {
                    strncpy(outUser, username, outUserLen - 1);
                    outUser[outUserLen - 1] = '\0';
                    const char* okMsg = "Authenticated (ECDSA key)";
                    sendFrame(MSG_AUTH_OK, (const uint8_t*)okMsg, strlen(okMsg));
                    return true;
                }
                const char* failMsg = "Key auth rejected";
                sendFrame(MSG_AUTH_FAIL, (const uint8_t*)failMsg, strlen(failMsg));
                continue;
            }

            if (t != MSG_AUTH_REQ || len == 0 || len >= 24) return false;
            buf[len] = '\0';
            char username[24];
            strncpy(username, (char*)buf, sizeof(username) - 1);
            username[sizeof(username) - 1] = '\0';

            UserRecord rec;
            bool userExists = kernel.findUser(username, rec);
            uint8_t salt[16];
            if (userExists) memcpy(salt, rec.salt, 16);
            else kernel.computeDeterministicDummySalt(username, salt);

            if (!sendFrame(MSG_AUTH_SALT, salt, 16)) return false;

            r = recvFrame(t, buf, sizeof(buf), len, 30000);
            if (r <= 0 || t != MSG_AUTH_RESP || len != 32) return false;

            bool authed = false;
            if (userExists) {
                uint8_t expected[32];
                Kernel::hmacSha256(authChallenge_, sizeof(authChallenge_), rec.pw_hash, 32, expected);
                authed = Kernel::constTimeEq(expected, buf, 32);
            }

            if (authed) {
                strncpy(outUser, username, outUserLen - 1);
                outUser[outUserLen - 1] = '\0';
                const char* okMsg = "Authenticated";
                sendFrame(MSG_AUTH_OK, (const uint8_t*)okMsg, strlen(okMsg));
                return true;
            }

            // Brute-force mitigation delay
            vTaskDelay(pdMS_TO_TICKS(800));
            const char* failMsg = "Authentication failed";
            sendFrame(MSG_AUTH_FAIL, (const uint8_t*)failMsg, strlen(failMsg));
        }
        return false;
    }

    bool isAlive() const { return alive_; }
    void markClosed() { alive_ = false; }

private:
    int fd_ = -1;
    bool alive_ = true;
    mbedtls_gcm_context txGcm_;
    mbedtls_gcm_context rxGcm_;
    uint8_t txIv_[12] = {0};
    uint8_t rxIv_[12] = {0};
    uint64_t txSeq_ = 0;
    uint64_t rxSeq_ = 0;
    uint8_t authChallenge_[24] = {0};
    uint8_t txScratch_[ESSH_MAX_FRAME_LEN];
    uint8_t rxScratch_[ESSH_MAX_FRAME_LEN];
};

// SessionIO adapter over an encrypted E-SSH channel
class EsshIO : public SessionIO {
public:
    EsshIO(EsshChannel* ch, bool interactive) : ch_(ch), interactive_(interactive) {}

    bool isConnected() override { return ch_->isAlive(); }
    bool isInteractive() const override { return interactive_; }

    int readByte(uint32_t timeoutMs) override {
        if (rxPos_ < rxLen_) {
            return rxBuf_[rxPos_++];
        }
        if (!ch_->isAlive()) return -2;

        EsshMsgType t;
        size_t len = 0;
        int r = ch_->recvFrame(t, rxBuf_, sizeof(rxBuf_), len, timeoutMs);
        if (r == 0) return -1;
        if (r < 0) return -2;

        if (t == MSG_DATA && len > 0) {
            rxPos_ = 0;
            rxLen_ = len;
            return rxBuf_[rxPos_++];
        }
        if (t == MSG_PING) {
            ch_->sendFrame(MSG_PONG, rxBuf_, len);
            return -1;
        }
        if (t == MSG_CLOSE) {
            ch_->markClosed();
            return -2;
        }
        return -1;
    }

    size_t writeBytes(const uint8_t* data, size_t len) override {
        if (!ch_->isAlive() || len == 0) return 0;
        size_t sent = 0;
        while (sent < len) {
            size_t chunk = (len - sent > ESSH_MAX_FRAME_LEN) ? ESSH_MAX_FRAME_LEN : (len - sent);
            if (!ch_->sendFrame(MSG_DATA, data + sent, chunk)) break;
            sent += chunk;
        }
        return sent;
    }

private:
    EsshChannel* ch_;
    bool interactive_;
    uint8_t rxBuf_[ESSH_MAX_FRAME_LEN];
    size_t rxPos_ = 0;
    size_t rxLen_ = 0;
};

static void handleScpPut(EsshChannel& ch, const uint8_t* payload, size_t len) {
    if (len < 5) {
        const char* err = "Invalid PUT header";
        ch.sendFrame(MSG_SCP_ERR, (const uint8_t*)err, strlen(err));
        return;
    }
    uint32_t fileSize = getBe32(payload);
    char rawPath[SHELL_MAX_PATH];
    size_t plen = len - 4;
    if (plen >= sizeof(rawPath)) plen = sizeof(rawPath) - 1;
    memcpy(rawPath, payload + 4, plen);
    rawPath[plen] = '\0';

    char absPath[SHELL_MAX_PATH];
    VFS::normalizePath("/root", rawPath, absPath, sizeof(absPath));

    File f = LittleFS.open(absPath, "w");
    if (!f) {
        const char* err = "Cannot open file for writing";
        ch.sendFrame(MSG_SCP_ERR, (const uint8_t*)err, strlen(err));
        return;
    }
    ch.sendFrame(MSG_SCP_OK, nullptr, 0);

    uint32_t received = 0;
    uint8_t chunk[ESSH_MAX_FRAME_LEN];
    while (received < fileSize && ch.isAlive()) {
        EsshMsgType t;
        size_t clen = 0;
        int r = ch.recvFrame(t, chunk, sizeof(chunk), clen, 15000);
        if (r <= 0 || t != MSG_SCP_DATA) {
            f.close();
            return;
        }
        if (clen == 0) break;
        f.write(chunk, clen);
        received += (uint32_t)clen;
    }
    f.close();
    kernel.log("essh", "SCP PUT %s (%lu B)", absPath, (unsigned long)received);
    ch.sendFrame(MSG_SCP_OK, nullptr, 0);
}

static void handleScpGet(EsshChannel& ch, const uint8_t* payload, size_t len) {
    char rawPath[SHELL_MAX_PATH];
    size_t plen = (len < sizeof(rawPath) - 1) ? len : (sizeof(rawPath) - 1);
    memcpy(rawPath, payload, plen);
    rawPath[plen] = '\0';

    char absPath[SHELL_MAX_PATH];
    VFS::normalizePath("/root", rawPath, absPath, sizeof(absPath));

    // Support both LittleFS and virtual /proc/* files!
    if (strncmp(absPath, "/proc/", 6) == 0 || strncmp(absPath, "/dev/", 5) == 0) {
        bool ok = false;
        String s = vfs.readFileString(absPath, &ok);
        if (!ok) {
            const char* err = "File not found";
            ch.sendFrame(MSG_SCP_ERR, (const uint8_t*)err, strlen(err));
            return;
        }
        uint8_t szBuf[4];
        putBe32(szBuf, (uint32_t)s.length());
        ch.sendFrame(MSG_SCP_OK, szBuf, 4);
        size_t sent = 0;
        while (sent < s.length()) {
            size_t c = (s.length() - sent > ESSH_MAX_FRAME_LEN) ? ESSH_MAX_FRAME_LEN : (s.length() - sent);
            if (!ch.sendFrame(MSG_SCP_DATA, (const uint8_t*)s.c_str() + sent, c)) return;
            sent += c;
        }
        ch.sendFrame(MSG_SCP_DATA, nullptr, 0);
        return;
    }

    File f = LittleFS.open(absPath, "r");
    if (!f || f.isDirectory()) {
        if (f) f.close();
        const char* err = "File not found";
        ch.sendFrame(MSG_SCP_ERR, (const uint8_t*)err, strlen(err));
        return;
    }

    uint32_t sz = (uint32_t)f.size();
    uint8_t szBuf[4];
    putBe32(szBuf, sz);
    ch.sendFrame(MSG_SCP_OK, szBuf, 4);

    uint8_t buf[ESSH_MAX_FRAME_LEN];
    while (f.available() && ch.isAlive()) {
        int r = f.read(buf, sizeof(buf));
        if (r <= 0) break;
        if (!ch.sendFrame(MSG_SCP_DATA, buf, (size_t)r)) break;
    }
    f.close();
    ch.sendFrame(MSG_SCP_DATA, nullptr, 0);
    kernel.log("essh", "SCP GET %s (%lu B)", absPath, (unsigned long)sz);
}

struct ClientTaskArg {
    int fd;
    char peerIp[20];
};

void EsshServer::clientTask(void* arg) {
    ClientTaskArg* ca = (ClientTaskArg*)arg;
    int fd = ca->fd;
    char peerIp[20];
    strncpy(peerIp, ca->peerIp, sizeof(peerIp) - 1);
    peerIp[sizeof(peerIp) - 1] = '\0';
    free(ca);

    kernel.incSshSessions();
    kernel.log("essh", "Connection from %s", peerIp);

    {
        std::unique_ptr<EsshChannel> ch(new EsshChannel(fd));
        char user[24] = {0};
        if (ch && ch->handshake() && ch->authenticate(user, sizeof(user))) {
            kernel.log("essh", "User '%s' logged in from %s", user, peerIp);

            // Wait for session mode frame
            EsshMsgType t;
            uint8_t* buf = (uint8_t*)malloc(ESSH_MAX_FRAME_LEN + 1);
            size_t len = 0;
            int r = buf ? ch->recvFrame(t, buf, ESSH_MAX_FRAME_LEN, len, 15000) : -1;
            if (r > 0) {
                if (t == MSG_OPEN_SHELL) {
                    free(buf); buf = nullptr;
                    std::unique_ptr<EsshIO> io(new EsshIO(ch.get(), true));
                    std::unique_ptr<Shell> sh(new Shell(io.get(), "pts/0", user));
                    if (sh) sh->runInteractive(true);
                    ch->sendFrame(MSG_CLOSE, nullptr, 0);
                } else if (t == MSG_EXEC) {
                    buf[len] = '\0';
                    String cmd((char*)buf);
                    free(buf); buf = nullptr;
                    std::unique_ptr<EsshIO> io(new EsshIO(ch.get(), false));
                    std::unique_ptr<Shell> sh(new Shell(io.get(), "pts/0", user));
                    int rc = sh ? sh->execLine(cmd.c_str()) : 1;
                    uint8_t rcBuf[4];
                    putBe32(rcBuf, (uint32_t)rc);
                    ch->sendFrame(MSG_EXIT_STATUS, rcBuf, 4);
                    ch->sendFrame(MSG_CLOSE, nullptr, 0);
                } else if (t == MSG_SCP_PUT_HDR) {
                    handleScpPut(*ch, buf, len);
                } else if (t == MSG_SCP_GET_REQ) {
                    handleScpGet(*ch, buf, len);
                }
            }
            if (buf) free(buf);
            kernel.log("essh", "Session closed for '%s' (%s)", user, peerIp);
        } else {
            kernel.log("essh", "Handshake/auth failed from %s", peerIp);
        }
    }

    kernel.decSshSessions();
    vTaskDelete(nullptr);
}

void EsshServer::acceptTask(void* arg) {
    EsshServer* self = (EsshServer*)arg;
    while (self->running_) {
        struct sockaddr_in clientAddr;
        socklen_t addrLen = sizeof(clientAddr);
        int cfd = accept(self->listenFd_, (struct sockaddr*)&clientAddr, &addrLen);
        if (cfd < 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        if (kernel.activeSshSessions() >= ESSH_MAX_SESSIONS) {
            close(cfd);
            continue;
        }

        int one = 1;
        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        ClientTaskArg* ca = (ClientTaskArg*)malloc(sizeof(ClientTaskArg));
        if (!ca) { close(cfd); continue; }
        ca->fd = cfd;
        inet_ntop(AF_INET, &clientAddr.sin_addr, ca->peerIp, sizeof(ca->peerIp));

        if (xTaskCreatePinnedToCore(clientTask, "essh_sess", ESSH_TASK_STACK, ca, 2, nullptr, 1) != pdPASS) {
            free(ca);
            close(cfd);
        }
    }
    vTaskDelete(nullptr);
}

bool EsshServer::start(uint16_t port) {
    if (running_) return true;
    port_ = port;

    listenFd_ = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listenFd_ < 0) {
        kernel.log("essh", "socket() failed");
        return false;
    }

    int opt = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port_);

    if (bind(listenFd_, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        kernel.log("essh", "bind(%u) failed", port_);
        close(listenFd_);
        listenFd_ = -1;
        return false;
    }

    if (listen(listenFd_, 2) < 0) {
        kernel.log("essh", "listen() failed");
        close(listenFd_);
        listenFd_ = -1;
        return false;
    }

    running_ = true;
    xTaskCreatePinnedToCore(acceptTask, "sshd", 3072, this, 2, nullptr, 0);
    kernel.log("essh", "E-SSH v1 server listening on TCP port %u (X25519+AES256-GCM)", port_);
    return true;
}
