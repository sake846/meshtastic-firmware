#include "configuration.h"
#if defined(HAS_QZSS_DCR)
#if HAS_SCREEN || defined(MESHTASTIC_INCLUDE_NICHE_GRAPHICS)
#include "MessageStore.h"
#endif
#include "FSCommon.h"
#include "GPSLog.h"
#include "QzssDcr.h"
#include "QzssDcrCodeTables.h"
#include "QzssDcxHazardNames.h"
#include "QzssMunicipalityNames.h"
#include "QzssRecentReports.h"
#include "QzssReportId.h"
#include "PowerFSM.h"
#include "SPILock.h"
#include "SafeFile.h"
#include "UptimeClock.h"
#include "concurrency/Lock.h"
#include "concurrency/LockGuard.h"
#include "concurrency/OSThread.h"
#include "graphics/MuiScreen.h"
#include "graphics/Screen.h"
#include "gps/RTC.h"
#include "mesh/Channels.h"
#include "mesh/MeshService.h"
#include "mesh/NodeDB.h"
#include "mesh/RadioTxHook.h"
#include "mesh/Router.h"
#include "mesh/Throttle.h"
#include "mesh/TypeConversions.h"
#include "meshUtils.h"
#include "modules/ExternalNotificationModule.h"
#ifdef MESHTASTIC_INCLUDE_INKHUD
#include "modules/TextMessageModule.h"
#endif
#ifdef MESHTASTIC_ENCRYPTED_STORAGE
#include "security/EncryptedStorage.h"
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iterator>
#include <new>
#include <string>
#include <string_view>
#include <time.h>
#include <vector>
#include <SHA256.h>

namespace QzssDcr
{
namespace
{
constexpr char CHANNEL_NAME[] = "QZSS-DCR";
constexpr uint8_t NO_CHANNEL = UINT8_MAX;
constexpr uint16_t MAX_UBX_PAYLOAD = 1024;
constexpr uint32_t CRC24Q_POLY = 0x864CFB;
constexpr uint32_t CRC24_MASK = 0xFFFFFF;
constexpr uint8_t L1S_PREAMBLES[] = {0x53, 0x9A, 0xC6};
constexpr uint32_t SETTINGS_MAGIC = 0x515A4C31;
constexpr uint8_t SETTINGS_VERSION = 3;
constexpr char RECENT_CACHE_FILE_NAME[] = "/prefs/qzss_dcr_recent.dat";
constexpr uint32_t RECENT_CACHE_MAGIC = 0x51445243;
constexpr uint8_t RECENT_CACHE_VERSION = 3;
constexpr uint32_t RECENT_CACHE_FLUSH_INTERVAL_MS = 5 * 60 * 1000UL;
constexpr uint32_t CAPTURE_TIMEOUT_MS = 60000;
constexpr uint32_t DIAGNOSTIC_LOG_INTERVAL_MS = 30000;
constexpr uint32_t NODE_HEARD_UPDATE_INTERVAL_MS = 10000;
constexpr uint8_t MAX_MICHIBIKI_SV_ID = MAX_QZSS_SATELLITES;
constexpr uint8_t QZSS_L1CA_SIG_ID = 0;
constexpr uint8_t QZSS_L1S_SIG_ID = 1;
constexpr uint8_t MAX_DECODED_QZSS_MESSAGES = 16;
#if defined(M5STACK_UNITC6L) && defined(HAS_RGB_LED)
constexpr uint32_t QZSS_DCR_LED_ALERT_MS = 2000;
#endif
#ifdef QZSS_DISABLE_LORA_FORWARDING
constexpr bool LORA_FORWARDING_AVAILABLE = false;
#else
constexpr bool LORA_FORWARDING_AVAILABLE = true;
#endif
constexpr uint32_t FORWARD_WAIT_MS = 6000;
constexpr uint32_t MULTIPART_TIMEOUT_MS = 20000;
constexpr uint32_t TX_QUEUE_TIMEOUT_MS = 15000;
constexpr size_t MAX_PENDING_REPORTS = 8;
constexpr size_t MAX_RECEIVED_REPORTS = 8;
constexpr uint8_t RECENT_USED_FLAG = 1 << 0;
constexpr uint8_t RECENT_ON_LORA_FLAG = 1 << 1;
constexpr uint8_t RECENT_DISPLAY_COMPLETE_FLAG = 1 << 2;
constexpr uint8_t RECENT_KNOWN_FLAGS = RECENT_USED_FLAG | RECENT_ON_LORA_FLAG | RECENT_DISPLAY_COMPLETE_FLAG;

struct __attribute__((packed)) PersistedRecentReport {
    uint64_t id;
    uint16_t displayedParts;
    uint8_t flags;
};

struct __attribute__((packed)) PersistedRecentCache {
    uint32_t magic;
    uint8_t version;
    uint8_t count;
    uint8_t nextIndex;
    uint8_t reserved;
    PersistedRecentReport entries[RecentReports::CAPACITY];
    uint32_t checksum;
};

static_assert(sizeof(PersistedRecentReport) == 11);

struct DecodedQzssMessages {
    char text[MAX_DECODED_QZSS_MESSAGES][meshtastic_Constants_DATA_PAYLOAD_LEN];
    uint16_t length[MAX_DECODED_QZSS_MESSAGES];
    uint8_t count;
    uint8_t tailReserve;
};

struct ChatBuffers {
    RecentReports recent;
    DecodedQzssMessages decoded;
};

ChatBuffers *chatBuffers = nullptr;
PersistedRecentCache recentCacheFileBuffer{};
concurrency::Lock recentCachePersistenceLock;
std::atomic<bool> recentCacheDirty{false};
std::atomic<uint32_t> lastRecentCacheFlushCheckMs{0};
std::atomic<bool> recentCacheFlushTimerStarted{false};
std::atomic<bool> recentCacheLoaded{false};
std::atomic<uint8_t> diagnosticQzssCno[MAX_MICHIBIKI_SV_ID] = {};
std::atomic<uint8_t> lastQzssCno[MAX_MICHIBIKI_SV_ID] = {};
std::atomic<uint32_t> lastL1SBySatelliteMs[MAX_MICHIBIKI_SV_ID] = {};
std::atomic<uint8_t> lastMessageTypeBySatellite[MAX_MICHIBIKI_SV_ID] = {};
std::atomic<bool> hasL1SBySatellite[MAX_MICHIBIKI_SV_ID] = {};
uint32_t lastNodeHeardUpdateMs = 0;
bool hasNodeHeardUpdate = false;

uint8_t channelIndex = NO_CHANNEL;
std::atomic<bool> enabled{true};
std::atomic<bool> forwardingEnabled{true};
std::atomic<bool> wakeOnMessageEnabled{true};
std::atomic<bool> cancelForwarding{false};
std::atomic<bool> m10Detected{false};
std::atomic<bool> settingsLoaded{false};
std::atomic<bool> parserResetPending{false};
std::atomic<bool> hasCapturedSatellite{false};
std::atomic<uint32_t> lastCaptureMs{0};
std::atomic<uint8_t> lastCaptureSvId{0};
std::atomic<bool> hasSatelliteReport{false};
std::atomic<uint32_t> lastSatelliteReportMs{0};
uint32_t lastDiagnosticLogMs = 0;
uint32_t airoha2017Frames = 0;
uint32_t airoha2017ValidFrames = 0;
uint32_t airoha2017InvalidFrames = 0;
uint32_t sfrbxMessages = 0;
uint32_t sfrbxChecksumErrors = 0;
uint32_t sfrbxOversizeMessages = 0;
uint32_t sfrbxLengthErrors = 0;
uint32_t nonL1sSfrbxMessages = 0;
uint32_t l1sSfrbxMessages = 0;
uint32_t qzssSfrbxBySatelliteSignal[MAX_MICHIBIKI_SV_ID][2] = {};
uint32_t l1sWordCountErrors = 0;
uint32_t l1sPreambleRejects = 0;
uint32_t l1sPreambleMatches = 0;
uint32_t l1sCrcRejects = 0;
uint32_t l1sCrcMatches = 0;
uint32_t qzqsmSentences = 0;
uint32_t qzqsmEmptySentences = 0;
uint32_t qzqsmChecksumErrors = 0;
uint32_t qzqsmFormatErrors = 0;
uint32_t qzqsmPreambleRejects = 0;
uint32_t qzqsmPreambleMatches = 0;
uint32_t qzqsmCrcRejects = 0;
uint32_t qzqsmCrcMatches = 0;
uint32_t l1sMessageTypeCounts[64] = {};
uint32_t l1sFramesBySatellite[MAX_MICHIBIKI_SV_ID] = {};
uint32_t lastValidL1SMs = 0;
uint32_t lastMt43Or44Ms = 0;
bool hasValidL1S = false;
bool hasMt43Or44 = false;

struct SettingsRecord {
    uint32_t magic;
    uint8_t version;
    uint8_t enabled;
    uint8_t forwarding;
    uint8_t wakeOnMessage;
};
static_assert(sizeof(SettingsRecord) == 8);

void loadSettings()
{
    if (settingsLoaded.exchange(true))
        return;

#ifdef FSCom
    {
        concurrency::LockGuard guard(spiLock);
        if (!FSCom.exists(SETTINGS_FILE_NAME))
            return;
    }

    SettingsRecord record = {};
    size_t bytesRead = 0;
#ifdef MESHTASTIC_ENCRYPTED_STORAGE
    if (EncryptedStorage::isLockdownActive()) {
        if (!EncryptedStorage::readAndDecrypt(SETTINGS_FILE_NAME, reinterpret_cast<uint8_t *>(&record), sizeof(record), bytesRead))
            return;
    } else
#endif
    {
        concurrency::LockGuard guard(spiLock);
        auto file = FSCom.open(SETTINGS_FILE_NAME, FILE_O_READ);
        if (!file)
            return;
        bytesRead = file.read(reinterpret_cast<uint8_t *>(&record), sizeof(record));
        file.close();
    }

    const bool supportedVersion = (record.version == 1 && record.forwarding == 0 && record.wakeOnMessage == 0) ||
                                  (record.version == 2 && record.wakeOnMessage == 0) ||
                                  (record.version == SETTINGS_VERSION && record.wakeOnMessage <= 1);
    if (bytesRead == sizeof(record) && record.magic == SETTINGS_MAGIC && supportedVersion) {
        enabled.store(record.enabled != 0);
        forwardingEnabled.store(record.version == 1 || record.forwarding == 1);
        if (record.version == SETTINGS_VERSION)
            wakeOnMessageEnabled.store(record.wakeOnMessage == 1);
    }
#endif
}

bool saveSettings()
{
#ifdef FSCom
    const SettingsRecord record = {SETTINGS_MAGIC, SETTINGS_VERSION, static_cast<uint8_t>(enabled.load()),
                                   static_cast<uint8_t>(forwardingEnabled.load()),
                                   static_cast<uint8_t>(wakeOnMessageEnabled.load())};
#ifdef MESHTASTIC_ENCRYPTED_STORAGE
    if (EncryptedStorage::isLockdownActive()) {
        if (!EncryptedStorage::isUnlocked()) {
            LOG_WARN("Can't save QZSS L1S setting while storage is locked");
            return false;
        }
        return EncryptedStorage::encryptAndWrite(SETTINGS_FILE_NAME, reinterpret_cast<const uint8_t *>(&record), sizeof(record),
                                                 true);
    }
#endif
    {
        concurrency::LockGuard guard(spiLock);
        FSCom.mkdir("/prefs");
    }
    auto file = SafeFile(SETTINGS_FILE_NAME, true);
    return file.write(reinterpret_cast<const uint8_t *>(&record), sizeof(record)) == sizeof(record) && file.close();
#else
    return true;
#endif
}

bool isEmptyChannelSettings(const meshtastic_ChannelSettings &settings)
{
    return settings.channel_num == 0 && settings.psk.size == 0 && settings.name[0] == '\0' && settings.id == 0 &&
           !settings.uplink_enabled && !settings.downlink_enabled && !settings.has_module_settings &&
           settings.module_settings.position_precision == 0 && !settings.module_settings.is_muted && !settings.use_aead;
}

enum class ParserState : uint8_t { Sync1, Sync2, Class, Id, LengthLow, LengthHigh, Payload, ChecksumA, ChecksumB };

struct UbxParser {
    ParserState state = ParserState::Sync1;
    uint8_t messageClass = 0;
    uint8_t messageId = 0;
    uint8_t checksumA = 0;
    uint8_t checksumB = 0;
    uint8_t receivedChecksumA = 0;
    uint16_t length = 0;
    uint16_t position = 0;
    uint8_t payload[MAX_UBX_PAYLOAD] = {};
    bool payloadTooLarge = false;

    void reset()
    {
        state = ParserState::Sync1;
        length = 0;
        position = 0;
        payloadTooLarge = false;
    }

    void checksum(uint8_t byte)
    {
        checksumA = static_cast<uint8_t>(checksumA + byte);
        checksumB = static_cast<uint8_t>(checksumB + checksumA);
    }

