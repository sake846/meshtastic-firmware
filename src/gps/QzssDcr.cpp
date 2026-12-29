#include "configuration.h"
#if defined(HAS_QZSS_DCR)
#if HAS_SCREEN || defined(MESHTASTIC_INCLUDE_NICHE_GRAPHICS)
#include "MessageStore.h"
#endif
#include "FSCommon.h"
#include "GPSLog.h"
#include "QzssDcr.h"
#include "QzssMessageFormat.h"
#include "QzssFrameBits.h"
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
constexpr uint8_t SETTINGS_VERSION = 5;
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
#if defined(M5STACK_UNITC6L) && defined(HAS_RGB_LED)
constexpr uint32_t QZSS_DCR_LED_ALERT_MS = 1000;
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
std::atomic<bool> compactDisplayEnabled{true};
std::atomic<bool> marineInfoExcluded{false};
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
    uint8_t displayFlags;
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

    const bool supportedVersion = (record.version == 1 && record.forwarding == 0 && record.displayFlags == 0) ||
                                  (record.version == 2 && record.displayFlags == 0) ||
                                  (record.version == 3 && record.displayFlags <= 1) ||
                                  (record.version == 4 && record.displayFlags <= 3) ||
                                  (record.version == SETTINGS_VERSION && record.displayFlags <= 7);
    if (bytesRead == sizeof(record) && record.magic == SETTINGS_MAGIC && supportedVersion) {
        enabled.store(record.enabled != 0);
        forwardingEnabled.store(record.version == 1 || record.forwarding == 1);
        if (record.version >= 3)
            wakeOnMessageEnabled.store((record.displayFlags & 1) != 0);
        if (record.version >= 4)
            compactDisplayEnabled.store((record.displayFlags & 2) != 0);
        if (record.version >= 5)
            marineInfoExcluded.store((record.displayFlags & 4) != 0);
    }
#endif
}

