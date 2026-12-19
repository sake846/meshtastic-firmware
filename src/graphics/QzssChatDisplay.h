#pragma once

#include "configuration.h"
#include "graphics/QzssCompactDisplay.h"
#include "gps/QzssReportId.h"
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace graphics
{
#if defined(HAS_QZSS_DCR)
struct QzssDisplayPart {
    std::string_view id;
    size_t number = 0;
    size_t total = 0;
    std::string_view header;
    std::string_view body;
};

inline bool parseQzssDisplayPart(std::string_view text, QzssDisplayPart &part)
{
    part = {};
    const size_t lineEnd = text.find('\n');
    if (lineEnd == text.npos)
        return false;
    auto marker = text.substr(0, lineEnd);
    size_t markerStart = 0;
    if (isQzssPacketHeader(marker)) {
        const size_t headerEnd = text.find("\n\n");
        if (headerEnd == text.npos)
            return false;
        part.header = text.substr(0, headerEnd);
        markerStart = headerEnd + 2;
        const size_t markerEnd = text.find('\n', markerStart);
        if (markerEnd == text.npos)
            return false;
        marker = text.substr(markerStart, markerEnd - markerStart);
    }
    if (!isQzssPartMarker(marker) || marker.back() != ')')
        return false;
    part.id = marker.substr(1, 4);
    size_t pos = 6;
    const auto readNumber = [&]() {
        size_t number = 0;
        while (pos < marker.size() && marker[pos] >= '0' && marker[pos] <= '9') {
            number = number * 10 + static_cast<size_t>(marker[pos++] - '0');
            if (number > 16)
                return size_t{0};
        }
        return number;
    };
    part.number = readNumber();
    if (!part.number || pos >= marker.size() || marker[pos++] != '/')
        return false;
    part.total = readNumber();
    if (part.total < 2 || part.number > part.total || pos + 1 != marker.size() ||
        (part.number == 1) != !part.header.empty())
        return false;
    if (markerStart + marker.size() >= text.size())
        return false;
    part.body = text.substr(markerStart + marker.size() + 1);
    uint64_t reportId = 0;
    if (part.number == part.total)
        QzssDcr::parseReportId(part.body, reportId);
    return !part.body.empty();
}

inline std::string joinQzssDisplayParts(const std::vector<std::string> &parts, std::string_view id)
{
    std::string result;
    bool previousAvailable = false;
    for (size_t i = 0; i < parts.size(); ++i) {
        QzssDisplayPart part;
        if (!parseQzssDisplayPart(parts[i], part)) {
            if (!result.empty())
                result.push_back('\n');
            result.append("(").append(id).append(" ").append(std::to_string(i + 1)).append("/")
                .append(std::to_string(parts.size())).append(") 未受信");
            previousAvailable = false;
            continue;
        }
        if (!part.header.empty()) {
            result.append(part.header).append("\n\n");
        } else if (!result.empty() &&
                   (!previousAvailable || !(result.ends_with("・") || result.ends_with("／") || result.ends_with("　") ||
                                             result.ends_with(' ')))) {
            result.push_back('\n');
        }
        result.append(part.body);
        previousAvailable = true;
    }
    return result;
}

// An empty collection starts a report. Conflicting fragments belong to a separate report.
inline bool mergeQzssDisplayPart(std::vector<std::string> &parts, std::string_view text, std::string &displayText)
{
    QzssDisplayPart incoming;
    if (!parseQzssDisplayPart(text, incoming))
        return false;
    if (parts.empty()) {
        parts.resize(incoming.total);
    } else {
        if (parts.size() != incoming.total)
            return false;
        const auto existing = std::find_if(parts.begin(), parts.end(), [](const auto &part) { return !part.empty(); });
        QzssDisplayPart first;
        if (existing == parts.end() || !parseQzssDisplayPart(*existing, first) || first.id != incoming.id)
            return false;
    }
    auto &slot = parts[incoming.number - 1];
    if (!slot.empty()) {
        QzssDisplayPart previous;
        if (!parseQzssDisplayPart(slot, previous) || previous.header != incoming.header || previous.body != incoming.body)
            return false;
    } else {
        slot.assign(text);
    }
    displayText = joinQzssDisplayParts(parts, incoming.id);
    return true;
}
#endif
} // namespace graphics