    void logL1s(uint8_t receivedChecksumB, bool checksumValid) const
    {
        constexpr uint16_t maxLength = 8 + 9 * 4;
        if (messageClass != 0x02 || messageId != 0x13 || (length != 8 + 8 * 4 && length != maxLength) || payload[0] != 5 ||
            payload[2] != 1)
            return;
        const unsigned messageType = payload[10] >> 2;
        if (checksumValid && messageType != 43 && messageType != 44)
            return;

        uint8_t wire[6 + maxLength + 2] = {
            0xB5, 0x62, messageClass, messageId, static_cast<uint8_t>(length), static_cast<uint8_t>(length >> 8)};
        std::memcpy(wire + 6, payload, length);
        wire[6 + length] = receivedChecksumA;
        wire[7 + length] = receivedChecksumB;
        char hex[2 * sizeof(wire) + 1];
        formatGpsHex(wire, 8 + length, hex);
        LOG_INFO("M10 UART UBX-RXM-SFRBX MT%u SV%u %s raw: %s", messageType, 192u + payload[1],
                 checksumValid ? "valid" : "invalid", hex);
    }
};

UbxParser parser;

uint8_t getBit(const uint8_t *frame, uint16_t bit)
{
    return static_cast<uint8_t>((frame[bit / 8] >> (7 - bit % 8)) & 1);
}

uint32_t getBits(const uint8_t *frame, uint16_t firstBit, uint8_t count)
{
    uint32_t value = 0;
    for (uint8_t i = 0; i < count; ++i)
        value = (value << 1) | getBit(frame, firstBit + i);
    return value;
}

uint64_t getBits64(const uint8_t *frame, uint16_t firstBit, uint8_t count)
{
    uint64_t value = 0;
    for (uint8_t i = 0; i < count; ++i)
        value = (value << 1) | getBit(frame, firstBit + i);
    return value;
}

uint32_t crc24q(const uint8_t *frame)
{
    uint32_t crc = 0;
    for (uint16_t bit = 0; bit < 226; ++bit) {
        const bool feedback = ((crc >> 23) & 1) != getBit(frame, bit);
        crc = (crc << 1) & CRC24_MASK;
        if (feedback)
            crc ^= CRC24Q_POLY;
    }
    return crc;
}

std::atomic<uint16_t> qzssSatelliteData[MAX_MICHIBIKI_SV_ID] = {};

// This local-only identity attributes DCR chat without making QZSS a radio
// peer.
bool isMichibikiNode(const meshtastic_NodeInfoLite *node)
{
    if (!node || node->num != MICHIBIKI_NODE_NUM || !nodeInfoLiteHasUser(node) ||
        node->public_key.size != 0 || !nodeInfoLiteHasIsUnmessagable(node))
        return false;

    return std::strcmp(node->long_name, "Michibiki") == 0 && std::strcmp(node->short_name, "QZSS") == 0;
}

bool registerMichibikiNode(uint8_t svId)
{
    if (!nodeDB || svId == 0 || svId > MAX_MICHIBIKI_SV_ID)
        return false;

    const NodeNum nodeNum = MICHIBIKI_NODE_NUM;
    const meshtastic_NodeInfoLite *existing = nodeDB->getMeshNode(nodeNum);
    if (existing && !isMichibikiNode(existing))
        return false;
    if (existing && existing->channel == channelIndex && existing->hw_model == meshtastic_HardwareModel_UNSET &&
        existing->role == meshtastic_Config_DeviceConfig_Role_CLIENT && !nodeInfoLiteIsLicensed(existing) &&
        !nodeInfoLiteIsUnmessagable(existing))
        return true;

    meshtastic_User qzss = meshtastic_User_init_zero;
    std::snprintf(qzss.short_name, sizeof(qzss.short_name), "QZSS");
    std::snprintf(qzss.long_name, sizeof(qzss.long_name), "Michibiki");
    qzss.hw_model = meshtastic_HardwareModel_UNSET;
    qzss.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    qzss.has_is_unmessagable = true;
    qzss.is_unmessagable = false;
    nodeDB->updateLocalUser(nodeNum, qzss, channelIndex);
    return isMichibikiNode(nodeDB->getMeshNode(nodeNum));
}

void sendMichibikiIdentityToPhone()
{
    if (!nodeDB || !router || !service)
        return;

    const auto *node = nodeDB->getMeshNode(MICHIBIKI_NODE_NUM);
    if (!isMichibikiNode(node))
        return;

    meshtastic_MeshPacket *packet = router->allocForSending();
    if (!packet)
        return;

    const meshtastic_User satellite = TypeConversions::ConvertToUser(node);
    packet->from = MICHIBIKI_NODE_NUM;
    packet->to = 0xffffffff;
    packet->channel = channelIndex < MAX_NUM_CHANNELS ? channelIndex : 0;
    if (!packet->has_rx_time)
        packet->rx_time = Time::getUptimeSecs();
    packet->decoded.portnum = meshtastic_PortNum_NODEINFO_APP;
    packet->decoded.want_response = false;
    packet->decoded.payload.size = pb_encode_to_bytes(packet->decoded.payload.bytes, sizeof(packet->decoded.payload.bytes),
                                                      &meshtastic_User_msg, &satellite);
    if (!packet->decoded.payload.size) {
        service->releaseToPool(packet);
        return;
    }
    service->sendToPhone(packet);
}

void recordMichibikiReception()
{
    if (hasNodeHeardUpdate && !Throttle::hasElapsed(lastNodeHeardUpdateMs, NODE_HEARD_UPDATE_INTERVAL_MS))
        return;

    lastNodeHeardUpdateMs = Time::stampMillis();
    hasNodeHeardUpdate = true;
    meshtastic_MeshPacket packet = meshtastic_MeshPacket_init_zero;
    packet.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    packet.from = MICHIBIKI_NODE_NUM;
    packet.rx_time = getValidTime(RTCQualityFromNet);
    packet.has_rx_time = packet.rx_time != 0;
    if (!packet.has_rx_time)
        packet.rx_time = Time::getUptimeSecs();
    nodeDB->updateFrom(packet);
    sendMichibikiIdentityToPhone();
}

const char *dcxHazardText(uint32_t code)
{
    switch (code) {
    case 1:
        return "危険物質等による空爆";
    case 2:
        return "危険物質等を用いた情報システム攻撃";
    case 3:
        return "核兵器による攻撃";
    case 4:
        return "生物災害";
    case 5:
        return "化学災害";
    case 6:
        return "爆発物災害";
    case 7:
        return "隕石衝突";
    case 8:
        return "ミサイル攻撃";
    case 9:
        return "核災害";
    case 10:
        return "原子力発電所事故";
    case 11:
        return "放射線災害";
    case 12:
        return "宇宙デブリ再突入";
    case 13:
        return "サイレン試験";
    case 14:
        return "酸性雨";
    case 15:
        return "大気汚染";
    case 16:
        return "飲料水汚染";
    case 17:
        return "ガス漏れ";
    case 18:
        return "海洋汚染";
    case 19:
        return "騒音";
    case 20:
        return "害虫大量発生";
    case 21:
        return "河川汚染";
    case 22:
        return "浮遊粉じん";
    case 23:
        return "紫外線";
    case 24:
        return "大規模火災";
    case 25:
        return "消防出動";
    case 26:
        return "火災ガス";
    case 27:
        return "森林火災";
    case 28:
        return "煙・有害ガス";
    case 29:
        return "悪臭";
    case 30:
        return "火災危険";
    case 31:
        return "建物・工場火災";
    case 32:
        return "降灰";
    case 33:
        return "雪崩";
    case 34:
        return "地割れ・陥没";
    case 35:
        return "土石流";
    case 36:
        return "地震";
    case 37:
        return "地磁気・太陽嵐";
    case 38:
        return "氷河雪崩";
    case 39:
        return "地滑り";
    case 40:
        return "溶岩流";
    case 41:
        return "火砕流";
    case 42:
        return "吹きだまり";
    case 43:
        return "潮位・高波";
    case 44:
        return "津波";
    case 45:
        return "火山泥流";
    case 46:
        return "火山噴火";
    case 47:
        return "高潮・風浪";
    case 48:
        return "家畜伝染病";
    case 49:
        return "食品安全警報";
    case 50:
        return "健康被害";
    case 51:
        return "パンデミック";
    case 52:
        return "害虫被害";
    case 53:
        return "感染リスク";
    case 54:
        return "建物崩壊";
    case 55:
        return "緊急通報停止";
    case 56:
        return "ガス供給停止";
    case 57:
        return "情報システム停止";
    case 58:
        return "停電";
    case 59:
        return "下水未処理放出";
    case 60:
        return "電話回線停止";
    case 61:
        return "路面凍結";
    case 62:
        return "沿岸洪水";
    case 63:
        return "寒波";
    case 64:
        return "デレーチョ（直線状風）";
    case 65:
        return "干ばつ";
    case 66:
        return "砂嵐";
    case 67:
        return "流氷・氷山";
    case 68:
        return "洪水";
    case 69:
        return "霧";
    case 70:
        return "雹";
    case 71:
        return "熱波";
    case 72:
        return "雷";
    case 73:
        return "花粉";
    case 74:
        return "降雨";
    case 75:
        return "暴風雪";
    case 76:
        return "降雪";
    case 77:
        return "暴風雨・雷雨";
    case 78:
        return "雪解け";
    case 79:
        return "竜巻";
    case 80:
        return "熱帯低気圧・ハリケーン";
    case 81:
        return "風冷え・霜";
    case 82:
        return "台風";
    case 83:
        return "ダム決壊";
    case 84:
        return "堤防決壊";
    case 85:
        return "不発弾処理";
    case 86:
        return "工場事故";
    case 87:
        return "鉱山災害";
    case 88:
        return "爆弾・弾薬発見";
    case 89:
        return "デモ";
    case 90:
        return "危険物事故";
    case 91:
        return "生命の危険";
    case 92:
        return "大規模イベント";
    case 93:
        return "行方不明・誘拐";
    case 94:
        return "爆発の危険";
    case 95:
        return "安全上の警報";
    case 96:
        return "未確認飛行物体";
    case 97:
        return "未確認動物";
    case 98:
        return "化学攻撃";
    case 99:
        return "ゲリラ攻撃";
    case 100:
        return "ハイジャック";
    case 101:
        return "銃撃・武器の危険";
    case 102:
        return "特殊部隊攻撃";
    case 103:
        return "テロ";
    case 104:
        return "航空機事故";
    case 105:
        return "橋梁崩落";
    case 106:
        return "危険物事故";
    case 107:
        return "内陸水路事故";
    case 108:
        return "海上保安事故";
    case 109:
        return "油流出";
    case 110:
        return "道路交通事故";
    case 111:
        return "鉄道事故";
    case 112:
        return "トンネル事故";
    case 113:
        return "試験情報";
    case 0:
        return "未使用";
    default:
        return code <= 127 ? "予約" : nullptr;
    }
}

const char *dcxCountryText(uint32_t code)
{
    switch (code) {
    case 10:
        return "オーストラリア";
    case 71:
        return "フィジー";
    case 111:
        return "日本";
    case 219:
        return "タイ";
    case 500:
        return "欧州連合機関";
    case 501:
        return "国連機関";
    case 502:
        return "国際";
    default:
        return code <= 248 ? "国・地域名未登録" : "予約";
    }
}

const char *dcxProviderText(uint32_t country, uint32_t provider)
{
    static const char *const japan[] = {"未使用", "マルチメディア振興センター", "消防庁", "関係省庁", "自治体"};
    static const char *const australia[] = {"未使用", "国家緊急事態管理庁", "気象局", "気候サービス", "地球科学機構", "連邦科学産業研究機構",
                                            "統計局", "ニューサウスウェールズ州復興庁", "同州緊急サービス", "同州地方消防局",
                                            "合同津波警報センター", "洪水情報センター", "放送協会"};
    static const char *const fiji[] = {"未使用", "国家災害管理局", "気象局", "水道公社水文部門", "鉱物資源局", "放送協会"};
    static const char *const thailand[] = {"未使用", "防災軽減局", "気象局", "国家災害警報センター", "鉱物資源局", "海軍水路部",
                                           "水資源局", "灌漑局", "公害管理局", "地理情報・宇宙技術開発機関", "発電公社",
                                           "森林局", "国立公園・野生生物・植物保全局", "水危機対策センター"};
    const char *const *names = nullptr;
    size_t count = 0;
    switch (country) {
    case 10:
        names = australia;
        count = sizeof(australia) / sizeof(australia[0]);
        break;
    case 71:
        names = fiji;
        count = sizeof(fiji) / sizeof(fiji[0]);
        break;
    case 111:
        names = japan;
        count = sizeof(japan) / sizeof(japan[0]);
        break;
    case 219:
        names = thailand;
        count = sizeof(thailand) / sizeof(thailand[0]);
        break;
    default:
        return "国・地域別定義";
    }
    return provider < count ? names[provider] : "予約";
}

const char *dcxInternationalInstructionA(uint32_t code)
{
    static const char *const instructions[] = {
        "指示なし", "危険区域から直ちに退避。続報を確認。", "危険区域から直ちに指定避難先へ。続報を確認。",
        "直ちに建物内へ。屋内避難を続け、続報を確認。", "地下・低層階へ避難", "山地から下山",
        "屋内へ・車は路肩停車", "伏せて頭と首を保護", "避難準備", "非常物資を準備", "窓ガラスから離れる",
        "節電", "節水", "水道水は煮沸", "人との距離を確保・手洗い", "水道水を飲まない", "ガス漏れと火気に注意",
        "外出・車の使用を避ける", "不審物やがれきに触れない", "煙の充満した部屋に入らない", "地下室に入らない",
        "ペット・家畜を屋内へ", "死んだ動物に触れない", "運転を避ける", "雷の間は金属・水を避ける",
        "屋根直下や大空間を避ける", "屋外・高所・電線から離れる", "危険区域を避ける", "不要不急の外出を避ける",
        "試験情報・対応不要", "従来の警報を更新", "警報基準を下回った状態"};
    return code < sizeof(instructions) / sizeof(instructions[0]) ? instructions[code] : "未定義の行動指示";
}

const char *dcxInternationalInstructionB(uint32_t code)
{
    static const char *const instructions[] = {
        "指示なし", "気象機関・自治体に確認", "公式な情報提供先を確認", "要配慮者は外出を控える", "救助活動中・移動を控える",
        "要配慮者を支援", "警察・消防の発表を確認", "公式発表を継続確認", "避難支援を要請", "緊急時以外の通話を控える",
        "極端な悪天候・厳重警戒", "悪天候・事前の備え", "悪天候・最新情報を確認", "洪水に備える", "浸水場所に近づかない",
        "頑丈な建物内に避難", "高温・熱中症に注意", "山火事警戒・火気禁止", "火災を予防", "津波から高所へ避難",
        "海に出ず海岸から離れる", "影響区域から高所へ避難", "地震時は身を守り揺れ後に避難", "危険物質と風下を避ける",
        "換気を止め窓を閉める", "ヨウ素剤を準備・まだ服用しない", "指示に従いヨウ素剤を服用", "節水",
        "避難できない場合は屋内退避", "未定義の指示", "未定義の指示", "従来の警報を更新"};
    return code < sizeof(instructions) / sizeof(instructions[0]) ? instructions[code] : "未定義の行動指示";
}

const char *dcxSecondEllipseInstruction(uint32_t code)
{
    static const char *const instructions[32] = {
        "指示なし", "避難準備", "非常物資を準備", "洪水に備える", "ヨウ素剤を準備・まだ服用しない", "スマートフォンを充電",
        "エレベーターを使わない", "危険区域を避ける", "運転を避ける", "救助活動中・移動を控える", "気象機関・自治体に確認",
        "公式な情報提供先を確認", "要配慮者は外出を控える", "要配慮者を支援", "警察・消防の発表を確認", "公式発表を継続確認",
        "緊急時以外の通話を控える", "未定義の指示", "未定義の指示", "未定義の指示", "未定義の指示", "未定義の指示",
        "未定義の指示", "未定義の指示", "未定義の指示", "未定義の指示", "未定義の指示", "未定義の指示",
        "未定義の指示", "未定義の指示", "試験情報・対応不要", "警報基準を下回った状態"};
    return instructions[code & 0x1F];
}

template <size_t N> const char *dcxDetailTableText(const char *const (&table)[N], uint32_t code)
{
    return code < N ? table[code] : "未定義コード";
}

const char *dcxHazardDetailText(uint8_t field, uint32_t code)
{
    static const char *const d1[] = {"マグニチュード1.0-1.9", "マグニチュード2.0-2.9", "マグニチュード3.0-3.9",
                                     "マグニチュード4.0-4.9", "マグニチュード5.0-5.9", "マグニチュード6.0-6.9",
                                     "マグニチュード7.0-7.9", "マグニチュード8.0-8.9", "マグニチュード9.0以上"};
    static const char *const d2[] = {"震度2", "震度3", "震度4", "震度5弱", "震度5強", "震度6弱", "震度6強", "震度7"};
    static const char *const d3[] = {"0°", "22.5°", "45°", "67.5°", "90°", "112.5°", "135°", "157.5°",
                                     "180°", "202.5°", "225°", "247.5°", "270°", "292.5°", "315°", "337.5°"};
    static const char *const d4[] = {"0.25倍", "0.5倍", "0.75倍", "1倍", "2倍", "3倍", "5倍", "10倍",
                                     "20倍", "30倍", "40倍", "50倍", "70倍", "100倍", "150倍", "200倍"};
    static const char *const d5[] = {"0.5m以下", "0.5-1.0m", "1.0-1.5m", "1.5-2.0m", "2.0-3.0m", "3.0-5.0m",
                                     "5.0-10.0m", "10.0m超"};
    static const char *const d6[] = {"-30°C以下", "-30〜-25°C", "-25〜-20°C", "-20〜-15°C", "-15〜-10°C", "-10〜-5°C",
                                     "-5〜0°C", "0〜5°C", "5〜10°C", "10〜15°C", "15〜20°C", "20〜25°C", "25〜30°C",
                                     "30〜35°C", "35〜45°C", "45°C超"};
    static const char *const d7[] = {"ハリケーン1級(120-150km/h)", "ハリケーン2級(150-180km/h)", "ハリケーン3級(180-210km/h)",
                                     "ハリケーン4級(210-250km/h)", "ハリケーン5級(250km/h以上)"};
    static const char *const d8[] = {"風力0・静穏(<1km/h)", "風力1・至軽風(1-5km/h)", "風力2・軽風(6-11km/h)",
                                     "風力3・軟風(12-19km/h)", "風力4・和風(20-30km/h)", "風力5・疾風(31-39km/h)",
                                     "風力6・雄風(40-50km/h)", "風力7・強風(51-61km/h)", "風力8・疾強風(62-74km/h)",
                                     "風力9・大強風(75-88km/h)", "風力10・全強風(89-102km/h)", "風力11・暴風(103-117km/h)",
                                     "風力12・台風(118km/h超)"};
    static const char *const d9[] = {"2.5mm/h以下", "2.5-7.5mm/h", "7.5-10mm/h", "10-20mm/h", "20-30mm/h", "30-50mm/h",
                                     "50-80mm/h", "80mm/h超"};
    static const char *const d10[] = {"被害分類1(規模1・強度1)", "被害分類2(規模1・強度2)", "被害分類3(規模1・強度3)",
                                      "被害分類4(規模2・強度1)", "被害分類5(規模2・強度2)", "被害分類5(規模3・強度3)"};
    static const char *const d11[] = {"竜巻の脅威なし", "非常に低い(2-4%)", "低い(5-14%)", "中程度(15-29%)", "高い(30-44%)",
                                      "極めて高い(45%以上)"};
    static const char *const d12[] = {"H0・硬い雹(約5mm)", "H1・植物に軽微な被害(5-15mm)", "H2・農作物に被害(10-20mm)",
                                      "H3・窓や構造物に被害(20-30mm)", "H4・広範囲の窓・車両に被害(25-40mm)",
                                      "H5・ガラス破損・負傷のおそれ(30-50mm)", "H6・航空機や壁面に被害(40-60mm)",
                                      "H7・屋根損傷・重傷のおそれ(50-75mm)", "H8・航空機に重大な被害(60-90mm)",
                                      "H9・甚大な構造被害(75-100mm)", "H10・甚大な構造被害(100mm超)"};
    static const char *const d13[] = {"濃霧・視程20m未満", "濃い霧・20-200m", "中程度の霧・200-500m", "薄い霧・500-1000m",
                                      "もや・1-2km", "煙霧・2-4km", "薄い煙霧・4-10km", "快晴・10-20km",
                                      "非常に良好・20-50km", "極めて良好・50km超"};
    static const char *const d14[] = {"20cm以下/日", "20-40cm/日", "40-60cm/日", "60-80cm/日", "80-100cm/日", "100-120cm/日",
                                      "120-140cm/日", "140-160cm/日", "160-180cm/日", "180-200cm/日", "200-220cm/日",
                                      "220-240cm/日", "240-260cm/日", "260-280cm/日", "280-300cm/日", "300-320cm/日",
                                      "320-340cm/日", "340-360cm/日", "360-380cm/日", "380-400cm/日", "400-420cm/日",
                                      "420-440cm/日", "440-460cm/日", "460-480cm/日", "480-500cm/日", "500-520cm/日",
                                      "520-540cm/日", "540-560cm/日", "560-580cm/日", "580-600cm/日", "600cm超/日"};
    static const char *const d15[] = {"小規模浸水・被害軽微", "中規模浸水・一部避難", "大規模浸水・広域避難", "記録的な洪水"};
    static const char *const d16[] = {"雷雨なし", "孤立した雷雨", "散発的な雷雨", "広範囲の雷雨", "多数の雷雨", "雨を伴わない雷"};
    static const char *const d17[] = {"霧レベル1/5・薄い霧", "霧レベル2/5・やや濃い", "霧レベル3/5・交通に支障",
                                      "霧レベル4/5・交通規制", "霧レベル5/5・濃霧"};
    static const char *const d18[] = {"D1・中程度の干ばつ", "D2・深刻な干ばつ", "D3・極端な干ばつ", "D4・例外的な干ばつ"};
    static const char *const d19[] = {"雪崩危険度1・低", "雪崩危険度2・中", "雪崩危険度3・かなり高い", "雪崩危険度4・高い",
                                      "雪崩危険度5・非常に高い"};
    static const char *const d20[] = {"降灰1mm未満", "降灰1-5mm", "降灰5-100mm", "降灰100-300mm", "降灰300mm超"};
    static const char *const d21[] = {"G1・地磁気嵐/弱", "G2・中程度", "G3・強い", "G4・非常に強い", "G5・極端に強い"};
    static const char *const d22[] = {"テロ脅威・非常に低い", "テロ脅威・低い", "テロ脅威・中程度", "テロ脅威・高い", "テロ脅威・危機的"};
    static const char *const d23[] = {"火災危険度1/5・低い", "火災危険度2/5・中程度", "火災危険度3/5・かなり高い",
                                      "火災危険度4/5・高い", "火災危険度5/5・非常に高い"};
    static const char *const d24[] = {"水質・非常に良好", "水質・良好", "水質・不良", "水質・非常に不良", "飲用可能", "飲用不可"};
    static const char *const d25[] = {"紫外線指数0-2・低い", "紫外線指数3/11・中程度", "紫外線指数4/11・中程度",
                                      "紫外線指数5/11・高い", "紫外線指数6/11・高い", "紫外線指数7/11・高い",
                                      "紫外線指数8/11・非常に高い", "紫外線指数9/11・非常に高い", "紫外線指数10/11・極端",
                                      "紫外線指数11/11・極端"};
    static const char *const d26[] = {"0-9人", "10-20人", "21-50人", "51-70人", "71-100人", "101-125人", "126-150人",
                                      "151-175人", "176-200人", "201-250人", "251-300人", "301-350人", "351-400人", "401-450人",
                                      "451-500人", "501-750人", "751-1000人", "1000人超", "2000人超", "3000人超", "5000人超"};
    static const char *const d27[] = {"40-45dB", "45-50dB", "50-60dB", "60-70dB", "70-80dB・大きい", "80-90dB・非常に大きい",
                                      "90-100dB・非常に大きい", "100-110dB・非常に大きい", "110-120dB・極めて大きい",
                                      "120-130dB・極めて大きい", "130-140dB・痛みを感じる", "140dB超・痛みを感じる"};
    static const char *const d28[] = {"大気質0-50・良好", "大気質51-100・普通", "大気質101-150・敏感な人に不健康",
                                      "大気質151-200・不健康", "大気質201-300・非常に不健康", "大気質301-500・危険"};
    static const char *const d29[] = {"30分未満", "30-45分", "45分-1時間", "1-1.5時間", "1.5-2時間", "2-3時間", "3-4時間",
                                      "4-5時間", "5-10時間", "10-24時間", "1-2日", "2-7日", "7日以上"};
    static const char *const d30[] = {"不明", "国際原子力事象評価尺度0・安全上の影響なし", "同尺度1・逸脱", "同尺度2・異常事象",
                                      "同尺度3・重大な異常事象", "同尺度4・局所的影響を伴う事故", "同尺度5・広範な影響を伴う事故",
                                      "同尺度6・大事故", "同尺度7・深刻な事故"};
    static const char *const d31[] = {"爆発物", "可燃性ガス", "可燃性エアゾール", "支燃性ガス", "高圧ガス", "可燃性液体", "可燃性固体",
                                      "自己反応性物質", "自然発火性液体", "自然発火性固体", "自己発熱性物質", "水反応性・可燃性ガス発生",
                                      "酸化性液体", "酸化性固体", "有機過酸化物", "金属腐食性物質"};
    static const char *const d32[] = {"バイオセーフティーレベル1", "バイオセーフティーレベル2", "バイオセーフティーレベル3",
                                      "バイオセーフティーレベル4"};
    static const char *const d33[] = {"生物病原体", "生物毒素", "血液・血液製剤", "環境試料"};
    static const char *const d34[] = {"PE1・大量爆発のおそれ", "PE2・飛散物の重大な危険", "PE3・火災・爆風・飛散の危険",
                                      "PE4・局所的な火災・爆発のおそれ"};
    static const char *const d35[] = {"炭疽", "ヒト鳥インフルエンザ", "ボツリヌス症", "ブルセラ症", "カンピロバクター症", "チクングニア熱",
                                      "クラミジア感染症", "コレラ", "新型コロナウイルス感染症", "変異型クロイツフェルト・ヤコブ病", "クリプトスポリジウム症",
                                      "デング熱", "ジフテリア", "エキノコックス症", "ジアルジア症", "淋菌感染症", "A型肝炎", "B型肝炎", "C型肝炎",
                                      "HIV感染症・後天性免疫不全症候群", "インフルエンザ菌b型感染症", "インフルエンザ", "侵襲性髄膜炎菌感染症", "侵襲性肺炎球菌感染症",
                                      "レジオネラ症", "レプトスピラ症", "リステリア症", "ライム神経ボレリア症", "マラリア", "麻疹", "侵襲性髄膜炎菌感染症",
                                      "流行性耳下腺炎", "百日咳", "ペスト", "侵襲性肺炎球菌感染症", "ポリオ", "Q熱", "狂犬病", "風疹", "先天性風疹",
                                      "サルモネラ症", "重症急性呼吸器症候群", "志賀毒素産生性大腸菌感染症", "細菌性赤痢", "天然痘", "梅毒", "先天性梅毒", "破傷風",
                                      "ダニ媒介性脳炎", "先天性トキソプラズマ症", "旋毛虫症", "結核", "野兎病", "腸チフス・パラチフス", "ウイルス性出血熱",
                                      "ウエストナイル熱", "黄熱", "エルシニア症", "ジカウイルス感染症", "先天性ジカウイルス感染症", "院内感染症", "薬剤耐性菌感染症", "原因不明の感染症"};
    static const char *const d36[] = {"台風規模1・強度1", "台風規模1・強度2", "台風規模1・強度3", "台風規模2・強度1", "台風規模2・強度2"};
    switch (field) {
    case 1: return dcxDetailTableText(d1, code);
    case 2: return dcxDetailTableText(d2, code);
    case 3: return dcxDetailTableText(d3, code);
    case 4: return dcxDetailTableText(d4, code);
    case 5: return dcxDetailTableText(d5, code);
    case 6: return dcxDetailTableText(d6, code);
    case 7: return dcxDetailTableText(d7, code);
    case 8: return dcxDetailTableText(d8, code);
    case 9: return dcxDetailTableText(d9, code);
    case 10: return dcxDetailTableText(d10, code);
    case 11: return dcxDetailTableText(d11, code);
    case 12: return dcxDetailTableText(d12, code);
    case 13: return dcxDetailTableText(d13, code);
    case 14: return dcxDetailTableText(d14, code);
    case 15: return dcxDetailTableText(d15, code);
    case 16: return dcxDetailTableText(d16, code);
    case 17: return dcxDetailTableText(d17, code);
    case 18: return dcxDetailTableText(d18, code);
    case 19: return dcxDetailTableText(d19, code);
    case 20: return dcxDetailTableText(d20, code);
    case 21: return dcxDetailTableText(d21, code);
    case 22: return dcxDetailTableText(d22, code);
    case 23: return dcxDetailTableText(d23, code);
    case 24: return dcxDetailTableText(d24, code);
    case 25: return dcxDetailTableText(d25, code);
    case 26: return dcxDetailTableText(d26, code);
    case 27: return dcxDetailTableText(d27, code);
    case 28: return dcxDetailTableText(d28, code);
    case 29: return dcxDetailTableText(d29, code);
    case 30: return dcxDetailTableText(d30, code);
    case 31: return dcxDetailTableText(d31, code);
    case 32: return dcxDetailTableText(d32, code);
    case 33: return dcxDetailTableText(d33, code);
    case 34: return dcxDetailTableText(d34, code);
    case 35: return dcxDetailTableText(d35, code);
    case 36: return dcxDetailTableText(d36, code);
    default: return "未対応項目";
    }
}

const char *dcxSeverityText(uint32_t severity)
{
    switch (severity) {
    case 0:
        return "不明";
    case 1:
        return "中程度";
    case 2:
        return "重大";
    case 3:
        return "極めて重大";
    default:
        return "未定義";
    }
}

const char *dcrHazardText(uint32_t hazard)
{
    switch (hazard) {
    case 1:
        return "緊急地震速報";
    case 2:
        return "震源";
    case 3:
        return "震度";
    case 4:
        return "南海トラフ地震";
    case 5:
        return "津波";
    case 6:
        return "北西太平洋津波";
    case 8:
        return "火山";
    case 9:
        return "降灰";
    case 10:
        return "気象";
    case 11:
        return "洪水";
    case 12:
        return "台風";
    case 14:
        return "海上";
    default:
        return "災危通報（種別不明）";
    }
}

const char *dcrReportClassificationText(uint32_t classification, char *fallback, size_t capacity)
{
    switch (classification) {
    case 1:
        return "最優先";
    case 2:
        return "優先";
    case 3:
        return "通常";
    case 7:
        return "訓練/試験";
    default:
        std::snprintf(fallback, capacity, "コード %u", static_cast<unsigned>(classification));
        return fallback;
    }
}

const char *dcrInformationTypeText(uint32_t hazard, uint32_t infoType)
{
    (void)hazard;
    switch (infoType) {
    case 0:
        return "発表";
    case 1:
        return "訂正";
    case 2:
        return "取消";
    default:
        return "情報形態不明";
    }
}

time_t findDcrEventEpoch(time_t reportEpoch, unsigned day, unsigned hour, unsigned minute);

bool formatDcrJapaneseTime(time_t timestamp, char *output, size_t capacity)
{
    const time_t jstTimestamp = timestamp + 9 * SEC_PER_HOUR;
    const struct tm *jstTimeValue = gmtime(&jstTimestamp);
    if (!jstTimeValue)
        return false;
    const int length = std::snprintf(output, capacity, "%02u/%02u %02u:%02u",
                                     static_cast<unsigned>(jstTimeValue->tm_mon + 1),
                                     static_cast<unsigned>(jstTimeValue->tm_mday),
                                     static_cast<unsigned>(jstTimeValue->tm_hour),
                                     static_cast<unsigned>(jstTimeValue->tm_min));
    return length > 0 && static_cast<size_t>(length) < capacity;
}

bool formatDcrJapaneseEventTime(const uint8_t *frame, unsigned firstBit, time_t issued, char *output, size_t capacity)
{
    const unsigned day = getBits(frame, firstBit, 5);
    const unsigned hour = getBits(frame, firstBit + 5, 5);
    const unsigned minute = getBits(frame, firstBit + 10, 6);
    if (!day || hour > 23 || minute > 59)
        return false;
    const time_t event = issued ? findDcrEventEpoch(issued, day, hour, minute) : 0;
    if (event) {
        const struct tm *localTimeValue = localtime(&event);
        if (!localTimeValue)
            return false;
        const int length = std::snprintf(output, capacity, "%u日%u時%u分",
                                         static_cast<unsigned>(localTimeValue->tm_mday),
                                         static_cast<unsigned>(localTimeValue->tm_hour),
                                         static_cast<unsigned>(localTimeValue->tm_min));
        return length > 0 && static_cast<size_t>(length) < capacity;
    }
    const int length = std::snprintf(output, capacity, "%u日%u時%u分", day, hour, minute);
    return length > 0 && static_cast<size_t>(length) < capacity;
}

bool appendDecodedQzssLine(DecodedQzssMessages &messages, const char *line)
{
    constexpr size_t capacity = meshtastic_Constants_DATA_PAYLOAD_LEN;
    static constexpr char continuation[] = "（続き）/";
    size_t index = messages.count - 1;
    const size_t length = std::strlen(line);
    if (messages.length[index] + length + 1 < capacity) {
        size_t position = messages.length[index];
        std::memcpy(messages.text[index] + position, line, length);
        position += length;
        messages.text[index][position++] = '/';
        messages.text[index][position] = '\0';
        messages.length[index] = static_cast<uint16_t>(position);
        return true;
    }

    size_t offset = 0;
    while (offset < length) {
        if (messages.count >= MAX_DECODED_QZSS_MESSAGES)
            return false;
        index = messages.count++;
        size_t position = sizeof(continuation) - 1;
        std::memcpy(messages.text[index], continuation, position);
        const size_t available = capacity - position - 1;
        const size_t remaining = length - offset;
        const bool completesLine = remaining < available;
        size_t count = completesLine ? remaining : available;
        if (!completesLine) {
            if (count == remaining)
                --count;
            while (count > 0 && (static_cast<uint8_t>(line[offset + count]) & 0xC0) == 0x80)
                --count;
            if (!count)
                return false;
        }
        std::memcpy(messages.text[index] + position, line + offset, count);
        position += count;
        offset += count;
        if (completesLine)
            messages.text[index][position++] = '/';
        messages.text[index][position] = '\0';
        messages.length[index] = static_cast<uint16_t>(position);
    }
    return true;
}

size_t formatUnsignedDecimal(char *output, size_t capacity, uint64_t value)
{
    char reversed[20];
    size_t length = 0;
    do {
        if (length == sizeof(reversed))
            return 0;
        reversed[length++] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value);
    if (length >= capacity)
        return 0;
    for (size_t i = 0; i < length; ++i)
        output[i] = reversed[length - i - 1];
    output[length] = '\0';
    return length;
}

bool appendDecodedQzssNumber(DecodedQzssMessages &messages, const char *name, uint64_t value)
{
    char line[80];
    const size_t nameLength = std::strlen(name);
    if (nameLength + 1 >= sizeof(line))
        return false;
    std::memcpy(line, name, nameLength);
    line[nameLength] = '=';
    if (!formatUnsignedDecimal(line + nameLength + 1, sizeof(line) - nameLength - 1, value))
        return false;
    return appendDecodedQzssLine(messages, line);
}

bool appendDecodedQzssValue(DecodedQzssMessages &messages, const char *name, uint64_t value, const char *meaning)
{
    char line[meshtastic_Constants_DATA_PAYLOAD_LEN];
    char valueText[21];
    const size_t nameLength = std::strlen(name);
    const size_t valueLength = formatUnsignedDecimal(valueText, sizeof(valueText), value);
    if (nameLength + 1 >= sizeof(line) || !valueLength)
        return false;
    std::memcpy(line, name, nameLength);
    line[nameLength] = '=';
    size_t position = nameLength + 1;
    if (meaning) {
        const size_t meaningLength = std::strlen(meaning);
        if (position + meaningLength + valueLength + 3 > sizeof(line))
            return false;
        std::memcpy(line + position, meaning, meaningLength);
        position += meaningLength;
        line[position++] = '(';
    } else if (position + valueLength >= sizeof(line)) {
        return false;
    }
    std::memcpy(line + position, valueText, valueLength);
    position += valueLength;
    if (meaning)
        line[position++] = ')';
    line[position] = '\0';
    return appendDecodedQzssLine(messages, line);
}

bool appendDecodedQzssFixed(DecodedQzssMessages &messages, const char *name, int32_t scaledValue, uint8_t decimals,
                            const char *unit)
{
    static constexpr uint32_t scales[] = {1, 10, 100, 1000, 10000, 100000, 1000000};
    if (decimals >= sizeof(scales) / sizeof(scales[0]))
        return false;
    const int64_t signedValue = scaledValue;
    const uint64_t magnitude = signedValue < 0 ? static_cast<uint64_t>(-signedValue) : static_cast<uint64_t>(signedValue);
    const uint32_t scale = scales[decimals];
    char line[96];
    const size_t nameLength = std::strlen(name);
    if (nameLength + 1 >= sizeof(line))
        return false;
    std::memcpy(line, name, nameLength);
    size_t position = nameLength;
    line[position++] = '=';
    if (signedValue < 0) {
        if (position >= sizeof(line))
            return false;
        line[position++] = '-';
    }
    const size_t wholeLength = formatUnsignedDecimal(line + position, sizeof(line) - position, magnitude / scale);
    if (!wholeLength)
        return false;
    position += wholeLength;
    if (decimals) {
        if (position + decimals + 1 >= sizeof(line))
            return false;
        line[position++] = '.';
        uint32_t fraction = static_cast<uint32_t>(magnitude % scale);
        uint32_t divisor = scale / 10;
        for (uint8_t i = 0; i < decimals; ++i) {
            line[position++] = static_cast<char>('0' + fraction / divisor);
            fraction %= divisor;
            divisor /= 10;
        }
    }
    const size_t unitLength = std::strlen(unit);
    if (position + unitLength >= sizeof(line))
        return false;
    std::memcpy(line + position, unit, unitLength);
    position += unitLength;
    line[position] = '\0';
    return appendDecodedQzssLine(messages, line);
}

bool appendDecodedQzssHex(DecodedQzssMessages &messages, const char *name, uint32_t value, uint8_t digits)
{
    char line[48];
    static constexpr char hex[] = "0123456789ABCDEF";
    const size_t nameLength = std::strlen(name);
    size_t actualDigits = 1;
    for (uint32_t remaining = value; remaining >= 16; remaining >>= 4)
        ++actualDigits;
    const size_t hexLength = actualDigits > digits ? actualDigits : digits;
    if (nameLength + hexLength + 4 >= sizeof(line))
        return false;
    std::memcpy(line, name, nameLength);
    size_t position = nameLength;
    line[position++] = '=';
    line[position++] = '0';
    line[position++] = 'x';
    for (size_t i = 0; i < hexLength; ++i) {
        const size_t shift = (hexLength - i - 1) * 4;
        line[position++] = shift < 32 ? hex[(value >> shift) & 0xF] : '0';
    }
    line[position] = '\0';
    return appendDecodedQzssLine(messages, line);
}

bool appendDecodedQzssHex64(DecodedQzssMessages &messages, const char *name, uint64_t value)
{
    char line[64];
    static constexpr char hex[] = "0123456789ABCDEF";
    const size_t nameLength = std::strlen(name);
    if (nameLength + 20 >= sizeof(line))
        return false;
    std::memcpy(line, name, nameLength);
    size_t position = nameLength;
    line[position++] = '=';
    line[position++] = '0';
    line[position++] = 'x';
    for (int shift = 60; shift >= 0; shift -= 4)
        line[position++] = hex[(value >> shift) & 0xF];
    line[position] = '\0';
    return appendDecodedQzssLine(messages, line);
}

bool appendDecodedQzssBits(DecodedQzssMessages &messages, const uint8_t *frame, const char *name, uint16_t firstBit,
                            uint8_t bitCount)
{
    char line[meshtastic_Constants_DATA_PAYLOAD_LEN];
    const int prefix = std::snprintf(line, sizeof(line), "%s=", name);
    if (prefix < 0 || static_cast<size_t>(prefix) + bitCount >= sizeof(line))
        return false;
    for (uint8_t i = 0; i < bitCount; ++i)
        line[prefix + i] = getBit(frame, firstBit + i) ? '1' : '0';
    line[prefix + bitCount] = '\0';
    return appendDecodedQzssLine(messages, line);
}

bool findDcrReportEpoch(unsigned month, unsigned day, unsigned hour, unsigned minute, time_t &reportEpoch)
{
    const time_t now = static_cast<time_t>(getValidTime(RTCQualityFromNet));
    if (!now)
        return false;
    const struct tm *nowUtcValue = gmtime(&now);
    if (!nowUtcValue)
        return false;

    const struct tm nowUtc = *nowUtcValue;
    const int currentYear = nowUtc.tm_year;
    uint64_t closestDistance = UINT64_MAX;
    // MT43 omits the year, so use the date closest to the device's current time.
    for (int year = currentYear - 1; year <= currentYear + 1; ++year) {
        struct tm reportUtc = {};
        reportUtc.tm_year = year;
        reportUtc.tm_mon = static_cast<int>(month) - 1;
        reportUtc.tm_mday = static_cast<int>(day);
        reportUtc.tm_hour = static_cast<int>(hour);
        reportUtc.tm_min = static_cast<int>(minute);
        const time_t candidate = gm_mktime(&reportUtc);
        const struct tm *normalized = gmtime(&candidate);
        if (!normalized || normalized->tm_year != year || normalized->tm_mon != static_cast<int>(month) - 1 ||
            normalized->tm_mday != static_cast<int>(day))
            continue;

        const uint64_t distance =
            candidate > now ? static_cast<uint64_t>(candidate - now) : static_cast<uint64_t>(now - candidate);
        if (distance < closestDistance) {
            closestDistance = distance;
            reportEpoch = candidate;
        }
    }
    return reportEpoch != 0;
}

bool formatDcrLocalTime(time_t timestamp, char *output, size_t capacity,
                        const char *format = "%m月%d日 %H:%M")
{
    const struct tm *localTimeValue = localtime(&timestamp);
    return localTimeValue && strftime(output, capacity, format, localTimeValue) != 0;
}

bool formatDcxOnsetLocalTime(uint32_t onsetWeek, uint32_t onsetTimeOfWeek, char *output, size_t capacity)
{
    if (onsetWeek > 1 || onsetTimeOfWeek == 0 || onsetTimeOfWeek > 10080)
        return false;
    const time_t now = static_cast<time_t>(getValidTime(RTCQualityFromNet));
    if (!now)
        return false;
    const struct tm *nowUtcValue = gmtime(&now);
    if (!nowUtcValue)
        return false;
    struct tm weekStart = *nowUtcValue;
    weekStart.tm_mday -= (weekStart.tm_wday + 6) % 7;
    weekStart.tm_hour = 0;
    weekStart.tm_min = 0;
    weekStart.tm_sec = 0;
    const time_t currentWeekStart = gm_mktime(&weekStart);
    const time_t onsetEpoch = currentWeekStart + static_cast<time_t>(onsetWeek * 7 * SEC_PER_DAY +
                                                                     (onsetTimeOfWeek - 1) * SEC_PER_MIN);
    return formatDcrJapaneseTime(onsetEpoch, output, capacity);
}

void formatDcxOnsetDescription(uint32_t onsetWeek, uint32_t onsetTimeOfWeek, char *output, size_t capacity)
{
    static const char *const weekdays[] = {"月", "火", "水", "木", "金", "土", "日"};
    if (onsetTimeOfWeek == 0) {
        std::snprintf(output, capacity, "未使用");
    } else if (onsetTimeOfWeek <= 10080) {
        const uint32_t minuteOfWeek = onsetTimeOfWeek - 1;
        const uint32_t weekday = minuteOfWeek / 1440;
        const uint32_t minuteOfDay = minuteOfWeek % 1440;
        if (!formatDcxOnsetLocalTime(onsetWeek, onsetTimeOfWeek, output, capacity))
            std::snprintf(output, capacity, "%s%s曜 %02u:%02u UTC", onsetWeek ? "来週" : "今週", weekdays[weekday],
                          static_cast<unsigned>(minuteOfDay / 60), static_cast<unsigned>(minuteOfDay % 60));
    } else {
        std::snprintf(output, capacity, "未使用コード");
    }
}

time_t findDcrEventEpoch(time_t reportEpoch, unsigned day, unsigned hour, unsigned minute)
{
    const struct tm *reportUtcValue = gmtime(&reportEpoch);
    if (!reportUtcValue)
        return 0;
    const struct tm reportUtc = *reportUtcValue;
    time_t eventEpoch = 0;
    uint64_t closestDistance = UINT64_MAX;
    // The event fields omit month and year, so choose the matching date nearest
    // the report time.
    for (int monthOffset = -1; monthOffset <= 1; ++monthOffset) {
        struct tm monthStart = reportUtc;
        monthStart.tm_mday = 1;
        monthStart.tm_mon += monthOffset;
        monthStart.tm_hour = 0;
        monthStart.tm_min = 0;
        monthStart.tm_sec = 0;
        const time_t monthEpoch = gm_mktime(&monthStart);
        const struct tm *monthUtcValue = gmtime(&monthEpoch);
        if (!monthUtcValue)
            continue;
        const struct tm monthUtc = *monthUtcValue;

        struct tm candidateTime = monthUtc;
        candidateTime.tm_mday = static_cast<int>(day);
        candidateTime.tm_hour = static_cast<int>(hour);
        candidateTime.tm_min = static_cast<int>(minute);
        candidateTime.tm_sec = 0;
        const time_t candidate = gm_mktime(&candidateTime);
        const struct tm *normalizedValue = gmtime(&candidate);
        if (!normalizedValue || normalizedValue->tm_year != monthUtc.tm_year ||
            normalizedValue->tm_mon != monthUtc.tm_mon || normalizedValue->tm_mday != static_cast<int>(day))
            continue;

        const uint64_t distance = candidate > reportEpoch ? static_cast<uint64_t>(candidate - reportEpoch)
                                                          : static_cast<uint64_t>(reportEpoch - candidate);
        if (distance < closestDistance) {
            closestDistance = distance;
            eventEpoch = candidate;
        }
    }
    return eventEpoch;
}

using DcrCode = QzssDcrCodeTables::Id;

constexpr size_t DCR_CHAT_CAPACITY =
#if HAS_SCREEN || defined(MESHTASTIC_INCLUDE_NICHE_GRAPHICS)
    MAX_MESSAGE_SIZE;
#else
    meshtastic_Constants_DATA_PAYLOAD_LEN;
#endif
static_assert(DCR_CHAT_CAPACITY <= meshtastic_Constants_DATA_PAYLOAD_LEN);
constexpr size_t DCR_CHAT_PART_LIMIT = 200;
constexpr size_t DCR_CHAT_PART_NUMBER_RESERVE = sizeof("(FFFF 99/99)") - 1;
static_assert(MAX_DECODED_QZSS_MESSAGES <= 99);

struct DcrChatBlock {
    std::string text;
    bool target = false;
    bool instruction = false;
    bool gapBefore = false;
};

class DcrChat
{
  public:
    DcrChat(DecodedQzssMessages &messages, std::string_view header, std::string_view time = {},
            std::string_view status = {}, std::string_view title = {}, bool archive = false)
        : messages(messages), header(header), time(time), status(status), title(title), archive(archive)
    {
        messages.count = 0;
    }

