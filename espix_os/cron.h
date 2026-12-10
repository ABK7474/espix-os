#pragma once

#include <stdint.h>

static constexpr int MAX_CRON_JOBS = 8;

struct CronEntry {
    bool     used;
    uint32_t intervalSec;
    uint64_t nextRunMs;
    char     cmd[64];
};

class CronScheduler {
public:
    void init();
    bool reload();
    bool save();
    void tick(); // called once per second from idle loop() (zero extra task stack!)

    bool add(uint32_t intervalSec, const char* cmd);
    bool remove(int oneBasedIdx);
    void setEnabled(bool en) { enabled_ = en; }
    bool isEnabled() const { return enabled_; }

    int count() const;
    const CronEntry* entries() const { return jobs_; }

private:
    CronEntry jobs_[MAX_CRON_JOBS] = {};
    bool enabled_ = true;
};

extern CronScheduler cronSched;
