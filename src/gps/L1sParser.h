#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "GPSLog.h"
#ifdef T1000E_GNSS_BRIDGE
#include "UptimeClock.h"
#include "mesh/Throttle.h"
#endif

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
#ifdef T1000E_GNSS_BRIDGE
    bool hasDebugRecord = false;
    bool possibleReceptionError = false;
#endif
};

class Parser
{
  public:
    bool feed(uint8_t value, Message &message, [[maybe_unused]] bool detailedDebug = false)
    {
        message.complete = false;
        message.frame2017Received = false;
        message.validFrame2017 = false;
#ifdef T1000E_GNSS_BRIDGE
        message.hasDebugRecord = false;
        message.possibleReceptionError = false;
        if (skipBytes) {
            if (skipBytes > 2 && !escaped && value == 0x77) {
                escaped = true;
                return true;
            }
            escaped = false;
            if (--skipBytes == 0)
                reset();
            return true;
        }
#endif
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

        if (wireSize)
            wireFrame[wireSize++] = value;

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
#ifdef T1000E_GNSS_BRIDGE
            const unsigned payloadSize = frame[4] | (unsigned(frame[5]) << 8);
            if (!message.frame2017Received && payloadSize <= 4096) {
                skipBytes = payloadSize + 3;
                return true;
            }
#endif
            reset();
            return true;
        }
        if (frameSize == 6 && frame[2] == 0xE1 && frame[3] == 0x07 && frame[4] == L1S_PAYLOAD_SIZE) {
            std::memcpy(wireFrame, frame, frameSize);
            wireSize = frameSize;
        }

        if (frameSize < 6 || frameSize != 9 + frame[4])
            return true;

        const bool validFrame = frame[7 + frame[4]] == 0xAA && frame[8 + frame[4]] == 0x44 && hasValidChecksum();
#ifdef T1000E_GNSS_BRIDGE
        if (validFrame && frame[3] == 0x0C) {
            if (frame[2] == 0x03 && frame[4] == 1) {
                currentDebug.status = frame[6];
                currentDebug.hasStatus = true;
            } else if (frame[2] == 0x04 && frame[4] == L1S_PAYLOAD_SIZE) {
                if (matchesPendingMessage()) {
                    std::memcpy(currentDebug.payload, frame + 6, L1S_PAYLOAD_SIZE);
                    releasePendingMessage(message);
                    message.hasDebugRecord = true;
                    message.possibleReceptionError = currentDebug.payload[2] == 0x01;
                } else {
                    currentDebug.hasStatus = false;
                }
            }
        }
#endif
        if (frame[2] == 0xE1 && frame[3] == 0x07) {
#ifdef T1000E_GNSS_BRIDGE
            releasePendingMessage(message);
            currentDebug.hasStatus = false;
#endif
            if (wireSize && (!validFrame || frame[7] == 43 || frame[7] == 44))
                logWireFrame(validFrame);
            message.frame2017Received = true;
            message.validFrame2017 = validFrame;
            if (validFrame && frame[4] == L1S_PAYLOAD_SIZE && frame[6] != 0 && (frame[7] == 43 || frame[7] == 44)) {
#ifdef T1000E_GNSS_BRIDGE
                const bool defer = detailedDebug || message.complete;
                if (defer) {
                    pendingSince = Time::getMillis();
                    currentDebug.hour = frame[8];
                    currentDebug.minute = frame[9];
                    currentDebug.second = frame[12];
                }
                fillMessage(defer ? pendingMessage : message);
#else
                fillMessage(message);
#endif
                if (!loggedFirstFrame) {
                    LOG_INFO("AG3335 QZSS L1S reception active (MT%u PRN%u)", static_cast<unsigned>(frame[7]),
                             static_cast<unsigned>(frame[6]));
                    loggedFirstFrame = true;
                } else {
                    LOG_DEBUG_GPS("AG3335 QZSS L1S frame MT%u PRN%u", static_cast<unsigned>(frame[7]),
                                  static_cast<unsigned>(frame[6]));
                }
            }
        }

        reset();
        return true;
    }

