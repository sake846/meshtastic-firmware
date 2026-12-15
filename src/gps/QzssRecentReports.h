#pragma once

#include "mesh/Throttle.h"
#include <array>
#include <cstddef>

namespace QzssDcr
{
struct RecentReport {
    uint64_t fingerprint;
    uint64_t satelliteId;
    uint64_t firstSeenMs;
    uint16_t displayedParts;
    bool used : 1;
    bool onLoRa : 1;
    bool displayComplete : 1;
    bool hasSatelliteId : 1;
};

class RecentReports
{
  public:
    RecentReport *find(uint64_t fingerprint, uint64_t nowMs)
    {
        for (auto &report : reports) {
            if (report.fingerprint == fingerprint && isRecent(report, nowMs))
                return &report;
        }
        return nullptr;
    }

    RecentReport *findBySatelliteId(uint64_t satelliteId, uint64_t nowMs)
    {
        for (auto &report : reports) {
            if (report.hasSatelliteId && report.satelliteId == satelliteId && isRecent(report, nowMs))
                return &report;
        }
        return nullptr;
    }

    RecentReport &remember(uint64_t fingerprint, uint64_t nowMs)
    {
        if (auto *report = find(fingerprint, nowMs))
            return *report;

        auto &report = reports[next];
        report = {fingerprint, 0, nowMs, 0, true, false, false, false};
        next = (next + 1) % reports.size();
        return report;
    }

  private:
    static constexpr uint32_t WINDOW_MS = 15000;

    static bool isRecent(const RecentReport &report, uint64_t nowMs)
    {
        // JPEQ expires an entry once its age exceeds 15 seconds.
        return report.used && !Throttle::hasElapsedAt(nowMs, report.firstSeenMs, WINDOW_MS + 1);
    }

    std::array<RecentReport, 64> reports{};
    std::size_t next = 0;
};
} // namespace QzssDcr