    size_t bodyCapacity() const { return DCR_CHAT_PART_LIMIT - DCR_CHAT_PART_NUMBER_RESERVE - 2; }

    template <typename... Args> bool append(const char *format, Args... args)
    {
        char line[2048];
        const int length = std::snprintf(line, sizeof(line), format, args...);
        return length >= 0 && static_cast<size_t>(length) < sizeof(line) &&
               appendBlock(std::string_view(line, static_cast<size_t>(length)));
    }

    bool appendBlock(std::string_view text, bool target = false, bool instruction = false, bool gapBefore = false)
    {
        if (text.empty())
            return true;
        for (auto &block : blocks) {
            if (block.text == text) {
                block.target |= target;
                block.instruction |= instruction;
                block.gapBefore |= gapBefore;
                return true;
            }
        }
        blocks.push_back({std::string(text), target, instruction, gapBefore});
        return true;
    }

    bool appendTarget(std::string_view text) { return appendBlock(text, true); }
    bool appendInstruction(std::string_view text) { return appendBlock(text, false, true); }

    bool appendText(std::string_view text)
    {
        while (!text.empty()) {
            const size_t end = text.find('\n');
            auto line = text.substr(0, end);
            if (!line.empty() && line.back() == '\r')
                line.remove_suffix(1);
            while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
                line.remove_prefix(1);
            while (!line.empty() && (line.back() == ' ' || line.back() == '\t'))
                line.remove_suffix(1);
            if (!line.empty() && !appendBlock(line))
                return false;
            if (end == text.npos)
                break;
            text.remove_prefix(end + 1);
        }
        return true;
    }

    bool paragraphBreak() { return true; }
    bool headerBreak() { return true; }

    bool finish()
    {
        std::string complete(header);
        bool previousTarget = false;
        bool previousInstruction = false;
        std::string body;
        for (const auto &block : blocks) {
            if (!body.empty()) {
                const bool paragraph = block.target || previousTarget || block.gapBefore ||
                                       (previousInstruction && !block.instruction);
                body.append(paragraph ? "\n\n" : "\n");
            }
            body.append(block.text);
            previousTarget = block.target;
            previousInstruction = block.instruction;
        }
        if (!blocks.empty()) {
            complete.append("\n\n");
            complete.append(body);
        }

        const size_t partLimit = std::min(DCR_CHAT_PART_LIMIT, DCR_CHAT_CAPACITY - messages.tailReserve);
        if (complete.size() <= partLimit)
            return storeParts({complete});

        const std::string id = messageId();
        unsigned numberDigits = 1;
        std::vector<std::string> bodies;
        for (;;) {
            const std::string largest(numberDigits, '9');
            const std::string firstMarker = "(" + id + " 1/" + largest + ")";
            const std::string continuationMarker = "(" + id + " " + largest + "/" + largest + ")";
            const std::string firstPrefix = std::string(header) + "\n\n" + firstMarker + "\n";
            const std::string continuationPrefix = continuationMarker + "\n";
            if (firstPrefix.size() + 4 > partLimit || continuationPrefix.size() + 4 > partLimit)
                return false;
            const size_t firstRoom = partLimit - firstPrefix.size();
            const size_t continuationRoom = partLimit - continuationPrefix.size();

            bodies.clear();
            std::string current;
            previousTarget = false;
            previousInstruction = false;
            std::deque<DcrChatBlock> queue(blocks.begin(), blocks.end());
            while (!queue.empty()) {
                auto item = std::move(queue.front());
                queue.pop_front();
                const size_t room = bodies.empty() ? firstRoom : continuationRoom;
                const bool paragraph = item.target || previousTarget || item.gapBefore ||
                                       (previousInstruction && !item.instruction);
                const std::string separator = current.empty() ? "" : paragraph ? "\n\n" : "\n";
                const std::string next = current + separator + item.text;
                if (next.size() <= room) {
                    current = next;
                    previousTarget = item.target;
                    previousInstruction = item.instruction;
                } else if (!current.empty()) {
                    bodies.push_back(std::move(current));
                    current.clear();
                    previousTarget = false;
                    previousInstruction = false;
                    queue.push_front(std::move(item));
                } else {
                    auto chunks = splitLongBlock(item.text, room, item.target);
                    if (chunks.empty())
                        return false;
                    bodies.push_back(std::move(chunks.front()));
                    if (chunks.size() > 1) {
                        DcrChatBlock remainder = item;
                        remainder.text.clear();
                        const char *separator = item.text.find('\n') != item.text.npos ? "\n" : "";
                        for (size_t i = 1; i < chunks.size(); ++i) {
                            if (!remainder.text.empty())
                                remainder.text.append(separator);
                            remainder.text.append(chunks[i]);
                        }
                        queue.push_front(std::move(remainder));
                    }
                    previousTarget = false;
                    previousInstruction = false;
                }
            }
            if (!current.empty())
                bodies.push_back(std::move(current));
            if (bodies.empty() || bodies.size() > MAX_DECODED_QZSS_MESSAGES)
                return false;
            if (std::to_string(bodies.size()).size() <= numberDigits)
                break;
            ++numberDigits;
        }

        std::vector<std::string> parts;
        parts.reserve(bodies.size());
        for (size_t i = 0; i < bodies.size(); ++i) {
            char marker[24];
            const int length = std::snprintf(marker, sizeof(marker), "(%s %u/%u)\n", id.c_str(),
                                             static_cast<unsigned>(i + 1), static_cast<unsigned>(bodies.size()));
            if (length < 0 || static_cast<size_t>(length) >= sizeof(marker))
                return false;
            std::string part;
            if (!i) {
                part.assign(header);
                part.append("\n\n");
            }
            part.append(marker, static_cast<size_t>(length));
            part.append(bodies[i]);
            if (part.size() > partLimit)
                return false;
            parts.push_back(std::move(part));
        }
        return storeParts(parts);
    }

  private:
    static bool isBoundary(std::string_view character, bool allowNakaguro)
    {
        return character == "／" || character == "　" || character == " " || (allowNakaguro && character == "・");
    }

    static bool isPunctuation(std::string_view character)
    {
        constexpr std::string_view punctuation[] = {"、", "。", "，", "．", "・", "：", "；", "？", "！", "）",
                                                    "」", "』", "】", "〕", "〉", "》"};
        return std::find(std::begin(punctuation), std::end(punctuation), character) != std::end(punctuation);
    }

