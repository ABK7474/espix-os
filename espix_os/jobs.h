#pragma once

#include "shell.h"
#include <stdint.h>

static constexpr int MAX_BG_JOBS = 4;

struct BgJobInfo {
    int      id;
    bool     active;
    char     cmd[48];
    uint32_t startMs;
    uint32_t stackFree;
};

class JobManager {
public:
    // Spawn a command line in the background; returns job ID (1..4) or -1 if full
    int spawn(const char* cmdLine, const char* cwd, const char* user);

    // Request graceful termination of job ID; returns true if found
    bool kill(int jobId);

    // Count active background jobs
    int activeCount() const;

    // Snapshot of job slots for 'jobs' command and TUI dashboard
    int list(BgJobInfo out[MAX_BG_JOBS]) const;

private:
    static void jobTask(void* arg);
};

extern JobManager jobManager;
