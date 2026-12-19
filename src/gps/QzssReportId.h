#pragma once

#include <cstdint>
#include <string_view>

namespace QzssDcr
{
inline constexpr uint64_t FNV_OFFSET = 14695981039346656037ULL;
inline constexpr uint64_t FNV_PRIME = 1099511628211ULL;
inline constexpr std::string_view REPORT_ID_PREFIX = " [QZSS ID=";
inline constexpr size_t REPORT_ID_HEX_DIGITS = 12;
inline constexpr size_t REPORT_ID_SUFFIX_SIZE = REPORT_ID_PREFIX.size() + REPORT_ID_HEX_DIGITS + 1;

inline uint64_t reportId(const uint8_t *frame)
{
    uint64_t hash = FNV_OFFSET;
    const auto add = [&hash](uint8_t byte) { hash = (hash ^ byte) * FNV_PRIME; };
    const bool dcx = (frame[1] >> 2) == 44;
    // MT44's SD field describes the satellites, rather than the alert.
    add(dcx ? frame[1] & 0xfc : frame[1]);
    for (unsigned i = dcx ? 3 : 2; i < 27; ++i)
        add(frame[i]);
    add(frame[27] & 0xf0);
    return hash >> 16;
}

struct ChatPart {
    std::string_view text;
    uint8_t number = 1;
    uint8_t total = 1;
    bool dcx = false;
    uint64_t id = 0;
    bool hasId = false;
};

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

inline bool parseReportId(std::string_view &text, uint64_t &id)
{
    if (text.size() < REPORT_ID_SUFFIX_SIZE || text.back() != ']')
        return false;
    const auto suffix = text.substr(text.size() - REPORT_ID_SUFFIX_SIZE);
    if (suffix.substr(0, REPORT_ID_PREFIX.size()) != REPORT_ID_PREFIX)
        return false;

    uint64_t parsed = 0;
    for (char digit : suffix.substr(REPORT_ID_PREFIX.size(), REPORT_ID_HEX_DIGITS)) {
        if (digit >= '0' && digit <= '9')
            parsed = (parsed << 4) | (digit - '0');
        else if (digit >= 'A' && digit <= 'F')
            parsed = (parsed << 4) | (digit - 'A' + 10);
        else
            return false;
    }
    id = parsed;
    text.remove_suffix(REPORT_ID_SUFFIX_SIZE);
    return true;
}

inline bool parseChatPart(std::string_view text, uint8_t maxParts, ChatPart &part)
{
    const auto lineEnd = text.find('\n');
    if (lineEnd == text.npos || text.find('\0') != text.npos)
        return false;
    const auto header = text.substr(0, lineEnd);
    const auto type = header.substr(0, 3);
    const bool summaryDcr = header.starts_with("災危通報（DCR）");
    const bool summaryDcx = header.starts_with("災危通報（DCX）");
    const bool azarashiDcr = header.starts_with("防災気象情報(");
    const bool azarashiDcx = header.starts_with("### DCX Message - ");
    const bool legacyDcr = type == "DCR" && (header.size() == 3 || header[3] == ' ');
    const bool legacyDcx = type == "DCX" && (header.size() == 3 || header[3] == ' ');
    const bool meshtasticDcr = header.starts_with("【訓練】 ") ||
                               (header.size() >= 6 && header[2] == '/' && header[5] == ' ');
    const bool meshtasticDcx = header.starts_with("【試験】") || header.starts_with("[警報]") ||
                               header.starts_with("[更新]") || header.starts_with("[解除]") ||
                               header.starts_with("[避難解除]") || header.starts_with("[誤報取消]") ||
                               header.starts_with("[状態不明]");
    if (!summaryDcr && !summaryDcx && !azarashiDcr && !azarashiDcx && !legacyDcr && !legacyDcx &&
        !meshtasticDcr && !meshtasticDcx)
        return false;

    part = {text, 1, 1, summaryDcx || azarashiDcx || legacyDcx || meshtasticDcx, 0, false};
    const size_t marker = (summaryDcr || summaryDcx || azarashiDcr || azarashiDcx) ? header.rfind(" (") : 3;
    if (marker != header.npos && header.substr(marker, 2) == " (") {
        size_t field = marker + 2;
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
            field >= header.size() || header[field++] != ')' || (field < header.size() && header[field] != ' ') ||
            part.total < 2 || part.number > part.total)
            return false;
    }

    const auto readVisiblePartMarker = [&](std::string_view line) {
        if (line.size() < 10 || line.front() != '(')
            return false;
        size_t field = 1;
        for (unsigned i = 0; i < 4; ++i) {
            const char digit = line[field++];
            if (!((digit >= '0' && digit <= '9') || (digit >= 'A' && digit <= 'F')))
                return false;
        }
        if (field >= line.size() || line[field++] != ' ')
            return false;
        const auto readNumber = [&](uint8_t &value) {
            unsigned number = 0;
            const size_t start = field;
            while (field < line.size() && line[field] >= '0' && line[field] <= '9') {
                number = number * 10 + static_cast<unsigned>(line[field++] - '0');
                if (number > maxParts)
                    return false;
            }
            value = static_cast<uint8_t>(number);
            return field != start && value != 0;
        };
        if (!readNumber(part.number) || field >= line.size() || line[field++] != '/' || !readNumber(part.total) ||
            field + 1 != line.size() || line[field] != ')' || part.total < 2 || part.number > part.total)
            return false;
        return true;
    };
    std::string_view markerLine;
    if (text.starts_with("(")) {
        markerLine = text.substr(0, lineEnd);
    } else {
        const size_t markerStart = text.find("\n\n(");
        if (markerStart != text.npos) {
            const size_t start = markerStart + 2;
            const size_t end = text.find('\n', start);
            if (end != text.npos)
                markerLine = text.substr(start, end - start);
        }
    }
    if (!markerLine.empty() && !readVisiblePartMarker(markerLine))
        return false;

    if (part.number == part.total)
        part.hasId = parseReportId(part.text, part.id);
    return true;
}
} // namespace QzssDcr