#ifdef T1000E_GNSS_BRIDGE
    bool takeExpiredMessage(Message &message)
    {
        if (!pendingMessage.complete || !Throttle::hasElapsed(pendingSince, DEBUG_WAIT_MS))
            return false;
        releasePendingMessage(message);
        return true;
    }

    void finishMessage(const Message &message, bool unknownMarineCode)
    {
        if (unknownMarineCode) {
            for (unsigned i = 0; i < historyCount; ++i)
                logDebugRecord(debugHistory[(historyNext + DEBUG_CONTEXT - historyCount + i) % DEBUG_CONTEXT], "before");
            followingCount = DEBUG_CONTEXT;
            if (message.hasDebugRecord)
                logDebugRecord(currentDebug, "event");
            else
                LOG_INFO("AG3335 debug 0x0C04 missing for this alert");
            return;
        }
        if (!message.hasDebugRecord)
            return;
        if (followingCount) {
            logDebugRecord(currentDebug, "after");
            --followingCount;
        }
        debugHistory[historyNext] = currentDebug;
        historyNext = (historyNext + 1) % DEBUG_CONTEXT;
        if (historyCount < DEBUG_CONTEXT)
            ++historyCount;
    }
#endif

  private:
    static constexpr uint8_t MAX_PAYLOAD_SIZE = 50;
    static constexpr uint8_t L1S_PAYLOAD_SIZE = 36;
    uint8_t frame[60] = {};
    // Each payload and checksum byte can have an escape prefix.
    uint8_t wireFrame[6 + 2 * (L1S_PAYLOAD_SIZE + 1) + 2] = {};
    std::size_t frameSize = 0;
    std::size_t wireSize = 0;
    bool escaped = false;
    bool loggedFirstFrame = false;

    void fillMessage(Message &message) const
    {
        message.prn = frame[6];
        message.messageType = frame[7];
        std::memcpy(message.data, frame + 14, sizeof(message.data));
        message.complete = true;
    }

#ifdef T1000E_GNSS_BRIDGE
    static constexpr unsigned DEBUG_CONTEXT = 3;
    static constexpr uint32_t DEBUG_WAIT_MS = 1200;
    struct DebugRecord {
        uint8_t payload[L1S_PAYLOAD_SIZE] = {};
        uint8_t hour = 0;
        uint8_t minute = 0;
        uint8_t second = 0;
        uint8_t status = 0;
        bool hasStatus = false;
    };
    std::size_t skipBytes = 0;
    DebugRecord currentDebug;
    DebugRecord debugHistory[DEBUG_CONTEXT];
    unsigned historyNext = 0;
    unsigned historyCount = 0;
    unsigned followingCount = 0;
    Message pendingMessage;
    uint32_t pendingSince = 0;

    bool matchesPendingMessage() const
    {
        if (!pendingMessage.complete || frame[7] != pendingMessage.prn || frame[9] != pendingMessage.messageType)
            return false;

        // In 0x0C04 the same 212-bit body starts in the low nibble of byte 14 (including the UART header).
        for (std::size_t i = 0; i < 26; ++i)
            if (static_cast<uint8_t>((frame[14 + i] << 4) | (frame[15 + i] >> 4)) != pendingMessage.data[i])
                return false;
        return ((frame[40] ^ (pendingMessage.data[26] >> 4)) & 0x0F) == 0;
    }

    void releasePendingMessage(Message &message)
    {
        if (!pendingMessage.complete)
            return;
        message = pendingMessage;
        pendingMessage.complete = false;
    }

    static void logDebugRecord(const DebugRecord &record, const char *phase)
    {
        char raw[2 * L1S_PAYLOAD_SIZE + 1];
        char status[3];
        formatGpsHex(record.payload, L1S_PAYLOAD_SIZE, raw);
        formatGpsHex(&record.status, 1, status);
        LOG_INFO("AG3335 debug %s UTC=%02u:%02u:%02u 0x0C03=%s 0x0C04 PRN%u MT%u payload: %s", phase,
                 static_cast<unsigned>(record.hour), static_cast<unsigned>(record.minute), static_cast<unsigned>(record.second),
                 record.hasStatus ? status : "missing", static_cast<unsigned>(record.payload[1]),
                 static_cast<unsigned>(record.payload[3]), raw);
    }
#endif

    void reset()
    {
        frameSize = 0;
        wireSize = 0;
        escaped = false;
    }

    void logWireFrame(bool valid) const
    {
        static constexpr char hex[] = "0123456789ABCDEF";
        char text[3 * sizeof(wireFrame)];
        for (std::size_t i = 0; i < wireSize; ++i) {
            text[3 * i] = hex[wireFrame[i] >> 4];
            text[3 * i + 1] = hex[wireFrame[i] & 0x0F];
            text[3 * i + 2] = ' ';
        }
        text[3 * wireSize - 1] = '\0';
        LOG_INFO("AG3335 UART 0x07E1 MT%u PRN%u %s raw: %s", static_cast<unsigned>(frame[7]), static_cast<unsigned>(frame[6]),
                 valid ? "valid" : "invalid", text);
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
