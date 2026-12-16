#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace QzssDcr
{
struct RecentReport {
    uint64_t id;
    uint16_t displayedParts;
    bool used : 1;
    bool onLoRa : 1;
    bool displayComplete : 1;
};

class RecentReports
{
  public:
    RecentReport *find(uint64_t id)
    {
        for (auto &report : reports) {
            if (report.used && report.id == id)
                return &report;
        }
        return nullptr;
    }

    RecentReport &remember(uint64_t id)
    {
        if (auto *report = find(id))
            return *report;

        auto &report = reports[next];
        report = {id, 0, true, false, false};
        next = (next + 1) % reports.size();
        return report;
    }

  private:
    std::array<RecentReport, 64> reports{};
    std::size_t next = 0;
};
} // namespace QzssDcr