    static size_t nextCharacter(std::string_view text, size_t at)
    {
        if (at >= text.size())
            return text.size();
        const uint8_t lead = static_cast<uint8_t>(text[at]);
        const size_t length = (lead & 0x80) == 0 ? 1 : (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : 4;
        return std::min(text.size(), at + length);
    }

    static std::vector<std::string> splitLongBlock(std::string_view text, size_t room, bool target)
    {
        std::vector<std::string> chunks;
        if (text.empty() || !room)
            return chunks;
        if (text.size() <= room) {
            chunks.emplace_back(text);
            return chunks;
        }
        if (text.find('\n') != text.npos) {
            std::string current;
            while (!text.empty()) {
                const size_t end = text.find('\n');
                const auto line = text.substr(0, end);
                const std::string joined = current.empty() ? std::string(line) : current + "\n" + std::string(line);
                if (joined.size() <= room) {
                    current = joined;
                } else {
                    if (!current.empty()) {
                        chunks.push_back(std::move(current));
                        current.clear();
                    }
                    auto lineChunks = splitLongBlock(line, room, target);
                    if (lineChunks.empty())
                        return {};
                    for (size_t i = 0; i + 1 < lineChunks.size(); ++i)
                        chunks.push_back(std::move(lineChunks[i]));
                    current = std::move(lineChunks.back());
                }
                if (end == text.npos)
                    break;
                text.remove_prefix(end + 1);
            }
            if (!current.empty())
                chunks.push_back(std::move(current));
            return chunks;
        }

        const bool allowNakaguro = target || text.starts_with("対象 ") || text.starts_with("震度") ||
                                  text.starts_with("予報 ");
        while (text.size() > room) {
            size_t at = 0;
            size_t end = 0;
            size_t boundary = 0;
            while (at < text.size()) {
                const size_t next = nextCharacter(text, at);
                if (next > room)
                    break;
                end = next;
                if (isBoundary(text.substr(at, next - at), allowNakaguro))
                    boundary = end;
                at = next;
            }
            size_t cut = boundary ? boundary : end;
            if (!cut)
                return {};
            for (;;) {
                const size_t next = nextCharacter(text, cut);
                if (!isPunctuation(text.substr(cut, next - cut)))
                    break;
                size_t previous = cut - 1;
                while (previous && (static_cast<uint8_t>(text[previous]) & 0xC0) == 0x80)
                    --previous;
                cut = previous;
                if (!cut)
                    return {};
            }
            chunks.emplace_back(text.substr(0, cut));
            text.remove_prefix(cut);
        }
        if (!text.empty())
            chunks.emplace_back(text);
        return chunks;
    }

    static void appendJsonString(SHA256 &hash, std::string_view text)
    {
        static constexpr char hex[] = "0123456789abcdef";
        hash.update("\"", 1);
        for (unsigned char value : text) {
            char escaped[6];
            size_t length = 1;
            if (value == '"' || value == '\\') {
                escaped[0] = '\\';
                escaped[1] = static_cast<char>(value);
                length = 2;
            } else if (value == '\b' || value == '\f' || value == '\n' || value == '\r' || value == '\t') {
                escaped[0] = '\\';
                escaped[1] = value == '\b' ? 'b' : value == '\f' ? 'f' : value == '\n' ? 'n' : value == '\r' ? 'r' : 't';
                length = 2;
            } else if (value < 0x20) {
                escaped[0] = '\\';
                escaped[1] = 'u';
                escaped[2] = '0';
                escaped[3] = '0';
                escaped[4] = hex[value >> 4];
                escaped[5] = hex[value & 0x0f];
                length = 6;
            } else {
                escaped[0] = static_cast<char>(value);
            }
            hash.update(escaped, length);
        }
        hash.update("\"", 1);
    }

    std::string messageId() const
    {
        SHA256 hash;
        hash.reset();
        hash.update("[", 1);
        if (archive)
            hash.update("null", 4);
        else
            appendJsonString(hash, time);
        const char *archiveValue = archive ? ",true," : ",false,";
        hash.update(archiveValue, std::strlen(archiveValue));
        appendJsonString(hash, status);
        hash.update(",", 1);
        appendJsonString(hash, title);
        hash.update(",[", 2);
        for (size_t i = 0; i < blocks.size(); ++i) {
            if (i)
                hash.update(",", 1);
            appendJsonString(hash, blocks[i].text);
        }
        hash.update("]]", 2);
        uint8_t digest[SHA256::HASH_SIZE];
        hash.finalize(digest, sizeof(digest));
        static constexpr char hex[] = "0123456789ABCDEF";
        char id[5] = {hex[digest[0] >> 4], hex[digest[0] & 0x0f], hex[digest[1] >> 4], hex[digest[1] & 0x0f], '\0'};
        return id;
    }

    bool storeParts(const std::vector<std::string> &parts)
    {
        if (parts.empty() || parts.size() > MAX_DECODED_QZSS_MESSAGES)
            return false;
        messages.count = static_cast<uint8_t>(parts.size());
        for (size_t i = 0; i < parts.size(); ++i) {
            if (parts[i].size() >= DCR_CHAT_CAPACITY)
                return false;
            std::memcpy(messages.text[i], parts[i].data(), parts[i].size());
            messages.text[i][parts[i].size()] = '\0';
            messages.length[i] = static_cast<uint16_t>(parts[i].size());
        }
        return true;
    }

    DecodedQzssMessages &messages;
    std::string_view header;
    std::string_view time;
    std::string_view status;
    std::string_view title;
    bool archive;
    std::vector<DcrChatBlock> blocks;
};

const char *dcrName(DcrCode table, uint64_t code, const char *fallback)
{
    const char *name = QzssDcrCodeTables::lookup(table, code, nullptr, 0);
    return name ? name : fallback;
}

std::string dcrCodeName(DcrCode table, uint64_t code)
{
    if (const char *name = dcrName(table, code, nullptr))
        return name;
    return "コード " + std::to_string(code);
}

const char *dcrComment(uint32_t code, char *unknownBuffer, size_t unknownBufferSize);

bool appendDcrNotifications(DcrChat &chat, const uint8_t *frame, bool tsunamiCleared = false,
                            uint32_t tsunamiWarning = 0)
{
    std::vector<std::string> seen;
    char commentBuffer[128];
    for (unsigned i = 0; i < 3; ++i) {
        const uint32_t code = getBits(frame, 53 + i * 9, 9);
        if (!code || (tsunamiCleared && code != 103))
            continue;
        const char *text = dcrComment(code, commentBuffer, sizeof(commentBuffer));
        if (std::find(seen.begin(), seen.end(), text) != seen.end())
            continue;
        seen.emplace_back(text);
        if (tsunamiWarning && code >= 121 && code <= 124) {
            const char *tag = code == 121   ? "＜大津波警報＞"
                              : code == 122 ? "＜津波警報＞"
                              : code == 123 ? "＜津波注意報＞"
                                            : "＜津波予報＞";
            std::string taggedText(tag);
            taggedText.append(text);
            if (!chat.appendInstruction(taggedText))
                return false;
        } else if (!chat.appendInstruction(text)) {
            return false;
        }
    }
    return true;
}

template <typename Select>
bool appendDcrRegions(DcrChat &chat, const char *prefix, DcrCode table, unsigned count, Select select, bool target = false,
                      std::string_view separator = "・")
{
    if (target && table == DcrCode::EewForecastRegion) {
        unsigned selected = 0;
        for (unsigned i = 0; i < count; ++i)
            selected += select(i) != 0;
        if (selected == 47)
            return chat.appendTarget("全国");
    }
    std::string line(prefix);
    std::vector<uint64_t> seen;
    for (unsigned i = 0; i < count; ++i) {
        const uint64_t code = select(i);
        if (!code)
            continue;
        if (std::find(seen.begin(), seen.end(), code) != seen.end())
            continue;
        seen.push_back(code);
        if (line.size() > std::strlen(prefix))
            line.append(separator);
        if (const char *name = dcrName(table, code, nullptr))
            line.append(name);
        else
            line.append("コード ").append(std::to_string(code));
    }
    if (line.size() == std::strlen(prefix))
        return true;
    return target ? chat.appendTarget(line) : chat.appendBlock(line);
}

const char *dcrComment(uint32_t code, char *unknownBuffer, size_t unknownBufferSize)
{
    switch (code) {
    case 101:
        return "今後、若干の海面変動のおそれ。";
    case 102:
        return "若干の海面変動あり。被害のおそれなし。";
    case 103:
        return "海面変動が続く見込み。";
    case 104:
    case 213:
        return "海面変動が続く見込み。海水浴・磯釣り注意。";
    case 105:
    case 214:
        return "海面変動が続く見込み。磯釣り等に注意。";
    case 107:
        return "現在、津波警報・注意報の発表なし。";
    case 109:
        return "満潮と重なると津波が高くなる。厳重警戒。";
    case 110:
        return "満潮と重なると津波が高くなる。十分注意。";
    case 111:
        return "場所により予想を超える津波到達のおそれ。";
    case 112:
        return "津波がさらに高くなる可能性。";
    case 113:
        return "沖合観測から津波到達を推定。";
    case 114:
        return "津波の最大波まで数時間かかることがあります。";
    case 115:
        return "沖合で津波観測。沿岸ではさらに高い津波のおそれ。";
    case 121:
        return "甚大な被害が発生。直ちに避難、解除まで離れない。津波は繰り返し襲来。";
    case 122:
        return "被害が発生。直ちに高台等へ避難、解除まで離れない。津波は繰り返し襲来。";
    case 123:
        return "海中・海岸は危険。海から上がり、解除まで近づかない。";
    case 124:
        return "若干の海面変動。被害のおそれなし。";
    case 131:
        return "沿岸・川沿いは直ちに避難。警報解除まで戻らない。";
    case 132:
        return "場所により予想を超える高さの津波のおそれ。";
    case 141:
        return "東日本大震災級の津波が来襲。";
    case 142:
        return "沖合で高い津波。大津波・津波警報に切替。";
    case 143:
        return "沖合で高い津波。大津波・津波警報を変更。";
    case 144:
        return "沖合で高い津波を観測。大津波警報に切替。";
    case 145:
        return "沖合で高い津波を観測。大津波警報を変更。";
    case 146:
        return "沖合で高い津波を観測。津波警報に切替。";
    case 147:
        return "沖合で高い津波を観測。津波警報を変更。";
    case 148:
        return "沖合で高い津波。津波予想を変更。";
    case 150:
        return "南海トラフ地震臨時情報発表中。";
    case 201:
        return "強い揺れに警戒。";
    case 211:
        return "津波警報等を発表中。";
    case 212:
        return "日本沿岸で若干の海面変動のおそれ。被害の心配なし。";
    case 215:
        return "この地震による津波の心配なし。";
    case 216:
        return "震源が海底なら津波のおそれ。";
    case 217:
        return "今後の情報に注意。";
    case 221:
        return "太平洋広域で津波のおそれ。";
    case 222:
        return "太平洋で津波のおそれ。";
    case 223:
        return "北西太平洋で津波のおそれ。";
    case 224:
        return "インド洋広域で津波のおそれ。";
    case 225:
        return "インド洋で津波のおそれ。";
    case 226:
        return "震源近傍で津波のおそれ。";
    case 227:
        return "震源付近で小さな津波のおそれ。被害の心配なし。";
    case 228:
        return "この規模で震源が浅い海域の場合、津波のおそれ。";
    case 229:
        return "日本への津波は調査中。";
    case 230:
        return "日本への津波影響なし。";
    case 241:
        return "緊急地震速報を発表中。";
    case 242:
        return "緊急地震速報発表済み。観測最大震度2。";
    case 243:
        return "緊急地震速報発表済み。観測最大震度1。";
    case 244:
        return "緊急地震速報発表済み。震度1以上の観測なし。";
    case 245:
        return "緊急地震速報発表済み。強い揺れの観測なし。";
    default:
        if (const char *name = dcrName(DcrCode::NotificationOnDisasterPrevention, code, nullptr))
            return name;
        std::snprintf(unknownBuffer, unknownBufferSize, "コード %u", static_cast<unsigned>(code));
        return unknownBuffer;
    }
}

bool appendDcrComments(DcrChat &chat, const uint8_t *frame, bool warningEnded)
{
    const char *comments[3] = {};
    char unknownComments[3][64] = {};
    const char *evacuation = nullptr;
    for (unsigned i = 0; i < 3; ++i) {
        const uint32_t code = getBits(frame, 53 + i * 9, 9);
        if (code == 121 || code == 122)
            evacuation = warningEnded
                             ? nullptr
                             : dcrComment(code, unknownComments[i], sizeof(unknownComments[i]));
        else if (code && !(warningEnded && code == 149))
            comments[i] = dcrComment(code, unknownComments[i], sizeof(unknownComments[i]));
    }
    if (evacuation && !chat.appendInstruction(evacuation))
        return false;
    for (unsigned i = 0; i < 3; ++i) {
        const char *comment = comments[i];
        if (!comment || (evacuation && std::strcmp(comment, "ただちに避難してください。") == 0) ||
            (i > 0 && comments[0] && std::strcmp(comment, comments[0]) == 0) ||
            (i > 1 && comments[1] && std::strcmp(comment, comments[1]) == 0))
            continue;
        if (!chat.appendInstruction(comment))
            return false;
    }
    return true;
}

time_t dcrEventTime(const uint8_t *frame, unsigned firstBit, time_t issued, char *out, size_t capacity)
{
    const unsigned day = getBits(frame, firstBit, 5);
    const unsigned hour = getBits(frame, firstBit + 5, 5);
    const unsigned minute = getBits(frame, firstBit + 10, 6);
    *out = '\0';
    if (!day || hour > 23 || minute > 59)
        return 0;
    time_t reference = issued ? issued : static_cast<time_t>(getValidTime(RTCQualityFromNet));
    if (!reference)
        reference = time(nullptr);
    const time_t event = findDcrEventEpoch(reference, day, hour, minute);
    if (event && formatDcrJapaneseTime(event, out, capacity))
        return event;
    return 0;
}

bool formatDcrCoordinates(const uint8_t *frame, unsigned bit, char *out, size_t capacity)
{
    const unsigned latDegrees = getBits(frame, bit + 1, 7);
    const unsigned latMinutes = getBits(frame, bit + 8, 6);
    const unsigned latSeconds = getBits(frame, bit + 14, 6);
    const unsigned lonDegrees = getBits(frame, bit + 21, 8);
    const unsigned lonMinutes = getBits(frame, bit + 29, 6);
    const unsigned lonSeconds = getBits(frame, bit + 35, 6);
    if (latDegrees >= 90 || lonDegrees >= 180 || latMinutes >= 60 || lonMinutes >= 60 || latSeconds >= 60 || lonSeconds >= 60)
        return false;
    const unsigned lat = (latDegrees * 3600 + latMinutes * 60 + latSeconds + 18) / 36;
    const unsigned lon = (lonDegrees * 3600 + lonMinutes * 60 + lonSeconds + 18) / 36;
    std::snprintf(out, capacity, "%s%u.%02u° %s%u.%02u°", getBit(frame, bit) ? "南緯" : "北緯", lat / 100, lat % 100,
                  getBit(frame, bit + 20) ? "西経" : "東経", lon / 100, lon % 100);
    return true;
}

bool formatDcrCoordinatesDecimal(const uint8_t *frame, unsigned bit, char *out, size_t capacity)
{
    const unsigned latitudeDegrees = getBits(frame, bit + 1, 7);
    const unsigned latitudeMinutes = getBits(frame, bit + 8, 6);
    const unsigned latitudeSeconds = getBits(frame, bit + 14, 6);
    const unsigned longitudeDegrees = getBits(frame, bit + 21, 8);
    const unsigned longitudeMinutes = getBits(frame, bit + 29, 6);
    const unsigned longitudeSeconds = getBits(frame, bit + 35, 6);
    if (latitudeDegrees > 90 || longitudeDegrees > 180 || latitudeMinutes >= 60 || longitudeMinutes >= 60 ||
        latitudeSeconds >= 60 || longitudeSeconds >= 60)
        return false;
    const auto microdegrees = [](unsigned degrees, unsigned minutes, unsigned seconds) {
        const uint64_t totalSeconds = static_cast<uint64_t>(degrees) * 3600 + minutes * 60 + seconds;
        return static_cast<uint32_t>((totalSeconds * 1000000 + 1800) / 3600);
    };
    const int32_t latitude = static_cast<int32_t>(microdegrees(latitudeDegrees, latitudeMinutes, latitudeSeconds)) *
                             (getBit(frame, bit) ? -1 : 1);
    const int32_t longitude = static_cast<int32_t>(microdegrees(longitudeDegrees, longitudeMinutes, longitudeSeconds)) *
                              (getBit(frame, bit + 20) ? -1 : 1);
    const auto decimal = [](int32_t value, char *text, size_t size) {
        const uint32_t magnitude = static_cast<uint32_t>(value < 0 ? -static_cast<int64_t>(value) : value);
        const int length = std::snprintf(text, size, "%s%u.%06u", value < 0 ? "-" : "", magnitude / 1000000,
                                         magnitude % 1000000);
        return length > 0 && static_cast<size_t>(length) < size;
    };
    char lat[20];
    char lon[20];
    if (!decimal(latitude, lat, sizeof(lat)) || !decimal(longitude, lon, sizeof(lon)))
        return false;
    const int length = std::snprintf(out, capacity, "%s,%s", lat, lon);
    return length > 0 && static_cast<size_t>(length) < capacity;
}

bool appendDcrEarthquake(DcrChat &chat, const uint8_t *frame, uint32_t hazard, time_t issued, bool cancelled)
{
    if (hazard == 1) {
        const uint32_t intensityLower = getBits(frame, 122, 4);
        const uint32_t intensityUpper = getBits(frame, 126, 4);
        if (!appendDcrRegions(chat, "", DcrCode::EewForecastRegion, 80,
                              [&](unsigned i) { return getBit(frame, 130 + i) ? i + 1 : 0; }, true))
            return false;
        const std::string epicenter = dcrCodeName(DcrCode::EpicenterAndHypocenter, getBits(frame, 112, 10));
        const uint32_t magnitudeCode = getBits(frame, 105, 7);
        const uint32_t depthCode = getBits(frame, 96, 9);
        const char *magnitudeValue = dcrName(DcrCode::EewMagnitude, magnitudeCode, nullptr);
        const char *depthValue = dcrName(DcrCode::DepthOfHypocenter, depthCode, nullptr);
        const std::string magnitude = magnitudeValue ? std::string("M") + magnitudeValue
                                                     : "コード " + std::to_string(magnitudeCode);
        const std::string depth = depthValue ? depthValue : "コード " + std::to_string(depthCode);
        if (!chat.append("震源 %s", epicenter.c_str()) ||
            !chat.append("規模 %s / 深さ %s", magnitude.c_str(), depth.c_str()))
            return false;
        if (!cancelled) {
            const char *lowerValue = dcrName(DcrCode::SeismicIntensityLowerLimit, intensityLower, nullptr);
            const char *upperValue = dcrName(DcrCode::SeismicIntensityUpperLimit, intensityUpper, nullptr);
            char lowerCode[24];
            char upperCode[24];
            if (!lowerValue) {
                std::snprintf(lowerCode, sizeof(lowerCode), "コード %u", static_cast<unsigned>(intensityLower));
                lowerValue = lowerCode;
            }
            if (!upperValue) {
                std::snprintf(upperCode, sizeof(upperCode), "コード %u", static_cast<unsigned>(intensityUpper));
                upperValue = upperCode;
            }
            const char *lower = lowerValue;
            const char *upper = upperValue;
            std::string intensity;
            if (lower[0]) {
                intensity = lower;
                if (intensity.starts_with("震度"))
                    intensity = "震度 " + intensity.substr(std::strlen("震度"));
            }
            if (upper[0]) {
                if (intensity.empty()) {
                    intensity = upper;
                } else if (intensityUpper == 11 || std::strcmp(upper, "〜程度以上") == 0) {
                    intensity.append("以上");
                } else if (std::strncmp(upper, "〜", std::strlen("〜")) == 0) {
                    intensity.append(upper);
                } else {
                    intensity.append("〜");
                    intensity.append(std::strncmp(upper, "震度", std::strlen("震度")) == 0
                                         ? upper + std::strlen("震度")
                                         : upper);
                }
            }
            if (!intensity.empty() && !chat.append("%s", intensity.c_str()))
                return false;
            const uint32_t motionLowerCode = getBits(frame, 47, 3);
            const uint32_t motionUpperCode = getBits(frame, 50, 3);
            const std::string motionLower = dcrCodeName(DcrCode::LongPeriodGroundMotionLowerLimit, motionLowerCode);
            const std::string motionUpper = dcrCodeName(DcrCode::LongPeriodGroundMotionUpperLimit, motionUpperCode);
            if (motionLowerCode && motionLower != "該当情報なし") {
                std::string motion = motionLower;
                constexpr std::string_view motionPrefix = "長周期地震動階級";
                if (motion.starts_with(motionPrefix))
                    motion = std::string(motionPrefix) + " " + motion.substr(motionPrefix.size());
                if (motionUpperCode && motionUpper != "該当情報なし") {
                    if (motionUpperCode == 6 || motionUpper == "〜程度以上") {
                        motion.append("以上");
                    } else if (motionUpper.starts_with("〜")) {
                        motion.append(motionUpper);
                    } else {
                        const std::string_view upperValue = motionUpper.starts_with(motionPrefix)
                                                                ? std::string_view(motionUpper).substr(motionPrefix.size())
                                                                : std::string_view(motionUpper);
                        motion.append("〜").append(upperValue);
                    }
                }
                if (!chat.append("%s", motion.c_str()))
                    return false;
            }
        }
        char occurrence[32];
        if (dcrEventTime(frame, 80, issued, occurrence, sizeof(occurrence)) && !chat.append("発生 %s", occurrence))
            return false;
        return true;
    }

    if (hazard == 3) {
        bool seen[8] = {};
        std::string regions;
        for (unsigned i = 0; i < 16; ++i) {
            const unsigned bit = 69 + i * 9;
            const uint32_t intensity = getBits(frame, bit, 3);
            if (intensity >= 8 || seen[intensity])
                continue;
            seen[intensity] = true;
            std::string group = "震度";
            group.append(dcrCodeName(DcrCode::SeismicIntensity, intensity));
            group.push_back(' ');
            bool firstRegion = true;
            std::vector<std::string> groupedRegions;
            for (unsigned j = 0; j < 16; ++j) {
                const unsigned regionBit = 69 + j * 9;
                if (getBits(frame, regionBit, 3) != intensity)
                    continue;
                const uint32_t regionCode = getBits(frame, regionBit + 3, 6);
                if (!regionCode)
                    continue;
                const std::string region = dcrCodeName(DcrCode::Prefecture, regionCode);
                if (std::find(groupedRegions.begin(), groupedRegions.end(), region) != groupedRegions.end())
                    continue;
                groupedRegions.push_back(region);
                if (!firstRegion)
                    group.append("・");
                group.append(region);
                firstRegion = false;
            }
            if (!firstRegion) {
                if (!regions.empty())
                    regions.push_back('\n');
                regions.append(group);
            }
        }
        if (!regions.empty() && !chat.appendTarget(regions))
            return false;
        char occurrence[32];
        if (dcrEventTime(frame, 53, issued, occurrence, sizeof(occurrence)) &&
            !chat.appendBlock(std::string("発生 ") + occurrence, false, false, true))
            return false;
        return true;
    }

    const uint32_t epicenterCode = getBits(frame, 112, 10);
    const std::string epicenter = dcrCodeName(DcrCode::EpicenterAndHypocenter, epicenterCode);
    const uint32_t magnitudeCode = getBits(frame, 105, 7);
    const uint32_t depthCode = getBits(frame, 96, 9);
    const char *magnitudeValue = dcrName(DcrCode::HypocenterMagnitude, magnitudeCode, nullptr);
    const char *depthValue = dcrName(DcrCode::DepthOfHypocenter, depthCode, nullptr);
    const std::string magnitude = magnitudeValue ? std::string("M") + magnitudeValue
                                                 : "コード " + std::to_string(magnitudeCode);
    const std::string depth = depthValue ? depthValue : "コード " + std::to_string(depthCode);
    if (!chat.append("震源 %s", epicenter.c_str()) ||
        !chat.append("規模 %s / 深さ %s", magnitude.c_str(), depth.c_str()))
        return false;
    if (hazard == 2) {
        char occurrence[32];
        if (dcrEventTime(frame, 80, issued, occurrence, sizeof(occurrence)) &&
            !chat.append("発生 %s", occurrence))
            return false;
        char coordinates[40];
        if (formatDcrCoordinatesDecimal(frame, 122, coordinates, sizeof(coordinates)) &&
            !chat.append("震源座標 %s", coordinates))
            return false;
    }
    return true;
}

const char *dcrTsunamiWarning(uint32_t code)
{
    return dcrName(DcrCode::TsunamiWarningCode, code, nullptr);
}

bool appendDcrTsunami(DcrChat &chat, const uint8_t *frame, uint32_t hazard, time_t issued, bool cancelled)
{
    (void)issued;
    const bool domestic = hazard == 5;
    const uint32_t warning = getBits(frame, 80, 4);
    const bool cleared = cancelled || (domestic && warning == 2);
    struct Forecast {
        std::string key;
        std::string region;
    };
    std::vector<Forecast> forecasts;
    for (unsigned i = 0; i < 5; ++i) {
        const unsigned bit = domestic ? 84 + i * 26 : 56 + i * 28;
        const unsigned heightWidth = domestic ? 4 : 9;
        const unsigned regionWidth = domestic ? 10 : 7;
        const uint32_t region = getBits(frame, bit + 12 + heightWidth, regionWidth);
        if (!region)
            continue;
        const char *name = dcrName(domestic ? DcrCode::TsunamiForecastRegion : DcrCode::CoastalRegion, region, nullptr);
        char fallbackRegion[32];
        if (!name) {
            std::snprintf(fallbackRegion, sizeof(fallbackRegion), "コード %u", static_cast<unsigned>(region));
            name = fallbackRegion;
        }
        const unsigned hour = getBits(frame, bit + 1, 5);
        const unsigned minute = getBits(frame, bit + 6, 6);
        const unsigned localHour = hour <= 23 ? (hour + 9) % 24 : 99;
        char timeText[8];
        if (localHour < 24 && minute <= 59)
            std::snprintf(timeText, sizeof(timeText), "%02u:%02u", localHour, minute);
        else
            std::snprintf(timeText, sizeof(timeText), "%s", domestic ? "不明" : "時刻不明");
        const uint32_t heightCode = getBits(frame, bit + 12, heightWidth);
        const char *height = dcrName(domestic ? DcrCode::TsunamiHeight : DcrCode::NorthwestPacificTsunamiHeight,
                                     heightCode, nullptr);
        char fallbackHeight[24];
        if (!height) {
            std::snprintf(fallbackHeight, sizeof(fallbackHeight), "コード %u", static_cast<unsigned>(heightCode));
            height = fallbackHeight;
        }
        std::string key;
        if (domestic)
            key = "🌊 到達 " + std::string(timeText) + "／高さ " + height;
        else
            key = "🌊 到達予想 " + std::string(timeText) + "／津波高 " + height;
        forecasts.push_back({std::move(key), name});
    }

    if (domestic) {
        if (!appendDcrNotifications(chat, frame, cleared, warning))
            return false;
        if (cleared) {
            std::string text = "☀ 警報解除";
            std::vector<std::string> regions;
            for (const auto &forecast : forecasts) {
                if (std::find(regions.begin(), regions.end(), forecast.region) == regions.end())
                    regions.push_back(forecast.region);
            }
            for (const auto &region : regions)
                text.append("\n").append(region);
            return chat.appendTarget(text);
        }
        struct ForecastGroup {
            std::string key;
            std::vector<std::string> regions;
        };
        std::vector<ForecastGroup> groups;
        for (const auto &forecast : forecasts) {
            auto group = std::find_if(groups.begin(), groups.end(), [&](const ForecastGroup &item) {
                return item.key == forecast.key;
            });
            if (group == groups.end()) {
                groups.push_back({forecast.key, {forecast.region}});
            } else if (std::find(group->regions.begin(), group->regions.end(), forecast.region) == group->regions.end()) {
                group->regions.push_back(forecast.region);
            }
        }
        for (const auto &group : groups) {
            std::string text = group.key;
            for (const auto &region : group.regions)
                text.append("\n").append(region);
            if (!chat.appendTarget(text))
                return false;
        }
        return true;
    }

    const uint32_t potential = getBits(frame, 53, 3);
    if (potential == 0) {
        if (!chat.append("津波発生の可能性なし"))
            return false;
    } else if (!chat.append("津波発生可能性 %s", dcrCodeName(DcrCode::TsunamigenicPotential, potential).c_str())) {
        return false;
    }
    struct ForecastGroup {
        std::string key;
        std::vector<std::string> regions;
    };
    std::vector<ForecastGroup> groups;
    for (const auto &forecast : forecasts) {
        auto group = std::find_if(groups.begin(), groups.end(), [&](const ForecastGroup &item) {
            return item.key == forecast.key;
        });
        if (group == groups.end())
            groups.push_back({forecast.key, {forecast.region}});
        else if (std::find(group->regions.begin(), group->regions.end(), forecast.region) == group->regions.end())
            group->regions.push_back(forecast.region);
    }
    for (const auto &group : groups) {
        std::string text = group.key;
        for (const auto &region : group.regions)
            text.append("\n").append(region);
        if (!chat.appendTarget(text))
            return false;
    }
    return true;
}

const char *dcrNankaiStatus(uint32_t code)
{
    if (code >= 1 && code <= 3)
        return "調査中";
    return dcrName(DcrCode::InformationSerialCode, code, "区分不明");
}

bool appendDcrNankai(DcrChat &chat, const uint8_t *frame, bool training)
{
    constexpr unsigned PAGE_BYTES = 18;
    constexpr unsigned MAX_PAGES = 63;
    struct NankaiPages {
        uint64_t key = 0;
        uint64_t received = 0;
        uint32_t started = 0;
        char text[MAX_PAGES][PAGE_BYTES];
    };
    static NankaiPages pending[2];
    NankaiPages &pages = pending[training ? 1 : 0];
    const unsigned page = getBits(frame, 201, 6);
    const unsigned total = getBits(frame, 207, 6);
    if (!page || page > total)
        return false;

    const uint64_t key = (getBits64(frame, 14, 43) << 6) | total;
    const bool first = pages.key != key || Throttle::hasElapsed(pages.started, SEC_PER_DAY * 1000);
    if (first) {
        pages.key = key;
        pages.received = 0;
        pages.started = Time::getMillis();
    }
    const uint64_t pageMask = uint64_t{1} << (page - 1);
    if (pages.received & pageMask)
        return false;
    pages.received |= pageMask;
    for (unsigned i = 0; i < PAGE_BYTES; ++i)
        pages.text[page - 1][i] = static_cast<char>(getBits(frame, 57 + i * 8, 8));
    if (pages.received != (uint64_t{1} << total) - 1)
        return false;

    static char text[MAX_PAGES * PAGE_BYTES + 1];
    size_t size = 0;
    for (unsigned i = 0; i < total; ++i) {
        const size_t bytes = strnlen(pages.text[i], PAGE_BYTES);
        std::memcpy(text + size, pages.text[i], bytes);
        size += bytes;
    }
    text[size] = '\0';
    sanitizeUtf8(text, sizeof(text));
    return chat.appendText(text);
}

bool appendDcrVolcano(DcrChat &chat, const uint8_t *frame, time_t issued, bool cancelled)
{
    (void)cancelled;
    const unsigned volcanoCode = getBits(frame, 76, 12);
    const unsigned warningCode = getBits(frame, 69, 7);
    const char *volcanoName = dcrName(DcrCode::VolcanoName, volcanoCode, nullptr);
    const char *warningText = dcrName(DcrCode::VolcanicWarningCode, warningCode, nullptr);
    const std::string volcano = volcanoName ? volcanoName : "コード " + std::to_string(volcanoCode);
    const std::string warning = warningText ? warningText : "コード " + std::to_string(warningCode);
    if (!chat.append("🌋 %s %s", volcano.c_str(), warning.c_str()))
        return false;
    if (!appendDcrRegions(chat, "", DcrCode::LocalGovernment, 5,
                          [&](unsigned i) { return getBits(frame, 88 + i * 23, 23); }, true, "\n"))
        return false;
    char activity[32];
    if (dcrEventTime(frame, 53, issued, activity, sizeof(activity)) &&
        !chat.append("%s 活動 %s", volcano.c_str(), activity))
        return false;
    return true;
}

bool appendDcrAshFall(DcrChat &chat, const uint8_t *frame, time_t issued, bool cancelled)
{
    (void)cancelled;
    struct Forecast {
        std::string heading;
        std::string region;
    };
    std::vector<Forecast> forecasts;
    for (unsigned i = 0; i < 4; ++i) {
        const unsigned bit = 83 + i * 29;
        const uint32_t region = getBits(frame, bit + 6, 23);
        if (!region)
            continue;
        const char *regionName = dcrName(DcrCode::LocalGovernment, region, nullptr);
        const std::string name = regionName ? regionName : "コード " + std::to_string(region);
        const unsigned hours = getBits(frame, bit, 3);
        const char *elapsedText = dcrName(DcrCode::ExpectedAshFallTime, hours, nullptr);
        const unsigned warningCode = getBits(frame, bit + 3, 3);
        const char *warningText = dcrName(DcrCode::AshFallWarningCode, warningCode, nullptr);
        const std::string elapsed = elapsedText ? elapsedText : "コード " + std::to_string(hours);
        const std::string warning = warningText ? warningText : "コード " + std::to_string(warningCode);
        forecasts.push_back({std::string("🌋 ") + elapsed + "後 " + warning, name});
    }
    struct ForecastGroup {
        std::string heading;
        std::vector<std::string> regions;
    };
    std::vector<ForecastGroup> groups;
    for (const auto &forecast : forecasts) {
        auto group = std::find_if(groups.begin(), groups.end(), [&](const ForecastGroup &item) {
            return item.heading == forecast.heading;
        });
        if (group == groups.end())
            groups.push_back({forecast.heading, {forecast.region}});
        else if (std::find(group->regions.begin(), group->regions.end(), forecast.region) == group->regions.end())
            group->regions.push_back(forecast.region);
    }
    for (const auto &group : groups) {
        std::string text = group.heading;
        for (const auto &region : group.regions)
            text.append("\n").append(region);
        if (!chat.appendTarget(text))
            return false;
    }
    char activity[32];
    if (dcrEventTime(frame, 53, issued, activity, sizeof(activity)) &&
        !chat.append("%s 活動 %s", dcrCodeName(DcrCode::VolcanoName, getBits(frame, 71, 12)).c_str(), activity))
        return false;
    return true;
}

struct DcrRegionalWarnings {
    unsigned firstBit;
    unsigned warningBits;
    unsigned regionBits;
    unsigned count;
    DcrCode warningTable;
    DcrCode regionTable;

