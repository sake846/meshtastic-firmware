#pragma once

#include <cstdint>
#include <string_view>

namespace QzssDcr
{
inline constexpr uint64_t FNV_OFFSET = 14695981039346656037ULL;
inline constexpr uint64_t FNV_PRIME = 1099511628211ULL;

class ChatHash
{
  public:
    void addPart(std::string_view text)
    {
        for (unsigned char byte : text)
            hash = (hash ^ byte) * FNV_PRIME;
        // A zero byte separates chat parts and cannot occur inside a part.
        hash *= FNV_PRIME;
    }

    uint64_t value() const { return hash; }

  private:
    uint64_t hash = FNV_OFFSET;
};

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
};

inline void stripLegacyReportId(std::string_view &text)
{
    constexpr std::string_view prefix = " [QZSS ID=";
    constexpr size_t hexDigits = 12;
    constexpr size_t suffixSize = prefix.size() + hexDigits + 1;
    if (text.size() < suffixSize || text.back() != ']')
        return;
    const auto suffix = text.substr(text.size() - suffixSize);
    if (suffix.substr(0, prefix.size()) != prefix)
        return;
    if (suffix.substr(prefix.size(), hexDigits).find_first_not_of("0123456789ABCDEF") == text.npos)
        text.remove_suffix(suffixSize);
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
    if (!summaryDcr && !summaryDcx && !azarashiDcr && !azarashiDcx && !legacyDcr && !legacyDcx)
        return false;

    part = {text, 1, 1, summaryDcx || azarashiDcx || legacyDcx};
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

    if (part.number == part.total)
        stripLegacyReportId(part.text);
    return true;
}
} // namespace QzssDcr
