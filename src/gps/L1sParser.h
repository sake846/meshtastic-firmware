#pragma once

#include <cstddef>
#include <cstdint>

#include "GPSLog.h"

namespace QzssL1s
{
class Parser
{
  public:
    bool feed(uint8_t value)
    {
        if (frameSize == 0) {
            if (value == 0x04) {
                frame[frameSize++] = value;
                return true;
            }
            return false;
        }

        if (frameSize == 1) {
            if (value == 0x24) {
                frame[frameSize++] = value;
            } else {
                frameSize = value == 0x04 ? 1 : 0;
                if (frameSize)
                    frame[0] = value;
            }
            return true;
        }

        const std::size_t terminatorIndex = frameSize >= 6 ? 7 + frame[4] : 0;
        if (terminatorIndex && frameSize < terminatorIndex) {
            if (escaped) {
                value ^= 0xFF;
                escaped = false;
            } else if (value == 0x77) {
                escaped = true;
                return true;
            }
        }

        if (frameSize >= sizeof(frame)) {
            reset();
            return true;
        }
        frame[frameSize++] = value;

        if (frameSize == 6 && (frame[5] != 0 || frame[4] > MAX_PAYLOAD_SIZE)) {
            reset();
            return true;
        }

        if (frameSize < 6 || frameSize != 9 + frame[4])
            return true;

        const bool validFrame = frame[7 + frame[4]] == 0xAA && frame[8 + frame[4]] == 0x44 && hasValidChecksum();
        if (validFrame && frame[2] == 0xE1 && frame[3] == 0x07 && frame[4] == L1S_PAYLOAD_SIZE &&
            (frame[7] == 43 || frame[7] == 44)) {
            if (!loggedFirstFrame) {
                LOG_INFO("T1000-E QZSS L1S reception active (MT%u PRN%u)", static_cast<unsigned>(frame[7]),
                         static_cast<unsigned>(frame[6]));
                loggedFirstFrame = true;
            } else {
                LOG_DEBUG_GPS("T1000-E QZSS L1S frame MT%u PRN%u", static_cast<unsigned>(frame[7]),
                              static_cast<unsigned>(frame[6]));
            }
        }

        reset();
        return true;
    }

  private:
    static constexpr uint8_t MAX_PAYLOAD_SIZE = 50;
    static constexpr uint8_t L1S_PAYLOAD_SIZE = 36;
    uint8_t frame[60] = {};
    std::size_t frameSize = 0;
    bool escaped = false;
    bool loggedFirstFrame = false;

    void reset()
    {
        frameSize = 0;
        escaped = false;
    }

    bool hasValidChecksum() const
    {
        uint8_t checksum = 0;
        const std::size_t terminatorIndex = 7 + frame[4];
        for (std::size_t i = 2; i < terminatorIndex; ++i)
            checksum ^= frame[i];
        return checksum == 0;
    }
};
} // namespace QzssL1s