    unsigned recordBit(unsigned i) const { return firstBit + i * (warningBits + regionBits); }
    uint32_t warning(const uint8_t *frame, unsigned i) const { return getBits(frame, recordBit(i), warningBits); }
    uint64_t region(const uint8_t *frame, unsigned i) const { return getBits64(frame, recordBit(i) + warningBits, regionBits); }
};

constexpr DcrRegionalWarnings DCR_WEATHER{
    56, 5, 19, 6, DcrCode::WeatherRelatedDisasterSubCategory, DcrCode::WeatherForecastRegion};
constexpr DcrRegionalWarnings DCR_FLOOD{53, 4, 40, 3, DcrCode::FloodWarningLevel, DcrCode::FloodForecastRegion};
constexpr unsigned DCR_MARINE_HAZARD = 14;
constexpr DcrRegionalWarnings DCR_MARINE{53, 5, 14, 8, DcrCode::MarineWarningCode, DcrCode::MarineForecastRegion};

bool dcrRegionalWarningsCleared(const uint8_t *frame, const DcrRegionalWarnings &layout, uint32_t clearCode)
{
    bool anyWarning = false;
    for (unsigned i = 0; i < layout.count; ++i) {
        if (!layout.region(frame, i))
            continue;
        anyWarning = true;
        if (layout.warning(frame, i) != clearCode)
            return false;
    }
    return anyWarning;
}

const char *dcrWeatherEmoji(uint32_t code)
{
    switch (code) {
    case 1:
    case 4:
        return "⛄";
    case 2:
    case 7:
    case 21:
        return "🌧";
    case 3:
        return "💨";
    case 5:
    case 6:
        return "🌊";
    case 22:
        return "🌪";
    case 23:
        return "🏔";
    case 31:
    default:
        return "🚨";
    }
}

const char *dcrMarineEmoji(uint32_t code)
{
    switch (code) {
    case 0:
        return "☀";
    case 10:
        return "⛄";
    case 11:
        return "🌫";
    case 12:
        return "🌊";
    case 20:
    case 21:
    case 22:
        return "💨";
    case 23:
        return "🌀";
    case 31:
    default:
        return "🚨";
    }
}

bool appendDcrRegionalWarnings(DcrChat &chat, const uint8_t *frame, const DcrRegionalWarnings &layout,
                               uint32_t weatherState)
{
    struct WarningGroup {
        uint32_t code;
        std::string name;
        std::vector<std::string> regions;
    };
    std::vector<WarningGroup> groups;
    bool allClear = layout.warningTable == DcrCode::MarineWarningCode;
    for (unsigned i = 0; i < layout.count; ++i) {
        const uint32_t code = layout.warning(frame, i);
        const uint64_t region = layout.region(frame, i);
        if (!region)
            continue;
        allClear &= code == 0;
        auto group = std::find_if(groups.begin(), groups.end(), [code](const WarningGroup &item) { return item.code == code; });
        if (group == groups.end()) {
            const char *name = dcrName(layout.warningTable, code, nullptr);
            const std::string warningName = name ? name : "コード " + std::to_string(code);
            groups.push_back({code, warningName, {}});
            group = std::prev(groups.end());
        }
        const char *name = dcrName(layout.regionTable, region, nullptr);
        const std::string regionName = name ? name : "コード " + std::to_string(region);
        if (std::find(group->regions.begin(), group->regions.end(), regionName) == group->regions.end())
            group->regions.emplace_back(regionName);
    }
    for (const auto &group : groups) {
        std::string heading;
        if (layout.warningTable == DcrCode::WeatherRelatedDisasterSubCategory) {
            if (weatherState == 2) {
                heading = "☀ 警報解除 ";
            } else {
                heading = dcrWeatherEmoji(group.code);
                heading.push_back(' ');
            }
            heading.append(group.name);
        } else if (layout.warningTable == DcrCode::FloodWarningLevel) {
            if (group.code == 1) {
                heading = "☀ 警報解除";
            } else {
                heading = group.code >= 2 && group.code <= 4 ? "🌊 " : "🚨 ";
                heading.append(group.name);
            }
        } else if (layout.warningTable == DcrCode::MarineWarningCode && group.code == 0) {
            heading = "☀ 警報解除";
        } else if (allClear) {
            heading = "☀ 警報解除";
        } else {
            heading = std::string(dcrMarineEmoji(group.code)) + " " + group.name;
        }
        std::string text = heading;
        for (const auto &region : group.regions)
            text.append("\n").append(region);
        if (!chat.appendTarget(text))
            return false;
    }
    return true;
}

bool appendDcrTyphoon(DcrChat &chat, const uint8_t *frame, time_t issued)
{
    const uint32_t number = getBits(frame, 87, 7);
    if (number && !chat.append("🌀 台風第%02u号", static_cast<unsigned>(number)))
        return false;
    char event[32];
    const std::string referenceType = dcrCodeName(DcrCode::TyphoonReferenceTimeType, getBits(frame, 69, 3));
    if (dcrEventTime(frame, 53, issued, event, sizeof(event)) &&
        !chat.append("基準時刻 %s（%s）", event, referenceType.c_str()))
        return false;
    const uint32_t elapsed = getBits(frame, 80, 7);
    if (elapsed && !chat.append("情報は基準時刻から%u時間後", static_cast<unsigned>(elapsed)))
        return false;
    const uint32_t scaleCode = getBits(frame, 94, 4);
    const uint32_t intensityCode = getBits(frame, 98, 4);
    const std::string scale = dcrCodeName(DcrCode::TyphoonScaleCategory, scaleCode);
    const std::string intensity = dcrCodeName(DcrCode::TyphoonIntensityCategory, intensityCode);
    if ((scaleCode && !chat.append("大きさ %s", scale.c_str())) ||
        (intensityCode && !chat.append("強さ %s", intensity.c_str())))
        return false;
    const uint32_t pressure = getBits(frame, 143, 11);
    const uint32_t wind = getBits(frame, 154, 7);
    const uint32_t gust = getBits(frame, 161, 7);
    if ((pressure && !chat.append("中心気圧 %uhPa", static_cast<unsigned>(pressure))) ||
        (wind && !chat.append("最大風速 %um/s", static_cast<unsigned>(wind))) ||
        (gust && !chat.append("最大瞬間風速 %um/s", static_cast<unsigned>(gust))))
        return false;
    char coordinates[40];
    return !number || !formatDcrCoordinatesDecimal(frame, 102, coordinates, sizeof(coordinates)) ||
           chat.append("台風中心 %s", coordinates);
}

bool appendDcrIntro(DcrChat &chat, const uint8_t *frame, uint32_t hazard, time_t issued, bool cancelled)
{
    char event[40] = {};
    switch (hazard) {
    case 1:
        return chat.append("緊急地震速報") && appendDcrComments(chat, frame, false);
    case 2:
        if (formatDcrJapaneseEventTime(frame, 80, issued, event, sizeof(event))) {
            if (!chat.append("%sころ、地震がありました。", event))
                return false;
        } else if (!chat.append("地震がありました。")) {
            return false;
        }
        return appendDcrComments(chat, frame, false);
    case 3:
        if (formatDcrJapaneseEventTime(frame, 53, issued, event, sizeof(event)))
            return chat.append("%sころ、地震による強い揺れを感じました。", event);
        return chat.append("地震による強い揺れを感じました。");
    case 4:
        return chat.append("南海トラフ地震に関連する情報が発表されました。");
    case 5: {
        const uint32_t warning = getBits(frame, 80, 4);
        const char *tag = warning >= 3 && warning <= 5 ? "＜津波警報＞" : "＜津波予報＞";
        if (!chat.append("%s", tag))
            return false;
        const bool warningEnded = cancelled || warning == 1 || warning == 2;
        return warningEnded || appendDcrComments(chat, frame, false);
    }
    case 6:
        return chat.append("津波発生の可能性についての情報が発表されました。");
    case 8:
        return chat.append("火山に関連する情報をお知らせします。");
    case 9:
        return chat.append("降灰に関連する情報をお知らせします。");
    case 10:
    case 11:
    case 14:
        return true;
    case 12:
        return chat.append("台風解析・予報情報が発表されました。");
    default:
        return chat.append("防災気象情報が発表されました。");
    }
}

const char *dcrChatTitle(uint32_t hazard)
{
    switch (hazard) {
    case 1: return "緊急地震速報";
    case 2: return "地震情報（震源）";
    case 3: return "地震情報（震度）";
    case 4: return "南海トラフ地震臨時情報";
    case 5: return "津波情報";
    case 6: return "北西太平洋津波情報";
    case 8: return "火山情報";
    case 9: return "降灰予報";
    case 10: return "気象警報";
    case 11: return "洪水情報";
    case 12: return "台風情報";
    case 14: return "海上警報";
    default: return nullptr;
    }
}

const char *dcrChatStatus(uint32_t hazard, uint32_t type)
{
    if (hazard == 6)
        return type == 0 ? "発表" : "";
    if (hazard == 14)
        return type == 0 ? "発表" : type == 1 ? "訂正" : "";
    if (hazard >= 1 && hazard <= 5)
        return type == 0 ? "発表" : type == 2 ? "取消" : "";
    return type == 0 ? "発表" : type == 1 ? "訂正" : type == 2 ? "取消" : "";
}

bool formatDcrMessage(const uint8_t *frame, DecodedQzssMessages &messages)
{
    const uint32_t hazard = getBits(frame, 17, 4);
    const uint32_t info = getBits(frame, 41, 2);
    const uint32_t classification = getBits(frame, 14, 3);
    const bool training = classification == 7;
    const bool cancelled = info == 2;
    const DcrRegionalWarnings *regional = nullptr;
    switch (hazard) {
    case 10:
        regional = &DCR_WEATHER;
        break;
    case 11:
        regional = &DCR_FLOOD;
        break;
    case 12:
        break;
    case DCR_MARINE_HAZARD:
        regional = &DCR_MARINE;
        break;
    default:
        break;
    }

    const unsigned weatherState = getBits(frame, 53, 3);

    const unsigned month = getBits(frame, 21, 4);
    const unsigned day = getBits(frame, 25, 5);
    const unsigned hour = getBits(frame, 30, 5);
    const unsigned minute = getBits(frame, 35, 6);
    time_t issued = 0;
    char issuedText[40] = "発表時刻不明";
    if (month >= 1 && month <= 12 && day >= 1 && day <= 31 && hour <= 23 && minute <= 59)
        findDcrReportEpoch(month, day, hour, minute, issued);

    if (issued) {
        if (!formatDcrJapaneseTime(issued, issuedText, sizeof(issuedText)))
            std::snprintf(issuedText, sizeof(issuedText), "発表時刻不明");
    } else if (month >= 1 && month <= 12 && day >= 1 && day <= 31 && hour <= 23 && minute <= 59) {
        std::snprintf(issuedText, sizeof(issuedText), "%02u/%02u %02u:%02u", month, day, hour, minute);
    }
    const char *informationStatus = dcrChatStatus(hazard, info);
    const bool weatherCleared = hazard == 10 && weatherState == 2;
    const bool floodCleared = hazard == 11 && dcrRegionalWarningsCleared(frame, DCR_FLOOD, 1);
    const bool marineCleared = hazard == 14 && dcrRegionalWarningsCleared(frame, DCR_MARINE, 0);
    const std::string reportStatus = marineCleared ? "解除" : informationStatus;
    char fallbackTitle[64];
    const char *baseTitle = dcrChatTitle(hazard);
    if (!baseTitle) {
        std::snprintf(fallbackTitle, sizeof(fallbackTitle), "MT43 災害情報（コード %u）", static_cast<unsigned>(hazard));
        baseTitle = fallbackTitle;
    }
    std::string title = baseTitle;
    if (hazard == 5) {
        const uint32_t warning = getBits(frame, 80, 4);
        const char *warningName = dcrTsunamiWarning(warning);
        char unknownWarning[24];
        if (!warningName) {
            std::snprintf(unknownWarning, sizeof(unknownWarning), "コード %u", static_cast<unsigned>(warning));
            warningName = unknownWarning;
        }
        title.append("（").append(warningName).append("）");
    } else if (hazard == 4) {
        title.append("（").append(dcrCodeName(DcrCode::InformationSerialCode, getBits(frame, 53, 4))).append("）");
    } else if (hazard == 9) {
        const uint32_t warningCode = getBits(frame, 69, 2);
        const char *warningType = dcrName(DcrCode::AshFallWarningType, warningCode, nullptr);
        char unknownWarning[24];
        if (!warningType) {
            std::snprintf(unknownWarning, sizeof(unknownWarning), "コード %u", static_cast<unsigned>(warningCode));
            warningType = unknownWarning;
        }
        title.append("（").append(warningType).append("）");
    }
    if ((weatherCleared || floodCleared || marineCleared || (hazard == 12 && cancelled)) &&
        title.find("（解除）") == std::string::npos)
        title.append("（解除）");
    if (informationStatus[0] && std::strcmp(informationStatus, "発表") != 0 &&
        !(std::strcmp(informationStatus, "取消") == 0 && title.find("（解除）") != std::string::npos))
        title.append("（").append(informationStatus).append("）");
    std::string header;
    char classificationFallback[48];
    const char *classificationText =
        dcrReportClassificationText(classification, classificationFallback, sizeof(classificationFallback));
    header.append("【").append(classificationText).append("】 ");
    header.append(issuedText);
    header.append(" 発表\n");
    header.append(title);
    DcrChat chat(messages, header, issuedText, reportStatus, title);
    bool ok = true;
    switch (hazard) {
    case 1:
    case 2:
        ok = appendDcrNotifications(chat, frame) && appendDcrEarthquake(chat, frame, hazard, issued, cancelled);
        break;
    case 3:
        ok = appendDcrEarthquake(chat, frame, hazard, issued, cancelled);
        break;
    case 4:
        ok = appendDcrNankai(chat, frame, training);
        break;
    case 5:
    case 6:
        ok = appendDcrTsunami(chat, frame, hazard, issued, cancelled);
        break;
    case 8:
        ok = appendDcrVolcano(chat, frame, issued, cancelled);
        break;
    case 9:
        ok = appendDcrAshFall(chat, frame, issued, cancelled);
        break;
    case 10:
    case 11:
    case 14:
        ok = appendDcrRegionalWarnings(chat, frame, *regional, weatherState);
        break;
    case 12:
        ok = cancelled ? chat.append("解除") : appendDcrTyphoon(chat, frame, issued);
        break;
    default:
        ok = chat.append("この災害種別の詳細項目は未対応です。入力電文を保持しています。");
        break;
    }
    return ok && chat.finish();
}

bool formatDcxInstruction(uint32_t code, char *text, size_t capacity)
{
    switch (code) {
    case 0:
        text[0] = '\0';
        return true;
    case 1:
    case 127:
    case 255:
        std::snprintf(text, capacity, "直ちに命を守る行動をとってください。");
        return true;
    case 126:
        std::snprintf(text, capacity, "これはDCXの試験です。");
        return true;
    case 128:
        std::snprintf(text, capacity, "ミサイル発射。建物内または地下へ避難。");
        return true;
    case 129:
        std::snprintf(text, capacity, "ミサイル通過。避難解除。不審物に近づかず警察・消防へ通報。");
        return true;
    case 130:
        std::snprintf(text, capacity, "ミサイルは海に落下。避難解除。不審物に注意。");
        return true;
    case 131:
        std::snprintf(text, capacity, "ミサイルは日本に飛来しない見込み。避難解除。");
        return true;
    case 132:
        std::snprintf(text, capacity, "直ちに建物内または地下へ避難。");
        return true;
    case 133:
        std::snprintf(text, capacity, "ミサイル迎撃。破片落下のおそれ。屋内へ避難。");
        return true;
    case 134:
        std::snprintf(text, capacity, "ミサイルが周辺に落下。続報に注意し屋内へ避難。");
        return true;
    case 135:
        std::snprintf(text, capacity, "ミサイルは日本に落下しない見込み。避難解除。");
        return true;
    case 136:
        std::snprintf(text, capacity, "これはJアラートのテストです。");
        return true;
    default:
        break;
    }

    const uint32_t action = code >> 8;
    const uint32_t location = code & 0xFF;
    static const char *const actions[] = {"", "留まってください", "移動してください", "近づかないでください"};
    static const char *const locations[] = {"", "頑丈な建物の中または下", "3階以上", "地下", "山", "水辺", "化学物質を扱う建物",
                                            "崖など崩れやすい場所"};
    if (action >= 1 && action <= 3 && location <= 7) {
        if (location == 0)
            std::snprintf(text, capacity, "%s。", actions[action]);
        else if (action == 1)
            std::snprintf(text, capacity, "%sで%s。", locations[location], actions[action]);
        else if (action == 2)
            std::snprintf(text, capacity, "%sへ%s。", locations[location], actions[action]);
        else
            std::snprintf(text, capacity, "%sに%s。", locations[location], actions[action]);
        return true;
    }
    std::snprintf(text, capacity, "行動指示 コード %u", static_cast<unsigned>(code));
    return true;
}

uint32_t dcxEllipseRadiusMilliKm(uint32_t code)
{
    static constexpr uint32_t radiusMilliKm[] = {216,      292,      395,      535,      723,      978,      1322,     1788,
                                                  2418,     3269,     4421,     5979,     8085,     10933,    14784,    19992,
                                                  27035,    36559,    49439,    66855,    90407,    122255,   165324,   223564,
                                                  302322,   408824,   552846,   747603,   1010970,  1367116,  1848727, 2500000};
    return code < sizeof(radiusMilliKm) / sizeof(radiusMilliKm[0]) ? radiusMilliKm[code] : 0;
}

bool appendDcxEllipseDetails(DecodedQzssMessages &messages, const uint8_t *frame)
{
    const uint32_t a12 = getBits(frame, 80, 16);
    const uint32_t a13 = getBits(frame, 96, 17);
    const uint32_t a14 = getBits(frame, 113, 5);
    const uint32_t a15 = getBits(frame, 118, 5);
    const uint32_t a16 = getBits(frame, 123, 6);
    const int32_t latitudeMilliDegrees = -90000 + static_cast<int32_t>((static_cast<uint64_t>(a12) * 180000 + 32767) / 65535);
    const int32_t longitudeMilliDegrees = -180000 + static_cast<int32_t>((static_cast<uint64_t>(a13) * 360000 + 65535) / 131071);
    const uint32_t majorRadius = dcxEllipseRadiusMilliKm(a14);
    const uint32_t minorRadius = dcxEllipseRadiusMilliKm(a15);
    const int32_t azimuthCentiDegrees = -9000 + static_cast<int32_t>((a16 * 18000 + 32) / 64);
    return appendDecodedQzssFixed(messages, "A12/楕円中心緯度", latitudeMilliDegrees, 3, "°") &&
           appendDecodedQzssFixed(messages, "A13/楕円中心経度", longitudeMilliDegrees, 3, "°") &&
           appendDecodedQzssFixed(messages, "A14/長半径", static_cast<int32_t>(majorRadius), 3, "km") &&
           appendDecodedQzssFixed(messages, "A15/短半径", static_cast<int32_t>(minorRadius), 3, "km") &&
           appendDecodedQzssFixed(messages, "A16/楕円方位", azimuthCentiDegrees, 2, "°");
}

bool formatDcxCoordinate(int32_t valueE6, char *output, size_t capacity)
{
    const uint32_t magnitude = static_cast<uint32_t>(valueE6 < 0 ? -static_cast<int64_t>(valueE6) : valueE6);
    const int length = std::snprintf(output, capacity, "%s%u.%06u", valueE6 < 0 ? "-" : "", magnitude / 1000000,
                                     magnitude % 1000000);
    return length > 0 && static_cast<size_t>(length) < capacity;
}

bool appendDcxChatEllipse(DcrChat &chat, const char *name, int32_t latitudeE6, int32_t longitudeE6,
                          uint32_t majorRadiusMicroKm, uint32_t minorRadiusMicroKm, int32_t azimuthMicroDegrees)
{
    char latitude[16];
    char longitude[16];
    char majorRadius[20];
    char minorRadius[20];
    char azimuth[20];
    if (!formatDcxCoordinate(latitudeE6, latitude, sizeof(latitude)) ||
        !formatDcxCoordinate(longitudeE6, longitude, sizeof(longitude)))
        return false;

    auto formatDecimal = [](uint32_t value, uint32_t scale, char *output, size_t capacity) {
        const uint32_t decimals = scale == 100 ? 2 : scale == 1000 ? 3 : 6;
        int length = std::snprintf(output, capacity, "%u.%0*u", static_cast<unsigned>(value / scale),
                                   static_cast<int>(decimals), static_cast<unsigned>(value % scale));
        if (length <= 0 || static_cast<size_t>(length) >= capacity)
            return false;
        while (length > 0 && output[length - 1] == '0')
            output[--length] = '\0';
        if (length > 0 && output[length - 1] == '.')
            output[--length] = '\0';
        return true;
    };
    const uint32_t azimuthMagnitude = static_cast<uint32_t>(azimuthMicroDegrees < 0
                                                                ? -static_cast<int64_t>(azimuthMicroDegrees)
                                                                : azimuthMicroDegrees);
    if (!formatDecimal(majorRadiusMicroKm, 1000000, majorRadius, sizeof(majorRadius)) ||
        !formatDecimal(minorRadiusMicroKm, 1000000, minorRadius, sizeof(minorRadius)) ||
        !formatDecimal(azimuthMagnitude, 1000000, azimuth, sizeof(azimuth)))
        return false;
    if (azimuthMicroDegrees < 0) {
        char signedAzimuth[sizeof(azimuth) + 1];
        std::snprintf(signedAzimuth, sizeof(signedAzimuth), "-%s", azimuth);
        std::snprintf(azimuth, sizeof(azimuth), "%s", signedAzimuth);
    }

    return chat.append("%s %s,%s", name, latitude, longitude) &&
           chat.append("長半径 %skm／短半径 %skm／方位 %s°（東基準）", majorRadius, minorRadius, azimuth);
}

uint32_t dcxRefinedRadiusMicroKm(uint32_t radiusCode, uint32_t refinementCode)
{
    const uint64_t radius = static_cast<uint64_t>(dcxEllipseRadiusMilliKm(radiusCode)) * 1000;
    const uint64_t previous = radiusCode ? static_cast<uint64_t>(dcxEllipseRadiusMilliKm(radiusCode - 1)) * 1000 : 0;
    return static_cast<uint32_t>(radius - ((radius - previous) * refinementCode + 4) / 8);
}

bool appendDcxA18Fields(DecodedQzssMessages &messages, const uint8_t *frame, uint32_t hazard, DcrChat *chat = nullptr)
{
    const uint32_t settingType = getBits(frame, 129, 2);
    char label[64];
    if (settingType == 0) {
        static constexpr uint16_t centerRefinementMicroDegrees[] = {0, 343, 687, 1030, 1373, 1717, 2060, 2403};
        for (uint8_t i = 0; i < 2; ++i) {
            const uint32_t value = getBits(frame, 131 + i * 3, 3);
            std::snprintf(label, sizeof(label), "C%u/%s補正(コード=%u)", static_cast<unsigned>(i + 1), i == 0 ? "緯度" : "経度",
                          static_cast<unsigned>(value));
            if (!appendDecodedQzssFixed(messages, label, centerRefinementMicroDegrees[value], 6, "°"))
                return false;
        }
        for (uint8_t i = 0; i < 2; ++i) {
            const uint32_t value = getBits(frame, 137 + i * 3, 3);
            std::snprintf(label, sizeof(label), "C%u/%s補間率(コード=%u)", static_cast<unsigned>(i + 3),
                          i == 0 ? "長半径" : "短半径", static_cast<unsigned>(value));
            if (!appendDecodedQzssFixed(messages, label, static_cast<int32_t>(value * 125), 3, ""))
                return false;
        }
        return appendDecodedQzssNumber(messages, "A18/B1予約", getBits(frame, 143, 3));
    }

    if (settingType == 1) {
        const uint32_t latitude = getBits(frame, 131, 7);
        const uint32_t longitude = getBits(frame, 138, 7);
        const int32_t latitudeDelta = -1000000 + static_cast<int32_t>(latitude * 15625);
        const int32_t longitudeDelta = -1000000 + static_cast<int32_t>(longitude * 15625);
        std::snprintf(label, sizeof(label), "C5/中心緯度差(コード=%u)", static_cast<unsigned>(latitude));
        if (!appendDecodedQzssFixed(messages, label, latitudeDelta, 5, "°"))
            return false;
        std::snprintf(label, sizeof(label), "C6/中心経度差(コード=%u)", static_cast<unsigned>(longitude));
        return appendDecodedQzssFixed(messages, label, longitudeDelta, 5, "°") &&
               appendDecodedQzssNumber(messages, "A18/B2予約", getBits(frame, 145, 1));
    }

    if (settingType == 2) {
        static constexpr char homotheticFactors[][6] = {"0.25", "0.50", "0.75", "1.00", "1.25", "1.50", "1.75", "2.00"};
        const uint32_t shift = getBits(frame, 131, 2);
        const uint32_t factor = getBits(frame, 133, 3);
        const uint32_t bearing = getBits(frame, 136, 5);
        const uint32_t instruction = getBits(frame, 141, 5);
        char shiftText[16];
        char factorText[24];
        char instructionText[96];
        std::snprintf(label, sizeof(label), "C9/第2楕円方位(コード=%u)", static_cast<unsigned>(bearing));
        std::snprintf(shiftText, sizeof(shiftText), "%u/4長半径", static_cast<unsigned>(shift));
        std::snprintf(factorText, sizeof(factorText), "%s倍", homotheticFactors[factor]);
        std::snprintf(instructionText, sizeof(instructionText), "%s", dcxSecondEllipseInstruction(instruction));
        return appendDecodedQzssValue(messages, "C7/第2楕円中心シフト", shift, shiftText) &&
               appendDecodedQzssValue(messages, "C8/第2楕円軸倍率", factor, factorText) &&
               appendDecodedQzssFixed(messages, label, static_cast<int32_t>(bearing * 1125), 2, "°") &&
               appendDecodedQzssValue(messages, "C10/第2楕円行動指示", instruction + 1, instructionText);
    }

    struct DcxB4Field {
        const char *name;
        uint8_t width;
    };
    struct DcxB4Schema {
        uint8_t hazard;
        const DcxB4Field *fields;
        uint8_t count;
    };
    static constexpr DcxB4Field earthquake[] = {
        {"D1/マグニチュード", 4}, {"D2/震度係数", 3}, {"D3/震央方位", 4}, {"D4/震央距離", 4}};
    static constexpr DcxB4Field tidalWave[] = {{"D5/波高", 3}};
    static constexpr DcxB4Field temperature[] = {{"D6/気温範囲", 4}};
    static constexpr DcxB4Field hurricane[] = {{"D7/ハリケーン分類", 3}, {"D8/風速", 4}, {"D9/降雨量", 3}};
    static constexpr DcxB4Field typhoon[] = {{"D36/台風分類", 3}, {"D8/風速", 4}, {"D9/降雨量", 3}};
    static constexpr DcxB4Field tornado[] = {{"D8/風速", 4}, {"D9/降雨量", 3}, {"D11/竜巻確率", 3}};
    static constexpr DcxB4Field storm[] = {{"D8/風速", 4}, {"D9/降雨量", 3}, {"D10/被害分類", 3}, {"D16/雷強度", 3}};
    static constexpr DcxB4Field hail[] = {{"D12/雹スケール", 4}};
    static constexpr DcxB4Field rainfall[] = {{"D9/降雨量", 3}, {"D13/視程", 4}};
    static constexpr DcxB4Field snowfall[] = {{"D14/積雪深", 5}, {"D13/視程", 4}};
    static constexpr DcxB4Field flood[] = {{"D15/洪水深刻度", 2}};
    static constexpr DcxB4Field lightning[] = {{"D16/雷強度", 3}};
    static constexpr DcxB4Field windChill[] = {{"D8/風速", 4}, {"D6/気温範囲", 4}};
    static constexpr DcxB4Field derecho[] = {{"D8/風速", 4}, {"D9/降雨量", 3}, {"D16/雷強度", 3}, {"D11/竜巻確率", 3}};
    static constexpr DcxB4Field fog[] = {{"D17/霧レベル", 3}, {"D13/視程", 4}};
    static constexpr DcxB4Field blizzard[] = {{"D13/視程", 4}, {"D8/風速", 4}};
    static constexpr DcxB4Field drought[] = {{"D18/干ばつレベル", 2}};
    static constexpr DcxB4Field avalanche[] = {{"D19/雪崩警戒レベル", 3}};
    static constexpr DcxB4Field ashfall[] = {{"D20/降灰量・影響", 3}};
    static constexpr DcxB4Field windWave[] = {{"D8/風速", 4}, {"D5/波高", 3}};
    static constexpr DcxB4Field geomagnetic[] = {{"D21/地磁気スケール", 3}};
    static constexpr DcxB4Field terrorism[] = {{"D22/テロ脅威レベル", 3}};
    static constexpr DcxB4Field fireRisk[] = {{"D23/火災危険度", 3}};
    static constexpr DcxB4Field waterQuality[] = {{"D24/水質", 3}};
    static constexpr DcxB4Field uv[] = {{"D25/紫外線指数", 4}};
    static constexpr DcxB4Field infection[] = {{"D26/感染者数(10万人あたり)", 5}, {"D35/感染症種別", 6}};
    static constexpr DcxB4Field noise[] = {{"D27/騒音範囲", 4}};
    static constexpr DcxB4Field airQuality[] = {{"D28/大気汚染指数", 3}};
    static constexpr DcxB4Field outage[] = {{"D29/停止見込み時間", 5}};
    static constexpr DcxB4Field nuclear[] = {{"D30/原子力事象スケール", 4}};
    static constexpr DcxB4Field chemical[] = {{"D31/化学物質分類", 4}};
    static constexpr DcxB4Field biological[] = {{"D32/生物災害レベル", 2}, {"D33/生物災害種別", 2}};
    static constexpr DcxB4Field explosive[] = {{"D34/爆発物危険種別", 2}};
    static const DcxB4Schema schemas[] = {
        {36, earthquake, 4},   {43, tidalWave, 1},    {44, tidalWave, 1},    {63, temperature, 1}, {71, temperature, 1},
        {80, hurricane, 3},    {82, typhoon, 3},      {79, tornado, 3},      {77, storm, 4},       {70, hail, 1},
        {74, rainfall, 2},     {76, snowfall, 2},     {68, flood, 1},        {72, lightning, 1},   {81, windChill, 2},
        {64, derecho, 4},      {69, fog, 2},          {75, blizzard, 2},     {65, drought, 1},     {33, avalanche, 1},
        {32, ashfall, 1},      {47, windWave, 2},     {37, geomagnetic, 1},  {30, fireRisk, 1},    {27, fireRisk, 1},
        {16, waterQuality, 1}, {18, waterQuality, 1}, {21, waterQuality, 1}, {23, uv, 1},          {53, infection, 2},
        {51, infection, 2},    {19, noise, 1},        {15, airQuality, 1},   {56, outage, 1},      {57, outage, 1},
        {58, outage, 1},       {55, outage, 1},       {60, outage, 1},       {9, nuclear, 1},      {10, nuclear, 1},
        {11, nuclear, 1},      {5, chemical, 1},      {4, biological, 2},    {6, explosive, 1},    {103, terrorism, 1}};
    const DcxB4Schema *schema = nullptr;
    for (const DcxB4Schema &candidate : schemas) {
        if (candidate.hazard == hazard) {
            schema = &candidate;
            break;
        }
    }
    if (!schema)
        return chat || appendDecodedQzssBits(messages, frame, "A18/B4未対応詳細15ビット", 131, 15);

    uint16_t firstBit = 131;
    for (uint8_t i = 0; i < schema->count; ++i) {
        const DcxB4Field &field = schema->fields[i];
        const uint8_t fieldId = static_cast<uint8_t>((field.name[1] - '0') * (field.name[2] == '/' ? 1 : 10) +
                                                     (field.name[2] == '/' ? 0 : field.name[2] - '0'));
        const uint32_t value = getBits(frame, firstBit, field.width);
        const char *meaning = dcxHazardDetailText(fieldId, value);
        if (chat) {
            const char *name = std::strchr(field.name, '/') + 1;
            if (meaning && std::strcmp(meaning, "未定義コード") != 0 && !chat->append("%s %s", name, meaning))
                return false;
        } else if (!appendDecodedQzssValue(messages, field.name, value, meaning)) {
            return false;
        }
        firstBit += field.width;
    }
    const uint8_t reservedBitCount = static_cast<uint8_t>(146 - firstBit);
    return chat || reservedBitCount == 0 ||
           appendDecodedQzssBits(messages, frame, "A18/B4予約ビット", firstBit, reservedBitCount);
}

struct DcxJAlertInstruction {
    const char *headline;
    const char *action;
    bool allClear = false;
};

const DcxJAlertInstruction *dcxJAlertInstruction(uint32_t code)
{
    static constexpr DcxJAlertInstruction instructions[] = {
        {"ミサイル発射の可能性", "建物内か地下へ避難。"},
        {"ミサイルは通過したとみられる", "不審物に近づかず、直ちに警察・消防へ通報。", true},
        {"ミサイルは海に落下したとみられる", "不審物に近づかず、直ちに警察・消防へ通報。", true},
        {"ミサイルは日本に飛来しない見込み", "", true},
        {"ミサイルが周辺に落下するおそれ", "直ちに建物内か地下へ避難。"},
        {"ミサイル迎撃・破片落下のおそれ", "屋内避難を続け、続報を確認。"},
        {"ミサイルは周辺に落下したとみられる", "屋内避難を続け、続報を確認。"},
        {"ミサイルは日本に落下しない見込み", "", true},
    };
    return code >= 128 && code <= 135 ? &instructions[code - 128] : nullptr;
}

bool appendDcxChatInstruction(DcrChat &chat, bool japan, bool jAlert, bool regionalLibrary, uint32_t libraryVersion,
                              uint32_t code, const DcxJAlertInstruction *jAlertInstruction)
{
    if (!code || code == 126 || code == 136)
        return true;
    if (japan && regionalLibrary) {
        if (jAlert) {
            if (libraryVersion == 0 && jAlertInstruction)
                return chat.appendInstruction(jAlertInstruction->headline) &&
                       chat.appendInstruction(jAlertInstruction->action);
            char unsupported[128];
            std::snprintf(unsupported, sizeof(unsupported),
                          "行動指示コード %u（国・地域指示表 第%u版）は未対応です。元電文を確認してください。",
                          static_cast<unsigned>(code), static_cast<unsigned>(libraryVersion + 1));
            return chat.appendInstruction(unsupported);
        }
        char text[144];
        formatDcxInstruction(code, text, sizeof(text));
        return chat.appendInstruction(text);
    }
    if (regionalLibrary) {
        char unsupported[96];
        std::snprintf(unsupported, sizeof(unsupported), "行動指示 コード %u（国・地域指示表は未対応）",
                      static_cast<unsigned>(code));
        return chat.appendInstruction(unsupported);
    }

    const uint32_t actionA = code >> 5;
    const uint32_t actionB = code & 0x1f;
    const char *a = dcxInternationalInstructionA(actionA);
    const char *b = dcxInternationalInstructionB(actionB);
    if (std::strcmp(a, "未定義の行動指示") == 0 || std::strcmp(b, "未定義の行動指示") == 0) {
        char unknown[48];
        std::snprintf(unknown, sizeof(unknown), "行動指示 コード %u", static_cast<unsigned>(code));
        return chat.appendInstruction(unknown);
    }
    return (!actionA || chat.appendInstruction(a)) &&
           (!actionB || std::strcmp(a, b) == 0 || chat.appendInstruction(b));
}

std::string dcxMunicipality(uint32_t code)
{
    if (!code)
        return {};
    const char *name = QzssMunicipalityNames::find(static_cast<uint16_t>(code));
    return name ? name : "コード " + std::to_string(code);
}

bool appendDcxChatTarget(DcrChat &chat, const uint8_t *frame, bool japan, bool jAlert, bool hasEllipse)
{
    (void)hasEllipse;
    if (jAlert) {
        if (getBit(frame, 146)) {
            if (!getBits64(frame, 147, 64))
                return true;
            std::string regions;
            std::vector<std::string> seen;
            for (unsigned i = 0; i < 4; ++i) {
                const std::string region = dcxMunicipality(getBits(frame, 147 + i * 16, 16));
                if (region.empty())
                    continue;
                if (std::find(seen.begin(), seen.end(), region) != seen.end())
                    continue;
                seen.push_back(region);
                if (!regions.empty())
                    regions.push_back('\n');
                regions.append(region);
            }
            return regions.empty() || chat.appendTarget(regions);
        }
        const uint64_t prefectures = getBits64(frame, 147, 47);
        if (!prefectures)
            return true;
        if (prefectures == ((uint64_t{1} << 47) - 1))
            return chat.appendTarget("全国");
        std::string regions;
        for (unsigned i = 0; i < 47; ++i) {
            if (!(prefectures & (uint64_t{1} << i)))
                continue;
            const char *region = dcrName(DcrCode::Prefecture, i + 1, nullptr);
            if (!region)
                continue;
            if (!regions.empty())
                regions.append("・");
            regions.append(region);
        }
        return regions.empty() || chat.appendTarget(regions);
    }
    const std::string municipality = japan ? dcxMunicipality(getBits(frame, 146, 16)) : std::string();
    if (!municipality.empty())
        return chat.appendTarget(municipality);
    return true;
}

const char *dcxChatHazardTitle(uint32_t hazard, char *fallback, size_t capacity)
{
    if (const char *name = QzssDcxHazardNames::lookup(hazard))
        return name;
    std::snprintf(fallback, capacity, "災害情報 コード %u", static_cast<unsigned>(hazard));
    return fallback;
}

const char *dcxChatProviderGroup(uint32_t country, uint32_t provider)
{
    if (country != 111)
        return nullptr;
    switch (provider) {
    case 1: return "Lアラート";
    case 2: return "Jアラート・消防庁";
    case 3: return "Jアラート・関係省庁";
    case 4: return "自治体";
    default: return nullptr;
    }
}

bool formatDcxChatMessage(const uint8_t *frame, DecodedQzssMessages &messages)
{
    const uint32_t type = getBits(frame, 24, 2);
    const uint32_t country = getBits(frame, 26, 9);
    const uint32_t provider = getBits(frame, 35, 5);
    const uint32_t hazard = getBits(frame, 40, 7);
    const uint32_t severity = getBits(frame, 47, 2);
    const uint32_t onsetWeek = getBits(frame, 49, 1);
    const uint32_t onsetMinute = getBits(frame, 50, 14);
    const uint32_t duration = getBits(frame, 64, 2);
    const uint32_t code = getBits(frame, 70, 10);
    const bool regionalLibrary = getBit(frame, 66);
    const uint32_t libraryVersion = getBits(frame, 67, 3);
    const bool japan = country == 111;
    const bool jAlert = japan && (provider == 2 || provider == 3);
    const bool local = japan && provider == 4;
    const bool test = type == 0 || hazard == 13 || hazard == 113 || code == 126 || (jAlert && code == 136);
    const DcxJAlertInstruction *instruction = jAlert ? dcxJAlertInstruction(code) : nullptr;
    const bool allClear = instruction && instruction->allClear;
    const bool cancelled = type == 3;
    const bool cleared = allClear || cancelled;
    const char *status = test ? "試験" : allClear ? "避難解除" : cancelled ? (jAlert ? "誤報取消" : "解除") :
                         type == 2 ? "更新" : "警報";
    const char *hazardText = QzssDcxHazardNames::lookup(hazard);
    char fallbackHazard[48];
    if (!hazardText)
        hazardText = dcxChatHazardTitle(hazard, fallbackHazard, sizeof(fallbackHazard));
    const char *providerGroup = dcxChatProviderGroup(country, provider);
    std::string header = "【";
    header.append(status).append("】");
    if (providerGroup) {
        header.push_back(' ');
        header.append(providerGroup);
    }
    header.push_back('\n');
    header.append(hazardText);
    DcrChat chat(messages, header, {}, status, hazardText, true);

    const bool instructionSupported = japan;
    if (instructionSupported &&
        !appendDcxChatInstruction(chat, japan, jAlert, regionalLibrary, libraryVersion, code, instruction))
        return false;

    const uint32_t extraArea = getBits64(frame, 163, 49);
    const bool hasAdditionalArea = local && extraArea != 0;
    if (hasAdditionalArea &&
        !chat.append(getBit(frame, 162) ? "追加範囲へ移動" : "追加範囲から離れる"))
        return false;

    if (!japan || provider < 1 || provider > 4) {
        if (!chat.append("対象範囲は未対応形式です（国コード %u／配信元コード %u）。元電文を確認してください。",
                         static_cast<unsigned>(country), static_cast<unsigned>(provider)))
            return false;
    }

    const bool hasMainArea = japan && provider >= 1 && provider <= 4 && !jAlert && getBits64(frame, 80, 49) != 0;
    const uint32_t setting = getBits(frame, 129, 2);
    if (hasMainArea && setting != 0 &&
        !chat.append("楕円補正コード %u は未対応のため、中心座標は基本値です。", static_cast<unsigned>(setting)))
        return false;
    if (japan && provider >= 1 && provider <= 4 && !appendDcxChatTarget(chat, frame, japan, jAlert, hasMainArea))
        return false;

    if (!test && !cleared && !jAlert && severity && !chat.append("重大度 %s", dcxSeverityText(severity)))
        return false;
    char onsetText[32];
    if (!test && !cleared && onsetMinute &&
        formatDcxOnsetLocalTime(onsetWeek, onsetMinute, onsetText, sizeof(onsetText)) &&
        !chat.append("発生見込み %s", onsetText))
        return false;
    const uint32_t durationCode = duration;
    static constexpr const char *const durationText[] = {"", "〜6時間", "6時間〜12時間", "12時間〜24時間"};
    if (durationCode && !chat.append("継続見込み %s", durationText[durationCode]))
        return false;

    if (hasMainArea) {
        const uint32_t latitude = getBits(frame, 80, 16);
        const uint32_t longitude = getBits(frame, 96, 17);
        const uint32_t major = getBits(frame, 113, 5);
        const uint32_t minor = getBits(frame, 118, 5);
        const uint32_t bearing = getBits(frame, 123, 6);
        int32_t latitudeE6 = -90000000 +
                             static_cast<int32_t>((static_cast<uint64_t>(latitude) * 180000000 + 32767) / 65535);
        int32_t longitudeE6 = -180000000 +
                              static_cast<int32_t>((static_cast<uint64_t>(longitude) * 360000000 + 65535) / 131071);
        uint32_t majorMicroKm = static_cast<uint32_t>(dcxEllipseRadiusMilliKm(major) * 1000);
        uint32_t minorMicroKm = static_cast<uint32_t>(dcxEllipseRadiusMilliKm(minor) * 1000);
        if (setting == 0) {
            static constexpr int32_t latitudeRefinementMicroDegrees[] = {0, 343, 687, 1030, 1373, 1717, 2060, 2403};
            const uint32_t latitudeRefinement = getBits(frame, 131, 3);
            const uint32_t longitudeRefinement = getBits(frame, 134, 3);
            const uint32_t majorRefinement = getBits(frame, 137, 3);
            const uint32_t minorRefinement = getBits(frame, 140, 3);
            latitudeE6 += latitudeRefinementMicroDegrees[latitudeRefinement];
            longitudeE6 += static_cast<int32_t>((static_cast<uint64_t>(longitudeRefinement) * 360000000 + 524284) /
                                                1048568);
            if (longitudeE6 > 180000000)
                longitudeE6 -= 360000000;
            else if (longitudeE6 < -180000000)
                longitudeE6 += 360000000;
            majorMicroKm = dcxRefinedRadiusMicroKm(major, majorRefinement);
            minorMicroKm = dcxRefinedRadiusMicroKm(minor, minorRefinement);
        }
        const int32_t azimuthMicroDegrees = -90000000 + static_cast<int32_t>(bearing * 180000000 / 64);
        if (!appendDcxChatEllipse(chat, "主範囲中心", latitudeE6, longitudeE6, majorMicroKm, minorMicroKm,
                                  azimuthMicroDegrees))
            return false;
    }

    if (hasAdditionalArea) {
        const uint32_t latitude = getBits(frame, 163, 17);
        const uint32_t longitude = getBits(frame, 180, 17);
        const uint32_t major = getBits(frame, 197, 5);
        const uint32_t minor = getBits(frame, 202, 5);
        const uint32_t bearing = getBits(frame, 207, 7);
        const int32_t latitudeE6 = -90000000 +
                                   static_cast<int32_t>((static_cast<uint64_t>(latitude) * 180000000 + 65535) / 131071);
        int32_t longitudeE6 = 45000000 +
                              static_cast<int32_t>((static_cast<uint64_t>(longitude) * 180000000 + 65535) / 131071);
        if (longitudeE6 > 180000000)
            longitudeE6 -= 360000000;
        const int32_t azimuthMicroDegrees = -90000000 + static_cast<int32_t>(bearing * 180000000 / 128);
        const uint32_t majorMicroKm = static_cast<uint32_t>(dcxEllipseRadiusMilliKm(major) * 1000);
        const uint32_t minorMicroKm = static_cast<uint32_t>(dcxEllipseRadiusMilliKm(minor) * 1000);
        if (!appendDcxChatEllipse(chat, "追加範囲中心", latitudeE6, longitudeE6, majorMicroKm, minorMicroKm,
                                  azimuthMicroDegrees))
            return false;
    }
    return chat.finish();
}

[[maybe_unused]] bool formatDcxAllFields(const uint8_t *frame, uint8_t satelliteId,
                                         DecodedQzssMessages &messages)
{
    messages.count = 1;
    messages.length[0] = 0;
    messages.text[0][0] = '\0';
    if (!appendDecodedQzssLine(messages, "MT44詳細"))
        return false;

    const uint32_t messageType = getBits(frame, 24, 2);
    const uint32_t country = getBits(frame, 26, 9);
    const uint32_t provider = getBits(frame, 35, 5);
    const uint32_t hazard = getBits(frame, 40, 7);
    const uint32_t severity = getBits(frame, 47, 2);
    const uint32_t onsetWeek = getBits(frame, 49, 1);
    const uint32_t onsetTimeOfWeek = getBits(frame, 50, 14);
    const uint32_t duration = getBits(frame, 64, 2);
    const uint32_t library = getBits(frame, 66, 1);
    const uint32_t libraryVersion = getBits(frame, 67, 3);
    const uint32_t instruction = getBits(frame, 70, 10);
    const uint32_t satelliteMaskType = getBits(frame, 14, 1);
    static const char *const messageTypes[] = {"試験", "警報", "更新", "解除"};
    char line[200];

    static const char *const severities[] = {"不明", "中程度", "重大", "極めて重大"};
    static const char *const durations[] = {"不明", "6時間未満", "6-12時間", "12-24時間"};
    static const char *const specificSettings[] = {"B1 主楕円の高精度化", "B2 災害中心位置", "B3 第2楕円", "B4 災害詳細"};
    static const char *const libraries[] = {"国際指示表", "国・地域指示表"};
    const char *countryText = dcxCountryText(country);
    const char *providerText = dcxProviderText(country, provider);
    const bool japanJAlert = country == 111 && (provider == 2 || provider == 3);
    char a7Description[64];
    char libraryVersionText[12];
    std::snprintf(libraryVersionText, sizeof(libraryVersionText), "第%u版", static_cast<unsigned>(libraryVersion + 1));
    formatDcxOnsetDescription(onsetWeek, onsetTimeOfWeek, a7Description, sizeof(a7Description));

    if (!appendDecodedQzssHex(messages, "PAB", getBits(frame, 0, 8), 2) ||
        !appendDecodedQzssNumber(messages, "MT", getBits(frame, 8, 6)) ||
        !appendDecodedQzssNumber(messages, "SD/衛星指定10ビット", getBits(frame, 14, 10)) ||
        !appendDecodedQzssValue(messages, "SDMT/SDマスク種別", satelliteMaskType,
                                satelliteMaskType ? "MT44送信状態" : "サービス種別") ||
        !appendDecodedQzssBits(messages, frame, "SDM/SV1-SV9", 15, 9) ||
        !appendDecodedQzssNumber(messages, "SV/受信衛星", satelliteId) ||
        !appendDecodedQzssValue(messages, "A1/通報種別", messageType, messageTypes[messageType]) ||
        !appendDecodedQzssValue(messages, "A2/地域", country, countryText) ||
        !appendDecodedQzssValue(messages, "A3/配信元", provider, providerText) ||
        !appendDecodedQzssValue(messages, "A4/災害", hazard, dcxHazardText(hazard)) ||
        !appendDecodedQzssValue(messages, "A5/重大度", severity, severities[severity]) ||
        !appendDecodedQzssValue(messages, "A6/発生週", onsetWeek, onsetWeek ? "次週" : "今週") ||
        !appendDecodedQzssValue(messages, "A7/週内時刻", onsetTimeOfWeek, a7Description) ||
        !appendDecodedQzssValue(messages, "A8/継続時間", duration, durations[duration]) ||
        !appendDecodedQzssValue(messages, "A9/指示ライブラリ", library, libraries[library]) ||
        !appendDecodedQzssValue(messages, "A10/ライブラリ版", libraryVersion, libraryVersionText))
        return false;
    for (uint8_t i = 0; i < 9; ++i) {
        const uint32_t satelliteField = getBits(frame, 15 + i, 1);
        const char *meaning = satelliteMaskType ? (satelliteField ? "MT44送信中" : "MT44送信停止")
                                               : (satelliteField ? "海外向け" : "日本向け");
        std::snprintf(line, sizeof(line), "SDM.SV%u", static_cast<unsigned>(i + 1));
        if (!appendDecodedQzssValue(messages, line, satelliteField, meaning))
            return false;
    }
    if (country == 111 && library == 1) {
        char instructionText[144];
        if (!formatDcxInstruction(instruction, instructionText, sizeof(instructionText)))
            return false;
        if (instructionText[0])
            std::snprintf(line, sizeof(line), "A11/行動指示=%s(%u)", instructionText,
                          static_cast<unsigned>(instruction));
        else
            std::snprintf(line, sizeof(line), "A11/行動指示=%u", static_cast<unsigned>(instruction));
        if (!appendDecodedQzssLine(messages, line))
            return false;
    } else if (library == 0) {
        const uint32_t actionA = instruction >> 5;
        const uint32_t actionB = instruction & 0x1F;
        if (!appendDecodedQzssNumber(messages, "A11/行動指示コード", instruction) ||
            !appendDecodedQzssValue(messages, "A11/行動指示A", actionA + 1, dcxInternationalInstructionA(actionA)) ||
            !appendDecodedQzssValue(messages, "A11/行動指示B", actionB + 1, dcxInternationalInstructionB(actionB)))
            return false;
    } else if (!japanJAlert) {
        std::snprintf(line, sizeof(line), "A11/行動指示=地域別定義・未対応(%u)",
                      static_cast<unsigned>(instruction));
        if (!appendDecodedQzssLine(messages, line))
            return false;
    }

    if (!appendDecodedQzssNumber(messages, "A12/楕円中心緯度コード", getBits(frame, 80, 16)) ||
        !appendDecodedQzssNumber(messages, "A13/楕円中心経度コード", getBits(frame, 96, 17)) ||
        !appendDecodedQzssNumber(messages, "A14/長半径コード", getBits(frame, 113, 5)) ||
        !appendDecodedQzssNumber(messages, "A15/短半径コード", getBits(frame, 118, 5)) ||
        !appendDecodedQzssNumber(messages, "A16/楕円方位コード", getBits(frame, 123, 6)) ||
        !appendDecodedQzssNumber(messages, "A17/個別設定主題", getBits(frame, 129, 2)) ||
        !appendDecodedQzssNumber(messages, "A18/個別設定", getBits(frame, 131, 15)))
        return false;
    if (japanJAlert) {
        if (!appendDecodedQzssLine(messages, "A12-A18/Jアラートでは未使用"))
            return false;
    } else if (!appendDcxEllipseDetails(messages, frame))
        return false;

    if (!japanJAlert &&
        (!appendDecodedQzssValue(messages, "A17/個別設定種別", getBits(frame, 129, 2),
                                 specificSettings[getBits(frame, 129, 2)]) ||
         !appendDcxA18Fields(messages, frame, hazard)))
        return false;

    if (country == 111 && (provider == 1 || provider == 4)) {
        const uint32_t targetCode = getBits(frame, 146, 16);
        char areaCode[32];
        std::snprintf(areaCode, sizeof(areaCode), "%05u", static_cast<unsigned>(targetCode));
        if (!appendDecodedQzssNumber(messages, "EX1/対象市区町村コード", targetCode))
            return false;
        std::snprintf(line, sizeof(line), "EX1/自治体コード=%s", areaCode);
        if (!appendDecodedQzssLine(messages, line))
            return false;
        if (provider == 1) {
            if (!appendDecodedQzssBits(messages, frame, "EX2-EX7/Lアラート未使用ビット", 162, 52))
                return false;
        } else {
            const uint32_t evacuateDirection = getBits(frame, 162, 1);
            const uint32_t extraLatitude = getBits(frame, 163, 17);
            const uint32_t extraLongitude = getBits(frame, 180, 17);
            const uint32_t extraMajor = getBits(frame, 197, 5);
            const uint32_t extraMinor = getBits(frame, 202, 5);
            const uint32_t extraAzimuth = getBits(frame, 207, 7);
            const int32_t extraLatMilliDegrees =
                -90000 + static_cast<int32_t>((static_cast<uint64_t>(extraLatitude) * 180000 + 65535) / 131071);
            const int32_t extraLonMilliDegrees =
                45000 + static_cast<int32_t>((static_cast<uint64_t>(extraLongitude) * 180000 + 65535) / 131071);
            const int32_t extraAzimuthCentiDegrees = -9000 + static_cast<int32_t>((extraAzimuth * 18000 + 64) / 128);
            if (!appendDecodedQzssValue(messages, "EX2/避難方向", evacuateDirection,
                                        evacuateDirection ? "追加対象範囲へ" : "追加対象範囲から離れる") ||
                !appendDecodedQzssNumber(messages, "EX3/追加楕円中心緯度コード", extraLatitude) ||
                !appendDecodedQzssFixed(messages, "EX3/追加楕円中心緯度", extraLatMilliDegrees, 3, "°") ||
                !appendDecodedQzssNumber(messages, "EX4/追加楕円中心経度コード", extraLongitude) ||
                !appendDecodedQzssFixed(messages, "EX4/追加楕円中心経度", extraLonMilliDegrees, 3, "°") ||
                !appendDecodedQzssNumber(messages, "EX5/追加楕円長半径コード", extraMajor) ||
                !appendDecodedQzssFixed(messages, "EX5/追加楕円長半径",
                                        static_cast<int32_t>(dcxEllipseRadiusMilliKm(extraMajor)), 3, "km") ||
                !appendDecodedQzssNumber(messages, "EX6/追加楕円短半径コード", extraMinor) ||
                !appendDecodedQzssFixed(messages, "EX6/追加楕円短半径",
                                        static_cast<int32_t>(dcxEllipseRadiusMilliKm(extraMinor)), 3, "km") ||
                !appendDecodedQzssNumber(messages, "EX7/追加楕円方位コード", extraAzimuth) ||
                !appendDecodedQzssFixed(messages, "EX7/追加楕円方位", extraAzimuthCentiDegrees, 2, "°"))
                return false;
        }
    } else if (country == 111 && (provider == 2 || provider == 3)) {
        if (!appendDecodedQzssValue(messages, "EX8/対象地域コード種別", getBits(frame, 146, 1),
                                    getBits(frame, 146, 1) ? "市区町村" : "都道府県") ||
            !appendDecodedQzssHex64(messages, "EX9/対象地域コード一覧64ビット", getBits64(frame, 147, 64)) ||
            !appendDecodedQzssNumber(messages, "EX10/予約", getBits(frame, 211, 3)))
            return false;
    } else if (!appendDecodedQzssBits(messages, frame, "EX11/未対応の国外組織固有情報68ビット", 146, 68)) {
        return false;
    }

    return appendDecodedQzssNumber(messages, "Vn/仕様バージョン", getBits(frame, 214, 6)) &&
           appendDecodedQzssNumber(messages, "予約", getBits(frame, 220, 6)) &&
           appendDecodedQzssHex(messages, "CRC24Q", getBits(frame, 226, 24), 6);
}

bool isDcxNullMessage(const uint8_t *frame)
{
    return getBits(frame, 24, 2) == 0 && getBits(frame, 26, 9) == 111 && getBits64(frame, 35, 64) == 0 &&
           getBits64(frame, 99, 47) == 0 && getBits64(frame, 146, 64) == 0 && getBits(frame, 210, 10) == 0;
}

struct PendingReport {
    uint64_t id;
    uint32_t due;
    uint8_t nextPart = 0;
    std::deque<std::string> parts;
};

struct IncomingPart {
    std::string text;
    PacketId packetId = 0;
};

struct IncomingReport {
    NodeNum sender;
    uint8_t channel;
    uint8_t total;
    bool loRa;
    bool dcx;
    uint32_t lastPartAt;
    uint64_t id;
    bool hasId;
    std::array<IncomingPart, MAX_DECODED_QZSS_MESSAGES> parts;
};

std::deque<PendingReport> pendingReports;
std::deque<IncomingReport> incomingReports;
std::atomic<PacketId> queuedPacket{0};
enum class TxResult : uint8_t { Pending, Sending, Sent, Released };
std::atomic<TxResult> txResult{TxResult::Pending};
uint32_t queuedAt = 0;

bool canForward()
{
    return LORA_FORWARDING_AVAILABLE && enabled.load() && forwardingEnabled.load() && !cancelForwarding.load();
}

bool isQzssChannel(uint8_t index)
{
    if (index >= channelFile.channels_count)
        return false;
    const auto &channel = channels.getByIndex(index);
    return channel.role != meshtastic_Channel_Role_DISABLED && channel.has_settings &&
           std::strcmp(channel.settings.name, CHANNEL_NAME) == 0;
}

uint16_t partBit(uint8_t part)
{
    return static_cast<uint16_t>(1U << (part - 1));
}

bool allPartsDisplayed(const RecentReport &report, uint8_t total)
{
    const uint32_t mask = (1U << total) - 1;
    return (report.displayedParts & mask) == mask;
}

uint32_t recentCacheChecksum(const PersistedRecentCache &cache)
{
    const auto *bytes = reinterpret_cast<const uint8_t *>(&cache);
    uint32_t checksum = 2166136261U;
    for (size_t i = 0; i < sizeof(cache) - sizeof(cache.checksum); ++i)
        checksum = (checksum ^ bytes[i]) * 16777619U;
    return checksum;
}

void clearRecentCache()
{
    RecentReports::EntryArray empty{};
    chatBuffers->recent.restore(empty, 0);
    recentCacheDirty.store(true);
}

bool loadRecentCache()
{
#ifdef FSCom
    concurrency::LockGuard cacheGuard(&recentCachePersistenceLock);
    {
        concurrency::LockGuard spiGuard(spiLock);
        if (!FSCom.exists(RECENT_CACHE_FILE_NAME))
            return false;
    }

    auto &record = recentCacheFileBuffer;
    record = {};
    size_t bytesRead = 0;
#ifdef MESHTASTIC_ENCRYPTED_STORAGE
    if (EncryptedStorage::isLockdownActive()) {
        if (!EncryptedStorage::readAndDecrypt(RECENT_CACHE_FILE_NAME, reinterpret_cast<uint8_t *>(&record), sizeof(record),
                                              bytesRead))
            return false;
    } else
#endif
    {
        concurrency::LockGuard spiGuard(spiLock);
        auto file = FSCom.open(RECENT_CACHE_FILE_NAME, FILE_O_READ);
        if (!file)
            return false;
        bytesRead = file.read(reinterpret_cast<uint8_t *>(&record), sizeof(record));
        file.close();
    }

    const auto invalidCache = [&] {
        clearRecentCache();
        LOG_WARN("Discarding invalid QZSS recent-message cache");
        return false;
    };
    if (bytesRead != sizeof(record) || record.magic != RECENT_CACHE_MAGIC || record.version != RECENT_CACHE_VERSION ||
        record.reserved != 0 || record.nextIndex >= RecentReports::CAPACITY || record.count > RecentReports::CAPACITY ||
        record.checksum != recentCacheChecksum(record))
        return invalidCache();

    RecentReports::EntryArray entries{};
    size_t count = 0;
    for (size_t i = 0; i < RecentReports::CAPACITY; ++i) {
        const auto &stored = record.entries[i];
        if (stored.flags & ~RECENT_KNOWN_FLAGS)
            return invalidCache();
        if (!(stored.flags & RECENT_USED_FLAG))
            continue;

        entries[i] = {stored.id, stored.displayedParts, true, static_cast<bool>(stored.flags & RECENT_ON_LORA_FLAG),
                      static_cast<bool>(stored.flags & RECENT_DISPLAY_COMPLETE_FLAG)};
        ++count;
    }
    if (count != record.count)
        return invalidCache();

    chatBuffers->recent.restore(entries, record.nextIndex);
    recentCacheDirty.store(false);
    return true;
#else
    return false;
#endif
}

void tryLoadRecentCache()
{
    if (recentCacheLoaded.load())
        return;
#ifdef MESHTASTIC_ENCRYPTED_STORAGE
    if (EncryptedStorage::isLockdownActive() && !EncryptedStorage::isUnlocked())
        return;
#endif
    recentCacheLoaded.store(true);
    loadRecentCache();
}

bool saveRecentCache()
{
    const uint32_t now = Time::getMillis();
    if (!recentCacheFlushTimerStarted.load()) {
        lastRecentCacheFlushCheckMs.store(now);
        recentCacheFlushTimerStarted.store(true);
        return true;
    }
    if (!Throttle::hasElapsed(lastRecentCacheFlushCheckMs.load(), RECENT_CACHE_FLUSH_INTERVAL_MS))
        return true;
    lastRecentCacheFlushCheckMs.store(now);
    if (!recentCacheDirty.exchange(false))
        return true;
#ifdef FSCom
    concurrency::LockGuard cacheGuard(&recentCachePersistenceLock);
    auto &record = recentCacheFileBuffer;
    record = {};
    record.magic = RECENT_CACHE_MAGIC;
    record.version = RECENT_CACHE_VERSION;
    record.nextIndex = static_cast<uint8_t>(chatBuffers->recent.nextIndex());
    const auto &entries = chatBuffers->recent.entries();
    for (size_t i = 0; i < RecentReports::CAPACITY; ++i) {
        const auto &recent = entries[i];
        if (!recent.used)
            continue;
        auto &stored = record.entries[i];
        stored.id = recent.id;
        stored.displayedParts = recent.displayedParts;
        stored.flags = RECENT_USED_FLAG | (recent.onLoRa ? RECENT_ON_LORA_FLAG : 0) |
                       (recent.displayComplete ? RECENT_DISPLAY_COMPLETE_FLAG : 0);
        ++record.count;
    }
    record.checksum = recentCacheChecksum(record);

    bool saved = false;
#ifdef MESHTASTIC_ENCRYPTED_STORAGE
    if (EncryptedStorage::isLockdownActive()) {
        saved = EncryptedStorage::isUnlocked() &&
                EncryptedStorage::encryptAndWrite(RECENT_CACHE_FILE_NAME, reinterpret_cast<const uint8_t *>(&record),
                                                   sizeof(record), true);
    } else
#endif
    {
        {
            concurrency::LockGuard spiGuard(spiLock);
            FSCom.mkdir("/prefs");
        }
        auto file = SafeFile(RECENT_CACHE_FILE_NAME, true);
        const bool written = file.write(reinterpret_cast<const uint8_t *>(&record), sizeof(record)) == sizeof(record);
        const bool closed = file.close();
        saved = written && closed;
    }
    if (!saved) {
        recentCacheDirty.store(true);
        LOG_WARN("Failed to save QZSS recent-message cache");
    }
    return saved;
#else
    return true;
#endif
}

// iOS sorts equal receive times by packet ID, so keep split report parts ordered by their display time.
uint32_t latestDisplayRxTime()
{
    const uint32_t epochTime = getValidTime(RTCQualityFromNet);
    return epochTime ? epochTime : Time::getUptimeSecs();
}

uint32_t orderedPartRxTime(uint32_t latestTime, size_t partIndex, size_t partCount)
{
    latestTime = std::max(latestTime, static_cast<uint32_t>(partCount));
    return latestTime - static_cast<uint32_t>(partCount - partIndex - 1);
}

bool publishChat(std::string_view text, NodeNum sender, uint8_t channel, bool loRa, PacketId id = 0,
                 uint32_t rxTime = 0)
{
    auto *packet = router->allocForSending();
    if (!packet)
        return false;
    packet->from = sender;
    packet->channel = channel;
    if (id)
        packet->id = id;
    if (rxTime)
        packet->rx_time = rxTime;
    packet->transport_mechanism = loRa ? meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA
                                       : meshtastic_MeshPacket_TransportMechanism_TRANSPORT_INTERNAL;
    packet->decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    packet->decoded.payload.size = text.size();
    std::memcpy(packet->decoded.payload.bytes, text.data(), text.size());
#if defined(MESHTASTIC_INCLUDE_INKHUD)
    if (messageStore.tryAddFromPacket(*packet) && textMessageModule)
        textMessageModule->notifyObservers(packet);
#elif HAS_SCREEN || defined(MESHTASTIC_INCLUDE_NICHE_GRAPHICS)
    messageStore.tryAddFromPacket(*packet);
#endif
    char line[sizeof(packet->decoded.payload.bytes) + 1];
    std::replace_copy_if(text.begin(), text.end(), line, [](char c) { return c == '\r' || c == '\n'; }, ' ');
    line[text.size()] = '\0';
    LOG_INFO("QZSS chat id=0x%08lx from=0x%08lx: %s", static_cast<unsigned long>(packet->id), static_cast<unsigned long>(sender),
             line);
    service->sendToPhone(packet);
    return true;
}

class ForwardingThread : public concurrency::OSThread, private RadioTxHook
{
  public:
    ForwardingThread() : concurrency::OSThread("QZSS forward") {}

