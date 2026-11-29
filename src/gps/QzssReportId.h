#pragma once

#include <cstdint>
#include <string_view>

namespace QzssDcr
{
inline constexpr std::string_view REPORT_ID_PREFIX = " [QZSS ID=";
inline constexpr size_t REPORT_ID_HEX_DIGITS = 12;
inline constexpr size_t REPORT_ID_SUFFIX_SIZE = REPORT_ID_PREFIX.size() + REPORT_ID_HEX_DIGITS + 1;

inline bool appendReportId(char *text, size_t capacity, uint16_t &length, uint64_t id)
{
    if (length + REPORT_ID_SUFFIX_SIZE >= capacity)
        return false;

    constexpr char hex[] = "0123456789ABCDEF";
    auto *suffix = text + length;
    REPORT_ID_PREFIX.copy(suffix, REPORT_ID_PREFIX.size());
    auto *digits = suffix + REPORT_ID_PREFIX.size();
    for (size_t i = REPORT_ID_HEX_DIGITS; i > 0; --i) {
        digits[i - 1] = hex[id & 0xf];
        id >>= 4;
    }
    digits[REPORT_ID_HEX_DIGITS] = ']';
    length += REPORT_ID_SUFFIX_SIZE;
    text[length] = '\0';
    return true;
}

inline uint64_t reportId(const uint8_t *frame)
{
    uint64_t hash = 14695981039346656037ULL;
    const auto add = [&hash](uint8_t byte) { hash = (hash ^ byte) * 1099511628211ULL; };
    const bool dcx = (frame[1] >> 2) == 44;
    // MT44's SD field describes the satellites, rather than the alert.
    add(dcx ? frame[1] & 0xfc : frame[1]);
    for (unsigned i = dcx ? 3 : 2; i < 27; ++i)
        add(frame[i]);
    add(frame[27] & 0xf0);
    return hash >> 16;
}

struct ChatPart {
    uint64_t id = 0;
    uint8_t number = 1;
    uint8_t total = 1;
    bool hasId = false;
};

inline bool parseChatPart(std::string_view text, uint8_t maxParts, ChatPart &part)
{
    const auto header = text.substr(0, text.find('\n'));
    if (header.substr(0, 3) != "DCR" && header.substr(0, 3) != "DCX")
        return false;

    auto field = header.find(" (");
    if (field != header.npos) {
        field += 2;
        const auto readNumber = [&](uint8_t &value) {
            unsigned number = 0;
            while (field < header.size() && header[field] >= '0' && header[field] <= '9') {
                number = number * 10 + (header[field++] - '0');
                if (number > maxParts)
                    return false;
            }
            value = number;
            return value != 0;
        };
        if (!readNumber(part.number) || field >= header.size() || header[field++] != '/' || !readNumber(part.total) ||
            field >= header.size() || header[field] != ')' || part.total < 2 || part.number > part.total)
            return false;
    }

    if (part.number < part.total)
        return true;
    if (text.size() < REPORT_ID_SUFFIX_SIZE || text.back() != ']')
        return false;
    const auto suffix = text.substr(text.size() - REPORT_ID_SUFFIX_SIZE);
    if (suffix.substr(0, REPORT_ID_PREFIX.size()) != REPORT_ID_PREFIX)
        return false;
    for (char digit : suffix.substr(REPORT_ID_PREFIX.size(), REPORT_ID_HEX_DIGITS)) {
        if (digit >= '0' && digit <= '9')
            part.id = (part.id << 4) | (digit - '0');
        else if (digit >= 'A' && digit <= 'F')
            part.id = (part.id << 4) | (digit - 'A' + 10);
        else
            return false;
    }
    part.hasId = true;
    return true;
}
} // namespace QzssDcr
