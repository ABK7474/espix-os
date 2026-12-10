#include "jobs.h"
#include "kernel.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>
#include <memory>

JobManager jobManager;

struct BgSlot {
    int           id;
    volatile bool active;
    volatile bool stopFlag;
    TaskHandle_t  handle;
    uint32_t      startMs;
    char          cmd[48];
    char          fullCmd[SHELL_MAX_LINE];
    char          cwd[SHELL_MAX_PATH];
    char          user[24];
};

static BgSlot sSlots[MAX_BG_JOBS] = {};

// Non-interactive IO that disconnects immediately when stopFlag is raised by kill()
class BgJobIO : public SessionIO {
public:
    explicit BgJobIO(volatile bool* stop) : stop_(stop) {}
    bool isConnected() override { return !(*stop_); }
    bool isInteractive() const override { return false; }
    int readByte(uint32_t timeoutMs) override {
        if (*stop_) return -2;
        if (timeoutMs > 0) vTaskDelay(pdMS_TO_TICKS(timeoutMs > 25 ? 25 : timeoutMs));
        return (*stop_) ? -2 : -1;
    }
    size_t writeBytes(const uint8_t*, size_t len) override {
        return len; // discard stdout cleanly in background
    }
private:
    volatile bool* stop_;
};

void JobManager::jobTask(void* arg) {
    BgSlot* sl = (BgSlot*)arg;
    kernel.log("jobs", "[%d] started: %s", sl->id, sl->cmd);
    {
        BgJobIO io(&sl->stopFlag);
        std::unique_ptr<Shell> sh(new Shell(&io, "bg", sl->user));
        if (sh) {
            sh->setCwd(sl->cwd);
            sh->execLine(sl->fullCmd);
        }
    }
    kernel.log("jobs", "[%d] finished: %s", sl->id, sl->cmd);
    sl->handle = nullptr;
    sl->active = false;
    vTaskDelete(nullptr);
}

int JobManager::spawn(const char* cmdLine, const char* cwd, const char* user) {
    if (!cmdLine || !cmdLine[0]) return -1;

    int idx = -1;
    for (int i = 0; i < MAX_BG_JOBS; i++) {
        if (!sSlots[i].active) { idx = i; break; }
    }
    if (idx < 0) return -1;

    BgSlot& sl = sSlots[idx];
    sl.id = idx + 1;
    sl.active = true;
    sl.stopFlag = false;
    sl.startMs = (uint32_t)kernel.uptimeMs();
    strncpy(sl.cmd, cmdLine, sizeof(sl.cmd) - 1);
    sl.cmd[sizeof(sl.cmd) - 1] = '\0';
    strncpy(sl.fullCmd, cmdLine, sizeof(sl.fullCmd) - 1);
    sl.fullCmd[sizeof(sl.fullCmd) - 1] = '\0';
    strncpy(sl.cwd, (cwd && cwd[0]) ? cwd : "/", sizeof(sl.cwd) - 1);
    sl.cwd[sizeof(sl.cwd) - 1] = '\0';
    strncpy(sl.user, (user && user[0]) ? user : "root", sizeof(sl.user) - 1);
    sl.user[sizeof(sl.user) - 1] = '\0';

    char taskName[16];
    snprintf(taskName, sizeof(taskName), "bg_%d", sl.id);

    if (xTaskCreatePinnedToCore(jobTask, taskName, 6144, &sl, 1, &sl.handle, 1) != pdPASS) {
        sl.active = false;
        sl.handle = nullptr;
        return -1;
    }
    return sl.id;
}

bool JobManager::kill(int jobId) {
    if (jobId < 1 || jobId > MAX_BG_JOBS) return false;
    BgSlot& sl = sSlots[jobId - 1];
    if (!sl.active) return false;
    sl.stopFlag = true;
    return true;
}

int JobManager::activeCount() const {
    int c = 0;
    for (int i = 0; i < MAX_BG_JOBS; i++) {
        if (sSlots[i].active) c++;
    }
    return c;
}

int JobManager::list(BgJobInfo out[MAX_BG_JOBS]) const {
    int n = 0;
    for (int i = 0; i < MAX_BG_JOBS; i++) {
        if (sSlots[i].active) {
            out[n].id = sSlots[i].id;
            out[n].active = true;
            strncpy(out[n].cmd, sSlots[i].cmd, sizeof(out[n].cmd) - 1);
            out[n].cmd[sizeof(out[n].cmd) - 1] = '\0';
            out[n].startMs = sSlots[i].startMs;
            out[n].stackFree = sSlots[i].handle
                ? (uint32_t)(uxTaskGetStackHighWaterMark(sSlots[i].handle) * sizeof(StackType_t))
                : 0;
            n++;
        }
    }
    return n;
}