  private:
    PreTxAction beforeTransmit(RadioInterface *, meshtastic_MeshPacket *packet) override
    {
        return packet && isFromUs(packet) && packet->id == queuedPacket.load() && !canForward() ? PRETX_DROP : PRETX_SEND;
    }

    void onTransmit(const meshtastic_MeshPacket *packet, bool completed) override
    {
        if (packet->id == queuedPacket.load() && isFromUs(packet))
            txResult.store(completed ? TxResult::Sent : TxResult::Sending);
    }

    void packetReleased(RadioInterface *, const meshtastic_MeshPacket *packet) override
    {
        if (packet->id == queuedPacket.load() && isFromUs(packet) && txResult.load() != TxResult::Sent)
            txResult.store(TxResult::Released);
    }

    int32_t runOnce() override;
};

ForwardingThread *forwardingThread = nullptr;

void wakeForwarding()
{
    if (forwardingThread)
        forwardingThread->setIntervalFromNow(0);
}

void cancelMatchingReport(uint64_t id)
{
    for (auto report = pendingReports.begin(); report != pendingReports.end(); ++report) {
        if (report->id != id)
            continue;
        if (report == pendingReports.begin()) {
            if (const auto packetId = queuedPacket.exchange(0))
                service->cancelSending(packetId);
        }
        pendingReports.erase(report);
        return;
    }
}

void wakeScreenForAlert(uint8_t channel)
{
    if (shouldWakeOnReceivedMessage() &&
        (channel >= channelFile.channels_count || !channels.getByIndex(channel).settings.module_settings.is_muted)) {
        powerFSM.trigger(EVENT_RECEIVED_MSG);
        graphics::showMuiScreenForReceivedMessage();
    }
}

void publishIncoming(const IncomingReport &incoming)
{
    RecentReport *report = nullptr;
    if (incoming.hasId) {
        report = &chatBuffers->recent.remember(incoming.id);
        if (incoming.loRa) {
            report->onLoRa = true;
            cancelMatchingReport(incoming.id);
        }
        recentCacheDirty.store(true);
        if (report->displayComplete)
            return;
    }
    const bool firstDisplay = !report || report->displayedParts == 0;
    bool displayed = false;
    const uint32_t latestRxTime = latestDisplayRxTime();
    for (uint8_t i = 0; i < incoming.total; ++i) {
        const auto mask = partBit(i + 1);
        const auto &part = incoming.parts[i];
        if ((!report || !(report->displayedParts & mask)) &&
            publishChat(part.text, incoming.sender, incoming.channel, incoming.loRa, part.packetId,
                        orderedPartRxTime(latestRxTime, i, incoming.total))) {
            if (report)
                report->displayedParts |= mask;
            displayed = true;
        }
    }
    if (report) {
        report->displayComplete = allPartsDisplayed(*report, incoming.total);
        recentCacheDirty.store(true);
    }
    if (firstDisplay && displayed) {
        wakeScreenForAlert(incoming.channel);
        if (externalNotificationModule)
            externalNotificationModule->startNotification(false);
    }
}

int32_t ForwardingThread::runOnce()
{
    tryLoadRecentCache();
    saveRecentCache();
    for (auto incoming = incomingReports.begin(); incoming != incomingReports.end();) {
        if (Throttle::hasElapsed(incoming->lastPartAt, MULTIPART_TIMEOUT_MS)) {
            incoming = incomingReports.erase(incoming);
        } else {
            ++incoming;
        }
    }

    if (cancelForwarding.exchange(false) || !canForward() || !isQzssChannel(channelIndex)) {
        if (const auto id = queuedPacket.exchange(0)) {
            if (txResult.load() == TxResult::Sent && !pendingReports.empty() &&
                pendingReports.front().nextPart + 1 == pendingReports.front().parts.size()) {
                if (auto *report = chatBuffers->recent.find(pendingReports.front().id)) {
                    report->onLoRa = true;
                    recentCacheDirty.store(true);
                }
            }
            service->cancelSending(id);
        }
        pendingReports.clear();
    }
    if (pendingReports.empty())
        return incomingReports.empty() ? 1000 : 25;

    if (const auto id = queuedPacket.load()) {
        const auto result = txResult.load();
        if (result == TxResult::Sending)
            return 25;
        if (result == TxResult::Pending) {
            if (!Throttle::hasElapsed(queuedAt, TX_QUEUE_TIMEOUT_MS))
                return 25;
            service->cancelSending(id);
            LOG_WARN("QZSS transfer expired in LoRa queue");
        }
        queuedPacket.store(0);
        auto &report = pendingReports.front();
        if (result == TxResult::Sent) {
            if (++report.nextPart == report.parts.size()) {
                if (auto *recent = chatBuffers->recent.find(report.id)) {
                    recent->onLoRa = true;
                    recentCacheDirty.store(true);
                }
                pendingReports.pop_front();
            }
        } else {
            pendingReports.pop_front();
        }
    }
    if (pendingReports.empty())
        return incomingReports.empty() ? 1000 : 25;

    if (std::any_of(incomingReports.begin(), incomingReports.end(), [](const auto &report) { return report.loRa; }))
        return 25;

    if (pendingReports.front().nextPart == 0) {
        const uint32_t now = Time::getMillis();
        const auto ready = std::find_if(pendingReports.begin(), pendingReports.end(),
                                        [now](const auto &report) { return Throttle::deadlinePassedAt(now, report.due); });
        if (ready == pendingReports.end()) {
            uint32_t wait = FORWARD_WAIT_MS;
            for (const auto &report : pendingReports)
                wait = std::min(wait, report.due - now);
            return wait;
        }
        std::rotate(pendingReports.begin(), ready, std::next(ready));
    }

    const auto &report = pendingReports.front();
    if (auto *packet = router->allocForSending()) {
        packet->channel = channelIndex;
        packet->hop_limit = 0;
        packet->want_ack = false;
        packet->decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
        const auto &text = report.parts[report.nextPart];
        packet->decoded.payload.size = text.size();
        std::memcpy(packet->decoded.payload.bytes, text.data(), text.size());
        queuedAt = Time::getMillis();
        txResult.store(TxResult::Pending);
        queuedPacket.store(packet->id);
        if (service->sendToMesh(packet) != ERRNO_OK) {
            queuedPacket.store(0);
            pendingReports.pop_front();
            LOG_WARN("Could not queue QZSS LoRa transfer");
        }
    }
    return 25;
}

void processL1sFrame(const uint8_t *frame, uint8_t svId)
{
    const uint32_t now = Time::getMillis();
    lastValidL1SMs = now;
    hasValidL1S = true;
    const uint8_t messageType = static_cast<uint8_t>(getBits(frame, 8, 6));
    if (svId > 0 && svId <= MAX_MICHIBIKI_SV_ID) {
        ++l1sFramesBySatellite[svId - 1];
        lastL1SBySatelliteMs[svId - 1].store(now);
        lastMessageTypeBySatellite[svId - 1].store(messageType);
        hasL1SBySatellite[svId - 1].store(true);
    }
    const bool qzssNodeRegistered = registerMichibikiNode(svId);
    if (qzssNodeRegistered)
        recordMichibikiReception();

    lastCaptureSvId.store(svId);
    lastCaptureMs.store(Time::getMillis());
    hasCapturedSatellite.store(true);

    ++l1sMessageTypeCounts[messageType];
    if (messageType == 63 || (messageType != 43 && messageType != 44))
        return;

    static constexpr char hexDigits[] = "0123456789ABCDEF";
    char rawFrameHex[32 * 3] = {};
    for (size_t i = 0; i < 32; ++i) {
        const size_t position = i * 3;
        rawFrameHex[position] = hexDigits[frame[i] >> 4];
        rawFrameHex[position + 1] = hexDigits[frame[i] & 0x0F];
        if (i + 1 < 32)
            rawFrameHex[position + 2] = ' ';
    }
    LOG_INFO("QZSS MT%u SV%u raw: %s", static_cast<unsigned>(messageType),
             static_cast<unsigned>(192 + svId), rawFrameHex);

    lastMt43Or44Ms = now;
    hasMt43Or44 = true;
#if defined(M5STACK_UNITC6L) && defined(HAS_RGB_LED)
    if (ambientLightingThread)
        ambientLightingThread->flashLighting(QZSS_DCR_LED_ALERT_MS, 255, 255, 0);
#endif
    if (messageType == 44 && isDcxNullMessage(frame))
        return;

    const bool canPublish = chatBuffers && channelIndex != NO_CHANNEL && router && service;
    if (!canPublish)
        return;

    const uint64_t id = reportId(frame);
    const auto shouldForward = [&](const RecentReport *report) {
        const auto alreadyPending = std::any_of(pendingReports.begin(), pendingReports.end(),
                                                [&](const auto &pending) { return pending.id == id; });
        return canForward() && (!report || !report->onLoRa) && !alreadyPending;
    };
    auto *cached = chatBuffers->recent.find(id);
    const bool needsForwarding = shouldForward(cached);
    if (cached && cached->displayComplete && !needsForwarding)
        return;

    auto &messages = chatBuffers->decoded;
    messages.tailReserve = 0;
    if (!(messageType == 43 ? formatDcrMessage(frame, messages) : formatDcxChatMessage(frame, messages)))
        return;
    if (needsForwarding && messages.length[messages.count - 1] + REPORT_ID_SUFFIX_SIZE >= DCR_CHAT_CAPACITY) {
        messages.tailReserve = REPORT_ID_SUFFIX_SIZE;
        if (!(messageType == 43 ? formatDcrMessage(frame, messages) : formatDcxChatMessage(frame, messages)))
            return;
    }

    auto &report = chatBuffers->recent.remember(id);
    recentCacheDirty.store(true);

    const bool firstDisplay = report.displayedParts == 0;
    bool displayed = false;
    const uint32_t latestRxTime = latestDisplayRxTime();

    for (uint8_t i = 0; i < messages.count; ++i) {
        const auto mask = partBit(i + 1);
        if (!report.displayComplete && !(report.displayedParts & mask) &&
            publishChat({messages.text[i], messages.length[i]}, qzssNodeRegistered ? MICHIBIKI_NODE_NUM : nodeDB->getNodeNum(),
                        channelIndex, false, 0, orderedPartRxTime(latestRxTime, i, messages.count))) {
            report.displayedParts |= mask;
            displayed = true;
        }
    }
    report.displayComplete |= allPartsDisplayed(report, messages.count);
    recentCacheDirty.store(true);
    if (firstDisplay && displayed) {
        wakeScreenForAlert(channelIndex);
        if (externalNotificationModule)
            externalNotificationModule->startNotification(false);
    }

    if (needsForwarding && pendingReports.size() < MAX_PENDING_REPORTS) {
        auto &pending = pendingReports.emplace_back(PendingReport{id, now + static_cast<uint32_t>(random(FORWARD_WAIT_MS + 1))});
        for (uint8_t i = 0; i < messages.count; ++i)
            pending.parts.emplace_back(messages.text[i], messages.length[i]);
        auto &lastPart = pending.parts.back();
        std::array<char, meshtastic_Constants_DATA_PAYLOAD_LEN> taggedPart{};
        uint16_t taggedLength = static_cast<uint16_t>(lastPart.size());
        std::memcpy(taggedPart.data(), lastPart.data(), lastPart.size());
        if (appendReportId(taggedPart.data(), DCR_CHAT_CAPACITY, taggedLength, id)) {
            lastPart.assign(taggedPart.data(), taggedLength);
            wakeForwarding();
        } else {
            pendingReports.pop_back();
            LOG_WARN("Could not add QZSS report ID to LoRa transfer");
        }
    } else if (needsForwarding) {
        LOG_WARN("QZSS forwarding buffer full");
    }
}

void publishFrame(const uint8_t *payload)
{
    if (payload[0] == 5) {
        const uint8_t svId = payload[1];
        const uint8_t sigId = payload[2];
        if (svId > 0 && svId <= MAX_MICHIBIKI_SV_ID && sigId <= QZSS_L1S_SIG_ID)
            ++qzssSfrbxBySatelliteSignal[svId - 1][sigId];
    }

    if (payload[0] != 5 || payload[2] != 1) {
        ++nonL1sSfrbxMessages;
        return;
    }
    ++l1sSfrbxMessages;
    if (payload[4] != 8 && payload[4] != 9) {
        ++l1sWordCountErrors;
        return;
    }
    const uint8_t svId = payload[1];

    uint8_t frame[32];
    for (uint8_t word = 0; word < 8; ++word) {
        const uint8_t offset = 8 + word * 4;
        frame[word * 4] = payload[offset + 3];
        frame[word * 4 + 1] = payload[offset + 2];
        frame[word * 4 + 2] = payload[offset + 1];
        frame[word * 4 + 3] = payload[offset];
    }

    const uint8_t preamble = frame[0];
    if (preamble != L1S_PREAMBLES[0] && preamble != L1S_PREAMBLES[1] && preamble != L1S_PREAMBLES[2]) {
        ++l1sPreambleRejects;
        return;
    }
    ++l1sPreambleMatches;
    if (crc24q(frame) != getBits(frame, 226, 24)) {
        ++l1sCrcRejects;
        return;
    }
    ++l1sCrcMatches;
    processL1sFrame(frame, svId);
}

void setFrameBit(uint8_t *frame, uint16_t bit, uint8_t value)
{
    if (value)
        frame[bit / 8] |= static_cast<uint8_t>(1U << (7 - bit % 8));
}

void processAirohaL1sMessage(uint8_t prn, uint8_t messageType, const uint8_t *data)
{
    if (!data || (messageType != 43 && messageType != 44))
        return;
    if (messageType == 44) {
        bool allZero = (data[26] & 0xF0) == 0;
        for (unsigned i = 0; i < 26 && allZero; ++i)
            allZero = data[i] == 0;
        if (allZero)
            return;
    }

    uint8_t svId = prn;
    if (prn >= 183 && prn <= 192)
        svId = static_cast<uint8_t>(prn - 182);
    else if (prn >= 193 && prn <= 202)
        svId = static_cast<uint8_t>(prn - 192);
    if (svId == 0 || svId > MAX_MICHIBIKI_SV_ID)
        return;

    uint8_t frame[32] = {};
    frame[0] = L1S_PREAMBLES[0];
    for (uint8_t bit = 0; bit < 6; ++bit)
        setFrameBit(frame, 8 + bit, static_cast<uint8_t>((messageType >> (5 - bit)) & 1));
    for (uint16_t bit = 0; bit < 212; ++bit)
        setFrameBit(frame, 14 + bit, static_cast<uint8_t>((data[bit / 8] >> (7 - bit % 8)) & 1));

    // AG3335 separates the L1S metadata from the 212-bit payload; rebuild the frame used by the shared DCR decoder.
    const uint32_t crc = crc24q(frame);
    for (uint8_t bit = 0; bit < 24; ++bit)
        setFrameBit(frame, 226 + bit, static_cast<uint8_t>((crc >> (23 - bit)) & 1));
    processL1sFrame(frame, svId);
}

void processUbxMessage()
{
    if (parser.messageClass == 0x02 && parser.messageId == 0x13) {
        ++sfrbxMessages;
        if (parser.length >= 8 && parser.length == 8 + static_cast<uint16_t>(parser.payload[4]) * 4)
            publishFrame(parser.payload);
        else
            ++sfrbxLengthErrors;
    } else if (parser.messageClass == 0x01 && parser.messageId == 0x35 && parser.length >= 8) {
        const uint8_t numSvs = parser.payload[5];
        if (parser.length != 8 + static_cast<uint16_t>(numSvs) * 12)
            return;
        uint16_t satellites[MAX_MICHIBIKI_SV_ID] = {};
        uint8_t diagnosticCno[MAX_MICHIBIKI_SV_ID] = {};
        uint8_t receivedSatellite = 0;
        for (uint8_t i = 0; i < numSvs; ++i) {
            const uint8_t *entry = parser.payload + 8 + static_cast<uint16_t>(i) * 12;
            if (entry[0] != 5 || entry[1] == 0 || entry[1] > MAX_MICHIBIKI_SV_ID)
                continue;

            const uint8_t svId = entry[1];
            if (entry[2] == 0)
                continue;
            diagnosticCno[svId - 1] = entry[2];
            lastQzssCno[svId - 1].store(entry[2]);
            receivedSatellite = svId;

            const uint32_t flags = static_cast<uint32_t>(entry[8]) | (static_cast<uint32_t>(entry[9]) << 8) |
                                   (static_cast<uint32_t>(entry[10]) << 16) | (static_cast<uint32_t>(entry[11]) << 24);
            const uint8_t quality = flags & 0x07;
            if (quality < 2)
                continue;

            satellites[svId - 1] = static_cast<uint16_t>(svId) | (static_cast<uint16_t>(entry[2]) << 8);
        }
        if (receivedSatellite && registerMichibikiNode(receivedSatellite))
            recordMichibikiReception();

        for (uint8_t i = 0; i < MAX_MICHIBIKI_SV_ID; ++i) {
            qzssSatelliteData[i].store(satellites[i]);
            diagnosticQzssCno[i].store(diagnosticCno[i]);
        }
        lastSatelliteReportMs.store(Time::getMillis());
        hasSatelliteReport.store(true);
    }

}
} // namespace

void handleAirohaL1sMessage(uint8_t prn, uint8_t messageType, const uint8_t *data)
{
    if (isEnabled())
        processAirohaL1sMessage(prn, messageType, data);
}

void handleQzqsmMessage(uint8_t satelliteId, const uint8_t *frame, std::size_t length)
{
    ++qzqsmSentences;
    if (!frame || length != 32) {
        ++qzqsmFormatErrors;
        return;
    }

    uint8_t svId = 0;
    if (satelliteId <= 10) {
        svId = satelliteId == 0 ? 10 : satelliteId;
    } else if (satelliteId >= 55 && satelliteId <= 64) {
        svId = static_cast<uint8_t>(satelliteId - 54);
    } else if (satelliteId >= 183 && satelliteId <= 192) {
        svId = static_cast<uint8_t>(satelliteId - 182);
    } else if (satelliteId >= 193 && satelliteId <= 202) {
        svId = static_cast<uint8_t>(satelliteId - 192);
    }
    if (svId == 0 || svId > MAX_MICHIBIKI_SV_ID) {
        ++qzqsmFormatErrors;
        return;
    }

    const uint8_t preamble = frame[0];
    if (preamble != L1S_PREAMBLES[0] && preamble != L1S_PREAMBLES[1] && preamble != L1S_PREAMBLES[2]) {
        ++qzqsmPreambleRejects;
        return;
    }
    ++qzqsmPreambleMatches;
    if (crc24q(frame) != getBits(frame, 226, 24)) {
        ++qzqsmCrcRejects;
        return;
    }
    ++qzqsmCrcMatches;
    processL1sFrame(frame, svId);
}

void recordEmptyQzqsm()
{
    ++qzqsmEmptySentences;
}

void recordQzqsmParseError(bool checksumError)
{
    if (checksumError)
        ++qzqsmChecksumErrors;
    else
        ++qzqsmFormatErrors;
}

void begin()
{
    setupChannel(false);
    ensureChannelIfEnabled();
    if (!chatBuffers) {
#if defined(ARCH_ESP32) && defined(BOARD_HAS_PSRAM)
        if (auto *memory = ps_malloc(sizeof(ChatBuffers)))
            chatBuffers = new (memory) ChatBuffers{};
#endif
        if (!chatBuffers)
            chatBuffers = new (std::nothrow) ChatBuffers{};
        if (!chatBuffers) {
            LOG_WARN("QZSS chat buffers unavailable");
            return;
        }
    }
    tryLoadRecentCache();
    if (!forwardingThread)
        forwardingThread = new ForwardingThread();
}

bool isMeshText(const meshtastic_MeshPacket &packet)
{
    if (!chatBuffers || packet.which_payload_variant != meshtastic_MeshPacket_decoded_tag ||
        packet.decoded.portnum != meshtastic_PortNum_TEXT_MESSAGE_APP || !isBroadcast(packet.to) ||
        !isQzssChannel(packet.channel))
        return false;
    const auto &payload = packet.decoded.payload;
    ChatPart part;
    return payload.size <= sizeof(payload.bytes) &&
           parseChatPart({reinterpret_cast<const char *>(payload.bytes), payload.size}, MAX_DECODED_QZSS_MESSAGES, part);
}

void handleMeshText(const meshtastic_MeshPacket &packet)
{
    const auto &payload = packet.decoded.payload;
    const std::string_view text{reinterpret_cast<const char *>(payload.bytes), payload.size};
    ChatPart part;
    if (!parseChatPart(text, MAX_DECODED_QZSS_MESSAGES, part))
        return;

    const bool loRa = packet.transport_mechanism == meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    const uint32_t now = Time::getMillis();
    if (part.total == 1) {
        RecentReport *report = part.hasId ? &chatBuffers->recent.remember(part.id) : nullptr;
        if (report)
            recentCacheDirty.store(true);
        if (report && loRa) {
            report->onLoRa = true;
            cancelMatchingReport(part.id);
        }
        if (report)
            recentCacheDirty.store(true);
        const bool firstDisplay = !report || report->displayedParts == 0;
        if ((!report || !report->displayComplete) && publishChat(part.text, packet.from, packet.channel, loRa, packet.id)) {
            if (report) {
                report->displayedParts |= 1;
                report->displayComplete = true;
                recentCacheDirty.store(true);
            }
            if (firstDisplay) {
                wakeScreenForAlert(packet.channel);
                if (externalNotificationModule)
                    externalNotificationModule->startNotification(false);
            }
        }
        if (!part.hasId && loRa && !pendingReports.empty()) {
            if (const auto queued = queuedPacket.load(); queued && service->cancelSending(queued)) {
                queuedPacket.store(0);
                auto &front = pendingReports.front();
                front.nextPart = 0;
                front.due = now + static_cast<uint32_t>(random(FORWARD_WAIT_MS + 1));
            }
        }
        return;
    }

    auto incoming = std::find_if(incomingReports.begin(), incomingReports.end(), [&](const auto &report) {
        return report.sender == packet.from && report.channel == packet.channel && report.loRa == loRa && report.dcx == part.dcx;
    });
    if (incoming != incomingReports.end() &&
        (incoming->total != part.total || Throttle::hasElapsed(incoming->lastPartAt, MULTIPART_TIMEOUT_MS) ||
         (part.number == 1 && !incoming->parts[0].text.empty() && incoming->parts[0].packetId != packet.id))) {
        incomingReports.erase(incoming);
        incoming = incomingReports.end();
    }
    if (incoming == incomingReports.end()) {
        if (incomingReports.size() == MAX_RECEIVED_REPORTS) {
            incomingReports.pop_front();
        }
        incomingReports.push_back({packet.from, packet.channel, part.total, loRa, part.dcx, now, 0, false, {}});
        incoming = std::prev(incomingReports.end());
    }
    if (part.hasId) {
        incoming->id = part.id;
        incoming->hasId = true;
    }
    auto &received = incoming->parts[part.number - 1];
    if (received.text.empty()) {
        received = {std::string(part.text), packet.id};
        incoming->lastPartAt = now;
    }
    if (std::all_of(incoming->parts.begin(), incoming->parts.begin() + incoming->total,
                    [](const auto &received) { return !received.text.empty(); })) {
        publishIncoming(*incoming);
        incomingReports.erase(incoming);
    } else if (loRa && !pendingReports.empty()) {
        if (const auto queued = queuedPacket.load(); queued && service->cancelSending(queued)) {
            queuedPacket.store(0);
            auto &front = pendingReports.front();
            front.nextPart = 0;
            front.due = now + static_cast<uint32_t>(random(FORWARD_WAIT_MS + 1));
        }
    }
    wakeForwarding();
}

bool setupChannel(bool createIfMissing)
{
    loadSettings();
    if (channelFile.channels_count == 0)
        return false;
    if (channelIndex != NO_CHANNEL)
        return true;

    for (ChannelIndex i = 0; i < channelFile.channels_count; ++i) {
        meshtastic_Channel &channel = channels.getByIndex(i);
        if (channel.has_settings && std::strcmp(channel.settings.name, CHANNEL_NAME) == 0) {
            if (channel.role == meshtastic_Channel_Role_DISABLED) {
                if (!createIfMissing)
                    return false;
                channel.role = meshtastic_Channel_Role_SECONDARY;
                channels.onConfigChanged();
                nodeDB->saveToDisk(SEGMENT_CHANNELS);
            }
            channelIndex = i;
            return true;
        }
    }

    if (!createIfMissing)
        return false;

    for (ChannelIndex i = 0; i < channelFile.channels_count; ++i) {
        meshtastic_Channel &channel = channels.getByIndex(i);
        if (channel.role != meshtastic_Channel_Role_DISABLED ||
            (channel.has_settings && !isEmptyChannelSettings(channel.settings)))
            continue;

        channel = meshtastic_Channel_init_zero;
        channel.index = i;
        channel.role = meshtastic_Channel_Role_SECONDARY;
        channel.has_settings = true;
        std::strncpy(channel.settings.name, CHANNEL_NAME, sizeof(channel.settings.name) - 1);
        channel.settings.psk.size = 0;
        channels.onConfigChanged();
        channelIndex = i;
        nodeDB->saveToDisk(SEGMENT_CHANNELS);
        return true;
    }

    LOG_WARN("No unused channel for QZSS DCR messages");
    return false;
}

void ensureChannelIfEnabled()
{
    if (!isEnabled() || channelIndex != NO_CHANNEL)
        return;
    setupChannel(true);
}

bool isEnabled()
{
    loadSettings();
    return enabled.load();
}

bool isUbloxM10Detected()
{
    return m10Detected.load();
}

bool getCapturedSatellite(uint8_t &svId, uint8_t *ageSeconds)
{
    const uint32_t lastFrameMs = lastCaptureMs.load();
    if (!hasCapturedSatellite.load() || Throttle::hasElapsed(lastFrameMs, CAPTURE_TIMEOUT_MS))
        return false;

    svId = lastCaptureSvId.load();
    if (ageSeconds)
        *ageSeconds = static_cast<uint8_t>((Time::getMillis() - lastFrameMs) / 1000);
    return true;
}

bool getSatelliteStatus(SatelliteStatus *satellites, uint8_t &count)
{
    count = 0;
    if (!satellites || !hasSatelliteReport.load() ||
        Throttle::hasElapsed(lastSatelliteReportMs.load(), 5000))
        return false;

    for (uint8_t i = 0; i < MAX_MICHIBIKI_SV_ID; ++i) {
        const uint32_t packed = qzssSatelliteData[i].load();
        if (!packed)
            continue;
        satellites[count++] = {static_cast<uint8_t>(packed), static_cast<uint8_t>(packed >> 8)};
    }
    return true;
}

bool getLastSatelliteCno(uint8_t svId, uint8_t &cno)
{
    if (svId == 0 || svId > MAX_MICHIBIKI_SV_ID)
        return false;

    cno = lastQzssCno[svId - 1].load();
    return cno != 0;
}

bool getSatelliteReceptionStatus(uint8_t svId, SatelliteReceptionStatus &status)
{
    if (svId == 0 || svId > MAX_MICHIBIKI_SV_ID)
        return false;

    const uint8_t index = svId - 1;
    status = {};
    status.cno = lastQzssCno[index].load();
    status.hasL1S = hasL1SBySatellite[index].load();
    if (status.hasL1S) {
        status.messageType = lastMessageTypeBySatellite[index].load();
        status.lastL1SAgeSeconds = (Time::getMillis() - lastL1SBySatelliteMs[index].load()) / 1000;
    }
    return true;
}

void logDiagnostics(const char *powerState, DiagnosticSource source)
{
    const uint32_t now = Time::getMillis();
    if (!Throttle::hasElapsed(lastDiagnosticLogMs, DIAGNOSTIC_LOG_INTERVAL_MS))
        return;

    if (source == DiagnosticSource::AirohaAg3335) {
        LOG_INFO("QZSS AG3335 2017/30s: frames=%lu valid=%lu invalid=%lu", static_cast<unsigned long>(airoha2017Frames),
                 static_cast<unsigned long>(airoha2017ValidFrames), static_cast<unsigned long>(airoha2017InvalidFrames));
    } else if (source == DiagnosticSource::CasicAt6668) {
        LOG_INFO("QZSS AT6668 QZQSM/30s: sentences=%lu empty=%lu badCK=%lu badFormat=%lu PAB=%lu/%lu CRC=%lu/%lu",
                 static_cast<unsigned long>(qzqsmSentences), static_cast<unsigned long>(qzqsmEmptySentences),
                 static_cast<unsigned long>(qzqsmChecksumErrors),
                 static_cast<unsigned long>(qzqsmFormatErrors), static_cast<unsigned long>(qzqsmPreambleMatches),
                 static_cast<unsigned long>(qzqsmPreambleRejects), static_cast<unsigned long>(qzqsmCrcMatches),
                 static_cast<unsigned long>(qzqsmCrcRejects));
    } else {
        LOG_INFO("QZSS L1S/30s: SFRBX=%lu badCK=%lu large=%lu badLen=%lu "
                 "otherSig=%lu L1S=%lu badWords=%lu "
                 "PAB=%lu/%lu CRC=%lu/%lu",
                 static_cast<unsigned long>(sfrbxMessages), static_cast<unsigned long>(sfrbxChecksumErrors),
                 static_cast<unsigned long>(sfrbxOversizeMessages), static_cast<unsigned long>(sfrbxLengthErrors),
                 static_cast<unsigned long>(nonL1sSfrbxMessages), static_cast<unsigned long>(l1sSfrbxMessages),
                 static_cast<unsigned long>(l1sWordCountErrors), static_cast<unsigned long>(l1sPreambleMatches),
                 static_cast<unsigned long>(l1sPreambleRejects), static_cast<unsigned long>(l1sCrcMatches),
                 static_cast<unsigned long>(l1sCrcRejects));
    }

    char messageTypeSummary[128] = {};
    size_t messageTypePosition = 0;
    for (uint8_t messageType = 0; messageType < 64; ++messageType) {
        const uint32_t count = l1sMessageTypeCounts[messageType];
        if (!count)
            continue;
        char entry[24];
        const int entryLength = std::snprintf(entry, sizeof(entry), "%u=%lu", static_cast<unsigned>(messageType),
                                              static_cast<unsigned long>(count));
        if (entryLength < 0 || static_cast<size_t>(entryLength) >= sizeof(entry))
            continue;
        const size_t separatorLength = messageTypePosition ? 1 : 0;
        if (messageTypePosition + separatorLength + static_cast<size_t>(entryLength) >= sizeof(messageTypeSummary)) {
            LOG_INFO("QZSS MT/30s: %s", messageTypeSummary);
            messageTypePosition = 0;
            messageTypeSummary[0] = '\0';
        }
        if (messageTypePosition)
            messageTypeSummary[messageTypePosition++] = ',';
        std::memcpy(messageTypeSummary + messageTypePosition, entry, static_cast<size_t>(entryLength));
        messageTypePosition += static_cast<size_t>(entryLength);
        messageTypeSummary[messageTypePosition] = '\0';
    }
    LOG_INFO("QZSS MT/30s: %s", messageTypePosition ? messageTypeSummary : "none");

    char satelliteSummary[768] = {};
    size_t position = 0;
    const bool satelliteReportFresh = hasSatelliteReport.load() &&
                                      !Throttle::hasElapsed(lastSatelliteReportMs.load(), 5000);
    for (uint8_t i = 0; i < MAX_MICHIBIKI_SV_ID; ++i) {
        const uint32_t validFrames = l1sFramesBySatellite[i];
        const uint8_t svId = i + 1;
        int length;
        if (source != DiagnosticSource::UbloxM10) {
            if (!validFrames)
                continue;
            length = std::snprintf(satelliteSummary + position, sizeof(satelliteSummary) - position,
                                   "%sSV%u MT43/44=%lu", position ? ", " : "", static_cast<unsigned>(192 + svId),
                                   static_cast<unsigned long>(validFrames));
        } else {
            const uint8_t cno = satelliteReportFresh ? diagnosticQzssCno[i].load() : 0;
            const uint32_t l1caMessages = qzssSfrbxBySatelliteSignal[i][QZSS_L1CA_SIG_ID];
            const uint32_t l1sMessages = qzssSfrbxBySatelliteSignal[i][QZSS_L1S_SIG_ID];
            if (!cno && !l1caMessages && !l1sMessages && !validFrames)
                continue;
            char cnoText[4] = "-";
            if (cno)
                std::snprintf(cnoText, sizeof(cnoText), "%u", static_cast<unsigned>(cno));
            length = std::snprintf(satelliteSummary + position, sizeof(satelliteSummary) - position,
                                   "%sSV%u C/N0=%s L1CA=%lu L1S=%lu ok=%lu", position ? ", " : "",
                                   static_cast<unsigned>(192 + svId), cnoText, static_cast<unsigned long>(l1caMessages),
                                   static_cast<unsigned long>(l1sMessages), static_cast<unsigned long>(validFrames));
        }
        if (length < 0 || static_cast<size_t>(length) >= sizeof(satelliteSummary) - position)
            break;
        position += static_cast<size_t>(length);
    }
    if (!position)
        std::strncpy(satelliteSummary, "NONE", sizeof(satelliteSummary) - 1);

    char lastL1SAge[16] = "never";
    char lastMtAge[16] = "never";
    if (hasValidL1S)
        std::snprintf(lastL1SAge, sizeof(lastL1SAge), "%lus", static_cast<unsigned long>((now - lastValidL1SMs) / 1000));
    if (hasMt43Or44)
        std::snprintf(lastMtAge, sizeof(lastMtAge), "%lus", static_cast<unsigned long>((now - lastMt43Or44Ms) / 1000));
    LOG_INFO("QZSS sats: %s; lastL1S=%s lastMT43/44=%s pwr=%s", satelliteSummary, lastL1SAge, lastMtAge, powerState);

    lastDiagnosticLogMs = now;
    airoha2017Frames = 0;
    airoha2017ValidFrames = 0;
    airoha2017InvalidFrames = 0;
    sfrbxMessages = 0;
    sfrbxChecksumErrors = 0;
    sfrbxOversizeMessages = 0;
    sfrbxLengthErrors = 0;
    nonL1sSfrbxMessages = 0;
    l1sSfrbxMessages = 0;
    l1sWordCountErrors = 0;
    l1sPreambleRejects = 0;
    l1sPreambleMatches = 0;
    l1sCrcRejects = 0;
    l1sCrcMatches = 0;
    qzqsmSentences = 0;
    qzqsmEmptySentences = 0;
    qzqsmChecksumErrors = 0;
    qzqsmFormatErrors = 0;
    qzqsmPreambleRejects = 0;
    qzqsmPreambleMatches = 0;
    qzqsmCrcRejects = 0;
    qzqsmCrcMatches = 0;
    std::memset(l1sMessageTypeCounts, 0, sizeof(l1sMessageTypeCounts));
    std::memset(l1sFramesBySatellite, 0, sizeof(l1sFramesBySatellite));
    std::memset(qzssSfrbxBySatelliteSignal, 0, sizeof(qzssSfrbxBySatelliteSignal));
}

void recordAirohaFrame2017(bool valid)
{
    ++airoha2017Frames;
    if (valid)
        ++airoha2017ValidFrames;
    else
        ++airoha2017InvalidFrames;
}

void setUbloxM10Detected(bool detected)
{
    m10Detected.store(detected);
    if (!detected) {
        hasCapturedSatellite.store(false);
        hasSatelliteReport.store(false);
        for (auto &satellite : qzssSatelliteData)
            satellite.store(0);
        for (auto &cno : diagnosticQzssCno)
            cno.store(0);
    }
}

bool setEnabled(bool value)
{
    loadSettings();
    if (enabled.load() == value)
        return true;

    const bool previous = enabled.load();
    enabled.store(value);
    if (!saveSettings()) {
        enabled.store(previous);
        LOG_WARN("Failed to save QZSS L1S setting");
        return false;
    }
    if (!value)
        cancelForwarding.store(true);
    else
        ensureChannelIfEnabled();
    hasCapturedSatellite.store(false);
    hasSatelliteReport.store(false);
    for (auto &satellite : qzssSatelliteData)
        satellite.store(0);
    for (auto &cno : diagnosticQzssCno)
        cno.store(0);
    parserResetPending.store(true);
    return true;
}

bool isForwardingEnabled()
{
    loadSettings();
    return LORA_FORWARDING_AVAILABLE && forwardingEnabled.load();
}

bool setForwardingEnabled(bool value)
{
    if (!LORA_FORWARDING_AVAILABLE)
        return !value;
    loadSettings();
    const bool previous = forwardingEnabled.exchange(value);
    if (previous == value)
        return true;
    if (!saveSettings()) {
        forwardingEnabled.store(previous);
        LOG_WARN("Failed to save QZSS forwarding setting");
        return false;
    }
    if (!value)
        cancelForwarding.store(true);
    return true;
}

bool isWakeOnMessageEnabled()
{
    loadSettings();
    return wakeOnMessageEnabled.load();
}

bool setWakeOnMessageEnabled(bool value)
{
    loadSettings();
    const bool previous = wakeOnMessageEnabled.exchange(value);
    if (previous == value)
        return true;
    if (!saveSettings()) {
        wakeOnMessageEnabled.store(previous);
        LOG_WARN("Failed to save QZSS message wake setting");
        return false;
    }
    return true;
}

void reset()
{
    parser.reset();
    hasCapturedSatellite.store(false);
    hasSatelliteReport.store(false);
    for (auto &satellite : qzssSatelliteData)
        satellite.store(0);
    for (auto &cno : diagnosticQzssCno)
        cno.store(0);
}

bool beginReceiveBatch()
{
    if (parserResetPending.exchange(false))
        parser.reset();
    return enabled.load();
}

bool consumeByte(uint8_t byte)
{
    switch (parser.state) {
    case ParserState::Sync1:
        if (byte != 0xB5)
            return false;
        parser.state = ParserState::Sync2;
        return true;
    case ParserState::Sync2:
        if (byte == 0x62) {
            parser.state = ParserState::Class;
            parser.checksumA = 0;
            parser.checksumB = 0;
        } else if (byte != 0xB5) {
            parser.reset();
        }
        return true;
    case ParserState::Class:
        parser.messageClass = byte;
        parser.checksum(byte);
        parser.state = ParserState::Id;
        return true;
    case ParserState::Id:
        parser.messageId = byte;
        parser.checksum(byte);
        parser.state = ParserState::LengthLow;
        return true;
    case ParserState::LengthLow:
        parser.length = byte;
        parser.checksum(byte);
        parser.state = ParserState::LengthHigh;
        return true;
    case ParserState::LengthHigh:
        parser.length |= static_cast<uint16_t>(byte) << 8;
        parser.checksum(byte);
        parser.position = 0;
        parser.payloadTooLarge = parser.length > sizeof(parser.payload);
        parser.state = parser.length ? ParserState::Payload : ParserState::ChecksumA;
        return true;
    case ParserState::Payload:
        if (!parser.payloadTooLarge)
            parser.payload[parser.position] = byte;
        parser.checksum(byte);
        if (++parser.position == parser.length)
            parser.state = ParserState::ChecksumA;
        return true;
    case ParserState::ChecksumA:
        parser.receivedChecksumA = byte;
        parser.state = ParserState::ChecksumB;
        return true;
    case ParserState::ChecksumB: {
        const bool checksumValid = parser.receivedChecksumA == parser.checksumA && byte == parser.checksumB;
        parser.logL1s(byte, checksumValid);
        if (parser.payloadTooLarge && parser.messageClass == 0x02 && parser.messageId == 0x13)
            ++sfrbxOversizeMessages;
        else if (!checksumValid) {
            if (parser.messageClass == 0x02 && parser.messageId == 0x13)
                ++sfrbxChecksumErrors;
        } else if (enabled.load()) {
            processUbxMessage();
        }
        parser.reset();
        return true;
    }
    }
    parser.reset();
    return false;
}
} // namespace QzssDcr
#endif
