#pragma once

#include "GPSLog.h"
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Qzqsm
{
struct Message {
    uint8_t satelliteId = 0;
    uint8_t frame[32] = {};
};

enum class Result : uint8_t { None, Message, Empty, BadChecksum, BadFormat };

class Parser {
  public:
    Result feed(uint8_t byte, Message &message)
    {
        if (byte == '$') {
            length = 1;
            line[0] = '$';
            capturing = true;
            return Result::None;
        }
        if (!capturing)
            return Result::None;
        if (byte == '\n') {
            capturing = false;
            const std::size_t rawLength = length;
            if (length && line[length - 1] == '\r')
                --length;
            const Result result = parse(message);
            if (result == Result::BadChecksum || result == Result::BadFormat ||
                (result == Result::Message && ((message.frame[1] >> 2) == 43 || (message.frame[1] >> 2) == 44))) {
                line[rawLength] = '\n';
                char hex[2 * sizeof(line) + 1];
                formatGpsHex(reinterpret_cast<const uint8_t *>(line), rawLength + 1, hex);
                LOG_INFO("AT6668 UART QZQSM %s raw: %s", result == Result::Message ? "valid" : "invalid", hex);
            }
            return result;
        }
        if (length == sizeof(line) - 1) {
            capturing = false;
            return hasQzqsmPrefix() ? Result::BadFormat : Result::None;
        }
        line[length++] = static_cast<char>(byte);
        return Result::None;
    }

  private:
    bool hasQzqsmPrefix() const { return length >= 7 && std::memcmp(line, "$QZQSM,", 7) == 0; }

    static int hexValue(char character)
    {
        if (character >= '0' && character <= '9')
            return character - '0';
        if (character >= 'A' && character <= 'F')
            return character - 'A' + 10;
        if (character >= 'a' && character <= 'f')
            return character - 'a' + 10;
        return -1;
    }

    Result parse(Message &message) const
    {
        if (!hasQzqsmPrefix())
            return Result::None;

        std::size_t star = 0;
        while (star < length && line[star] != '*')
            ++star;
        if (star + 3 != length)
            return Result::BadFormat;

        const int checksumHigh = hexValue(line[star + 1]);
        const int checksumLow = hexValue(line[star + 2]);
        if (checksumHigh < 0 || checksumLow < 0)
            return Result::BadFormat;
        uint8_t checksum = 0;
        for (std::size_t i = 1; i < star; ++i)
            checksum ^= static_cast<uint8_t>(line[i]);
        if (checksum != static_cast<uint8_t>((checksumHigh << 4) | checksumLow))
            return Result::BadChecksum;
        if (star == 8 && line[7] == ',')
            return Result::Empty;

        std::size_t comma = 7;
        while (comma < star && line[comma] != ',')
            ++comma;
        if (comma == 7 || comma == star || star - comma - 1 != 63)
            return Result::BadFormat;

        uint16_t satelliteId = 0;
        for (std::size_t i = 7; i < comma; ++i) {
            if (line[i] < '0' || line[i] > '9')
                return Result::BadFormat;
            satelliteId = satelliteId * 10 + line[i] - '0';
            if (satelliteId > 202)
                return Result::BadFormat;
        }

        Message decoded{};
        decoded.satelliteId = static_cast<uint8_t>(satelliteId);
        for (std::size_t i = 0; i < 63; ++i) {
            const int nibble = hexValue(line[comma + 1 + i]);
            if (nibble < 0)
                return Result::BadFormat;
            decoded.frame[i / 2] |= static_cast<uint8_t>(nibble << ((i % 2 == 0) ? 4 : 0));
        }
        message = decoded;
        return Result::Message;
    }

    char line[101] = {};
    std::size_t length = 0;
    bool capturing = false;
};
} // namespace Qzqsm
