#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "GPSLog.h"

namespace QzssL1s
{
struct Message
{
    uint8_t prn = 0;
    uint8_t messageType = 0;
    uint8_t data[27] = {};
    bool complete = false;
    bool frame2017Received = false;
    bool validFrame2017 = false;
};

class Parser
{
  public:
    bool feed(uint8_t value, Message &message)
    {
        message.complete = false;
        message.frame2017Received = false;
        message.validFrame2017 = false;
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
            message.frame2017Received = frame[2] == 0xE1 && frame[3] == 0x07;
            reset();
            return true;
        }

        if (frameSize < 6 || frameSize != 9 + frame[4])
            return true;

        const bool validFrame = frame[7 + frame[4]] == 0xAA && frame[8 + frame[4]] == 0x44 && hasValidChecksum();
        if (frame[2] == 0xE1 && frame[3] == 0x07) {
            message.frame2017Received = true;
            message.validFrame2017 = validFrame;
            message.prn = 0;
            message.messageType = 0;
            if (validFrame && frame[4] == L1S_PAYLOAD_SIZE) {
                message.prn = frame[6];
                message.messageType = frame[7];
            }
            if (message.prn != 0 && (message.messageType == 43 || message.messageType == 44)) {
                std::memcpy(message.data, frame + 14, sizeof(message.data));
                message.complete = true;
                if (!loggedFirstFrame) {
                    LOG_INFO("T1000-E QZSS L1S reception active (MT%u PRN%u)", static_cast<unsigned>(frame[7]),
                             static_cast<unsigned>(frame[6]));
                    loggedFirstFrame = true;
                } else {
                    LOG_DEBUG_GPS("T1000-E QZSS L1S frame MT%u PRN%u", static_cast<unsigned>(frame[7]),
                                  static_cast<unsigned>(frame[6]));
                }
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