bool saveSettings()
{
#ifdef FSCom
    const SettingsRecord record = {SETTINGS_MAGIC, SETTINGS_VERSION, static_cast<uint8_t>(enabled.load()),
                                   static_cast<uint8_t>(forwardingEnabled.load()),
                                   static_cast<uint8_t>((wakeOnMessageEnabled.load() ? 1 : 0) |
                                                        (compactDisplayEnabled.load() ? 2 : 0) |
                                                        (marineInfoExcluded.load() ? 4 : 0))};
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

bool validateL1sFrame(const uint8_t *frame, uint32_t &preambleRejects, uint32_t &preambleMatches,
                      uint32_t &crcRejects, uint32_t &crcMatches)
{
    const uint8_t preamble = frame[0];
    if (preamble != L1S_PREAMBLES[0] && preamble != L1S_PREAMBLES[1] && preamble != L1S_PREAMBLES[2]) {
        ++preambleRejects;
        return false;
    }
    ++preambleMatches;
    if (crc24q(frame) != getBits(frame, 226, 24)) {
        ++crcRejects;
        return false;
    }
    ++crcMatches;
    return true;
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
    uint16_t visibleId;
    bool hasVisibleId;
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

void deferForwarding(uint32_t now)
{
    if (pendingReports.empty())
        return;
    if (const auto queued = queuedPacket.load(); queued && service->cancelSending(queued)) {
        queuedPacket.store(0);
        auto &front = pendingReports.front();
        front.nextPart = 0;
        front.due = now + static_cast<uint32_t>(random(FORWARD_WAIT_MS + 1));
    }
}

void wakeScreenForAlert(uint8_t channel)
{
    if (channel < channelFile.channels_count && channels.getByIndex(channel).settings.module_settings.is_muted)
        return;
    graphics::showMuiScreenForReceivedMessage();
    if (shouldWakeOnReceivedMessage())
        powerFSM.trigger(EVENT_RECEIVED_MSG);
}

void notifyNewReport(uint8_t channel)
{
    wakeScreenForAlert(channel);
    if (externalNotificationModule)
        externalNotificationModule->startNotification(false);
}

bool shouldDisplayReport(std::string_view firstPart)
{
    if (!marineInfoExcluded.load())
        return true;
    const auto firstLineEnd = firstPart.find('\n');
    if (firstLineEnd == firstPart.npos)
        return true;
    auto title = firstPart.substr(firstLineEnd + 1);
    title = title.substr(0, title.find('\n'));
    if (title.ends_with('\r'))
        title.remove_suffix(1);
    return title != "海洋情報" && !title.starts_with("海洋情報（");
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
    if (!shouldDisplayReport(incoming.parts[0].text))
        return;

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
        notifyNewReport(incoming.channel);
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
    const bool displayReport = !(marineInfoExcluded.load() && messageType == 43 && getBits(frame, 17, 4) == DCR_MARINE_HAZARD);
#if defined(M5STACK_UNITC6L) && defined(HAS_RGB_LED)
    if (ambientLightingThread && displayReport)
        ambientLightingThread->flashLighting(QZSS_DCR_LED_ALERT_MS, 255, 0, 0);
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
    if (!needsForwarding && (!displayReport || (cached && cached->displayComplete)))
        return;

    auto &messages = chatBuffers->decoded;
    messages.tailReserve = 0;
    if (!formatReport(frame, messageType, id, messages))
        return;
    if (needsForwarding && messages.length[messages.count - 1] + REPORT_ID_SUFFIX_SIZE >= DCR_CHAT_CAPACITY) {
        messages.tailReserve = REPORT_ID_SUFFIX_SIZE;
        if (!formatReport(frame, messageType, id, messages))
            return;
    }

    auto &report = chatBuffers->recent.remember(id);
    recentCacheDirty.store(true);

    if (displayReport && !report.displayComplete) {
        const bool firstDisplay = report.displayedParts == 0;
        bool displayed = false;
        const uint32_t latestRxTime = latestDisplayRxTime();
        const auto sender = qzssNodeRegistered ? MICHIBIKI_NODE_NUM : nodeDB->getNodeNum();
        for (uint8_t i = 0; i < messages.count; ++i) {
            const auto mask = partBit(i + 1);
            if (!(report.displayedParts & mask) &&
                publishChat({messages.text[i], messages.length[i]}, sender, channelIndex, false, 0,
                            orderedPartRxTime(latestRxTime, i, messages.count))) {
                report.displayedParts |= mask;
                displayed = true;
            }
        }
        report.displayComplete = allPartsDisplayed(report, messages.count);
        recentCacheDirty.store(true);
        if (firstDisplay && displayed)
            notifyNewReport(channelIndex);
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

    if (validateL1sFrame(frame, l1sPreambleRejects, l1sPreambleMatches, l1sCrcRejects, l1sCrcMatches))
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

    if (validateL1sFrame(frame, qzqsmPreambleRejects, qzqsmPreambleMatches, qzqsmCrcRejects, qzqsmCrcMatches))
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
        if ((!report || !report->displayComplete) && shouldDisplayReport(part.text) &&
            publishChat(part.text, packet.from, packet.channel, loRa, packet.id)) {
            if (report) {
                report->displayedParts |= 1;
                report->displayComplete = true;
                recentCacheDirty.store(true);
            }
            if (firstDisplay) {
                notifyNewReport(packet.channel);
            }
        }
        if (!part.hasId && loRa) {
            deferForwarding(now);
        }
        return;
    }

    auto incoming = std::find_if(incomingReports.begin(), incomingReports.end(), [&](const auto &report) {
        if (report.sender != packet.from || report.channel != packet.channel || report.loRa != loRa ||
            report.hasVisibleId != part.hasVisibleId)
            return false;
        if (!part.hasVisibleId)
            return report.dcx == part.dcx;
        if (report.visibleId != part.visibleId || report.total != part.total ||
            Throttle::hasElapsed(report.lastPartAt, MULTIPART_TIMEOUT_MS) ||
            (report.hasId && part.hasId && report.id != part.id))
            return false;
        const auto &received = report.parts[part.number - 1];
        return received.text.empty() || received.text == part.text;
    });
    if (!part.hasVisibleId && incoming != incomingReports.end() &&
        (incoming->total != part.total || Throttle::hasElapsed(incoming->lastPartAt, MULTIPART_TIMEOUT_MS) ||
         (part.number == 1 && !incoming->parts[0].text.empty() && incoming->parts[0].packetId != packet.id))) {
        incomingReports.erase(incoming);
        incoming = incomingReports.end();
    }
    if (incoming == incomingReports.end()) {
        if (incomingReports.size() == MAX_RECEIVED_REPORTS) {
            incomingReports.pop_front();
        }
        incomingReports.push_back({packet.from, packet.channel, part.total, loRa, part.dcx, now, 0, false,
                                   part.visibleId, part.hasVisibleId, {}});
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
    } else if (loRa) {
        deferForwarding(now);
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

bool isCompactDisplayEnabled()
{
    loadSettings();
    return compactDisplayEnabled.load();
}

bool setCompactDisplayEnabled(bool value)
{
    loadSettings();
    const bool previous = compactDisplayEnabled.exchange(value);
    if (previous == value)
        return true;
    if (!saveSettings()) {
        compactDisplayEnabled.store(previous);
        LOG_WARN("Failed to save QZSS compact display setting");
        return false;
    }
    return true;
}

bool isMarineInfoExcluded()
{
    loadSettings();
    return marineInfoExcluded.load();
}

bool setMarineInfoExcluded(bool value)
{
    loadSettings();
    const bool previous = marineInfoExcluded.exchange(value);
    if (previous == value || saveSettings())
        return true;
    marineInfoExcluded.store(previous);
    LOG_WARN("Failed to save QZSS marine information setting");
    return false;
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
