#pragma once

#include "configuration.h"
#include <string>
#include <string_view>
#if defined(HAS_QZSS_DCR)
#include "gps/QzssDcr.h"
#endif

namespace graphics
{
#if defined(HAS_QZSS_DCR)
inline bool isQzssPartMarker(std::string_view line)
{
    if (line.size() < 10 || line.front() != '(' || line[5] != ' ')
        return false;
    for (size_t i = 1; i < 5; ++i) {
        if (!((line[i] >= '0' && line[i] <= '9') || (line[i] >= 'A' && line[i] <= 'F')))
            return false;
    }
    size_t i = 6;
    const auto skipDigits = [&]() {
        const size_t start = i;
        while (i < line.size() && line[i] >= '0' && line[i] <= '9')
            ++i;
        return i != start;
    };
    return skipDigits() && i < line.size() && line[i++] == '/' && skipDigits() && i < line.size() && line[i] == ')';
}

inline bool isQzssPacketHeader(std::string_view line)
{
    constexpr std::string_view prefixes[] = {"【未使用】", "【最優先】", "【優先】", "【通常】", "【予約】", "【訓練・試験】",
                                              "【訓練/試験】", "【試験】", "【避難解除】", "【誤報取消】", "【解除】", "【更新】", "【警報】"};
    for (auto prefix : prefixes) {
        if (line.starts_with(prefix))
            return true;
    }
    return false;
}

inline bool isQzssCompactRegionLine(std::string_view line)
{
    if (line.empty() || isQzssPartMarker(line) || line == "解除" || line.find("、") != line.npos || line.find("。") != line.npos)
        return false;
    constexpr std::string_view prefixes[] = {"☀ ", "🌊 ", "🌋 ", "🌀 ", "⛄ ", "🌧 ", "💨 ", "🌪 ", "🏔 ", "🌫 ", "🚨 ",
                                              "震源 ", "規模 ", "震度", "長周期地震動階級 ", "発生 ", "震源座標 ",
                                              "津波発生可能性 ", "基準時刻", "大きさ ", "強さ ", "中心気圧 ", "最大風速 ",
                                              "最大瞬間風速 ", "台風中心 ", "重大度 ", "発生見込み ", "継続見込み ",
                                              "主範囲中心 ", "追加範囲中心 ", "長半径 "};
    for (auto prefix : prefixes) {
        if (line.starts_with(prefix))
            return false;
    }
    constexpr std::string_view activity = " 活動 ";
    const size_t activityAt = line.rfind(activity);
    if (activityAt != line.npos) {
        const auto time = line.substr(activityAt + activity.size());
        if (time.size() == 11 && time[2] == '/' && time[5] == ' ' && time[8] == ':') {
            bool valid = true;
            for (size_t i = 0; i < time.size(); ++i) {
                if (i != 2 && i != 5 && i != 8 && (time[i] < '0' || time[i] > '9'))
                    valid = false;
            }
            if (valid)
                return false;
        }
    }
    return true;
}
#endif

inline std::string formatQzssDisplayMessage(std::string_view packet)
{
#if defined(HAS_QZSS_DCR)
    if (QzssDcr::isCompactDisplayEnabled()) {
        const auto firstLine = packet.substr(0, packet.find('\n'));
        const bool hasHeader = isQzssPacketHeader(firstLine);
        if (hasHeader || isQzssPartMarker(firstLine)) {
            const auto firstSection = packet.substr(0, packet.find("\n\n"));
            const bool freeText = hasHeader && firstSection.find("\n南海トラフ地震臨時情報") != firstSection.npos;
            std::string result;
            result.reserve(packet.size());
            bool first = true;
            while (true) {
                const size_t sectionEnd = packet.find("\n\n");
                auto section = packet.substr(0, sectionEnd);
                if (!first)
                    result.push_back('\n');
                if ((first && hasHeader) || freeText) {
                    result.append(section);
                } else {
                    bool previousRegion = false;
                    bool firstLineInSection = true;
                    while (true) {
                        const size_t end = section.find('\n');
                        const auto line = section.substr(0, end);
                        const bool region = isQzssCompactRegionLine(line);
                        if (!firstLineInSection)
                            result.append(previousRegion && region ? "・" : "\n");
                        result.append(line);
                        firstLineInSection = false;
                        previousRegion = region;
                        if (end == section.npos)
                            break;
                        section.remove_prefix(end + 1);
                    }
                }
                if (sectionEnd == packet.npos)
                    break;
                packet.remove_prefix(sectionEnd + 2);
                first = false;
            }
            return result;
        }
    }
#endif
    return std::string(packet);
}
} // namespace graphics
