#include "cron.h"
#include "vfs.h"
#include "kernel.h"
#include "jobs.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

CronScheduler cronSched;

static constexpr const char* CRONTAB_PATH = "/etc/crontab";

void CronScheduler::init() {
    memset(jobs_, 0, sizeof(jobs_));
    if (vfs.exists(CRONTAB_PATH)) {
        reload();
    }
}

bool CronScheduler::reload() {
    memset(jobs_, 0, sizeof(jobs_));
    bool ok = false;
    String content = vfs.readFileString(CRONTAB_PATH, &ok);
    if (!ok) return false;

    uint64_t now = kernel.uptimeMs();
    int idx = 0;
    int pos = 0;
    while (pos < (int)content.length() && idx < MAX_CRON_JOBS) {
        int nl = content.indexOf('\n', pos);
        String line = (nl < 0) ? content.substring(pos) : content.substring(pos, nl);
        line.trim();
        if (line.length() > 0 && line[0] != '#') {
            int sp = line.indexOf(' ');
            if (sp > 0) {
                uint32_t sec = (uint32_t)atol(line.substring(0, sp).c_str());
                String cmd = line.substring(sp + 1);
                cmd.trim();
                if (sec >= 1 && cmd.length() > 0) {
                    jobs_[idx].used = true;
                    jobs_[idx].intervalSec = sec;
                    jobs_[idx].nextRunMs = now + (uint64_t)sec * 1000ULL;
                    strncpy(jobs_[idx].cmd, cmd.c_str(), sizeof(jobs_[idx].cmd) - 1);
                    jobs_[idx].cmd[sizeof(jobs_[idx].cmd) - 1] = '\0';
                    idx++;
                }
            }
        }
        if (nl < 0) break;
        pos = nl + 1;
    }
    return true;
}

bool CronScheduler::save() {
    String out = "# EspixOS /etc/crontab: <interval_seconds> <command>\n";
    for (int i = 0; i < MAX_CRON_JOBS; i++) {
        if (jobs_[i].used) {
            out += String(jobs_[i].intervalSec) + " " + String(jobs_[i].cmd) + "\n";
        }
    }
    return vfs.writeFile(CRONTAB_PATH, (const uint8_t*)out.c_str(), out.length(), false);
}

bool CronScheduler::add(uint32_t intervalSec, const char* cmd) {
    if (intervalSec < 1 || !cmd || !cmd[0]) return false;
    for (int i = 0; i < MAX_CRON_JOBS; i++) {
        if (!jobs_[i].used) {
            jobs_[i].used = true;
            jobs_[i].intervalSec = intervalSec;
            jobs_[i].nextRunMs = kernel.uptimeMs() + (uint64_t)intervalSec * 1000ULL;
            strncpy(jobs_[i].cmd, cmd, sizeof(jobs_[i].cmd) - 1);
            jobs_[i].cmd[sizeof(jobs_[i].cmd) - 1] = '\0';
            return save();
        }
    }
    return false;
}

bool CronScheduler::remove(int oneBasedIdx) {
    int seen = 0;
    for (int i = 0; i < MAX_CRON_JOBS; i++) {
        if (jobs_[i].used) {
            seen++;
            if (seen == oneBasedIdx) {
                jobs_[i].used = false;
                return save();
            }
        }
    }
    return false;
}

int CronScheduler::count() const {
    int c = 0;
    for (int i = 0; i < MAX_CRON_JOBS; i++) if (jobs_[i].used) c++;
    return c;
}

void CronScheduler::tick() {
    if (!enabled_) return;
    uint64_t now = kernel.uptimeMs();
    for (int i = 0; i < MAX_CRON_JOBS; i++) {
        if (jobs_[i].used && now >= jobs_[i].nextRunMs) {
            jobs_[i].nextRunMs = now + (uint64_t)jobs_[i].intervalSec * 1000ULL;
            jobManager.spawn(jobs_[i].cmd, "/root", "root");
        }
    }
}
