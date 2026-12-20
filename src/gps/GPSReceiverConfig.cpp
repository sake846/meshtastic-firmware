#include "configuration.h"
#if !MESHTASTIC_EXCLUDE_GPS
#include "GPS.h"
#include "GPSLog.h"
#include "NodeDB.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "ubx.h"
#if defined(HAS_QZSS_DCR)
#include "L1sParser.h"
#include "QzssDcr.h"
#endif
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>

namespace
{
template <typename T, size_t N> constexpr size_t array_count(const T (&)[N])
{
    return N;
}
} // namespace

#if defined(HAS_QZSS_DCR)
bool GPS::isL1sReceptionActive() const
{
    return supportsL1sReception() && config.position.gps_mode == meshtastic_Config_PositionConfig_GpsMode_ENABLED &&
           QzssDcr::isEnabled();
}

bool GPS::configureAg3335Qzss(bool receive)
{
    _serial_gps->write(receive ? "$PAIR420,1*21\r\n" : "$PAIR420,0*20\r\n");
    return getACK("$PAIR001,420,0*", 600) == GNSS_RESPONSE_OK;
}

bool GPS::configureAt6668Qzss(bool receive)
{
    _serial_gps->write(receive ? "$PCAS04,FF*29\r\n" : "$PCAS04,7F*58\r\n");
    delay(100);

    const uint8_t messageConfig[] = {0x4E, 0x19, static_cast<uint8_t>(receive ? 1 : 0), 0x00};
    const uint8_t length = makeCASPacket(0x06, 0x01, sizeof(messageConfig), messageConfig);
    _serial_gps->write(UBXscratch, length);
    if (getACKCas(0x06, 0x01, 500) != GNSS_RESPONSE_OK)
        return false;

    static const char *const signalReply[] = {"TXT,01,01,02,SM="};
    std::string reply;
    _serial_gps->write("$PCAS06,4*1F\r\n");
    if (getACKAny(signalReply, array_count(signalReply), 600, nullptr, &reply) != GNSS_RESPONSE_OK) {
        LOG_WARN("AT6668 QZSS L1S signal mask query timed out");
        return true;
    }
    const char *start = reply.c_str() + reply.find("SM=") + 3;
    char *end = nullptr;
    const unsigned long mask = strtoul(start, &end, 16);
    if (end - start != 8 || (*end != ',' && *end != '*')) {
        LOG_WARN("AT6668 QZSS L1S signal mask reply invalid");
        return true;
    }
    const bool l1s = (mask & (1UL << 22)) != 0;
    LOG_INFO("AT6668 QZSS L1S tracking: %s (signal mask %08lX)", l1s ? "enabled" : "disabled", mask);
    return l1s == receive;
}

bool GPS::detectAt6668L1s()
{
    static const char *const chipIds[] = {"TXT,01,01,02,IC=AT6668-", "TXT,01,01,02,IC=AT6668,", "TXT,01,01,02,IC=AT6668*"};
    clearBuffer();
    _serial_gps->write("$PCAS06,6*1D\r\n");
    if (getACKAny(chipIds, array_count(chipIds), 600) == GNSS_RESPONSE_OK) {
        LOG_INFO("AT6668 detected by chip identity");
        return true;
    }

    static const char *const firmwareIds[] = {"SW=URANUS6,V6.3.8.0*", "SW=URANUS6,V6.3.8.0,"};
    _serial_gps->write("$PCAS06,0*1B\r\n");
    if (getACKAny(firmwareIds, array_count(firmwareIds), 600) == GNSS_RESPONSE_OK) {
        LOG_INFO("AT6668 L1S firmware detected: URANUS6 V6.3.8.0");
        return true;
    }

    // A one-shot poll identifies QZQSM support without enabling periodic output.
    const uint8_t poll[] = {0x4E, 0x19, 0xFF, 0xFF};
    const uint8_t length = makeCASPacket(0x06, 0x01, sizeof(poll), poll);
    _serial_gps->write(UBXscratch, length);
    static const char *const prefix[] = {"$QZQSM,"};
    if (getACKAny(prefix, array_count(prefix), 1200) == GNSS_RESPONSE_OK) {
        LOG_INFO("AT6668 L1S detected by QZQSM poll");
        return true;
    }
    return false;
}
#endif

bool GPS::continueM10Setup()
{
    struct Command {
        const uint8_t *data;
        const char *description;
        uint16_t timeoutMs;
        uint8_t size;
        uint8_t id;
        bool clearBefore;
    };
    constexpr auto command = [](const auto &data, const char *description, uint16_t timeoutMs = 300, bool clearBefore = false,
                                uint8_t id = 0x8A) {
        return Command{data, description, timeoutMs, sizeof(data), id, clearBefore};
    };
    static constexpr Command commands[] = {
        command(_message_VALSET_DISABLE_NMEA_RAM, "disable NMEA messages in M10 RAM", 300, true),
        command(_message_VALSET_DISABLE_NMEA_BBR, "disable NMEA messages in M10 BBR", 300, true),
        command(_message_VALSET_DISABLE_TXT_INFO_RAM, "disable Info messages for M10 GPS RAM", 300, true),
        command(_message_VALSET_DISABLE_TXT_INFO_BBR, "disable Info messages for M10 GPS BBR", 300, true),
        command(_message_VALSET_PM_RAM, "enable powersave for M10 GPS RAM"),
        command(_message_VALSET_PM_BBR, "enable powersave for M10 GPS BBR"),
        command(_message_VALSET_ITFM_RAM, "enable jam detection M10 GPS RAM"),
        command(_message_VALSET_ITFM_BBR, "enable jam detection M10 GPS BBR"),
        command(_message_VALSET_DISABLE_SBAS_RAM, "disable SBAS M10 GPS RAM"),
        command(_message_VALSET_DISABLE_SBAS_BBR, "disable SBAS M10 GPS BBR"),
        command(_message_VALSET_ENABLE_NMEA_BBR, "enable messages for M10 GPS BBR"),
        command(_message_VALSET_ENABLE_NMEA_RAM, "enable messages for M10 GPS RAM", 500),
#if defined(HAS_QZSS_DCR)
        command(_message_VALSET_QZSS_DCR_ENABLE, "apply QZSS L1S/SFRBX/NAV-SAT receiver config", 500, true),
#endif
        command(_message_SAVE_10, "save GNSS module config", 2000, false, 0x09),
    };
    constexpr uint32_t ACK_POLL_MS = 20;
    constexpr uint32_t SETTLE_MS = 750;
    constexpr uint8_t CFG_CLASS = 0x06;

    const auto &step = commands[m10CommandIndex];
    const uint32_t now = Time::getMillis();
#if defined(HAS_QZSS_DCR)
    const bool settingQzss = step.data == _message_VALSET_QZSS_DCR_ENABLE;
    if (m10SetupPhase == M10SetupPhase::Settling && QzssDcr::isEnabled() &&
        (step.data == _message_VALSET_PM_RAM || step.data == _message_VALSET_PM_BBR)) {
        if (++m10CommandIndex == array_count(commands)) {
            m10SetupPhase = M10SetupPhase::Idle;
            m10CommandIndex = 0;
            return true;
        }
        currentDelay = 1;
        return false;
    }
#endif
    if (m10SetupPhase == M10SetupPhase::Settling) {
        if (!Throttle::deadlinePassedAt(now, m10Deadline)) {
            currentDelay = m10Deadline - now;
            return false;
        }
        if (step.clearBefore)
            clearBuffer();
        const uint8_t *data = step.data;
#if defined(HAS_QZSS_DCR)
        if (settingQzss) {
            m10QzssReceptionEnabled = QzssDcr::isEnabled();
            if (!m10QzssReceptionEnabled)
                data = _message_VALSET_QZSS_DCR_DISABLE;
        }
#endif
        const uint8_t length = makeUBXPacket(CFG_CLASS, step.id, step.size, data);
        m10Ack.reset(CFG_CLASS, step.id);
        _serial_gps->write(UBXscratch, length);
        m10Deadline = Time::getMillis() + step.timeoutMs;
        m10SetupPhase = M10SetupPhase::Ack;
        currentDelay = ACK_POLL_MS;
        return false;
    }

    GPS_RESPONSE response = GNSS_RESPONSE_NONE;
    for (int pending = std::min(_serial_gps->available(), 256); pending > 0 && response == GNSS_RESPONSE_NONE; --pending) {
        const int byte = _serial_gps->read();
        if (byte < 0)
            break;
        response = m10Ack.consume(static_cast<uint8_t>(byte));
    }
    if (response == GNSS_RESPONSE_NONE && !Throttle::deadlinePassedAt(now, m10Deadline)) {
        currentDelay = std::min(ACK_POLL_MS, m10Deadline - now);
        return false;
    }

    if (response != GNSS_RESPONSE_OK) {
        LOG_WARN(failMessage, step.description);
#if defined(HAS_QZSS_DCR)
        if (settingQzss) {
            qzssDcrConfigRetries.store(0);
            qzssDcrConfigPending.store(true);
        }
#endif
    } else if (step.id == 0x09) {
        LOG_INFO("GNSS module config saved");
    }
#if defined(HAS_QZSS_DCR)
    else if (settingQzss) {
        LOG_INFO("QZSS L1S/SFRBX/NAV-SAT config ACK: %s", m10QzssReceptionEnabled ? "enabled" : "disabled");
        qzssDcrConfigRetries.store(0);
        qzssDcrConfigPending.store(QzssDcr::isEnabled() != m10QzssReceptionEnabled);
    }
#endif

    if (++m10CommandIndex == array_count(commands)) {
        m10SetupPhase = M10SetupPhase::Idle;
        m10CommandIndex = 0;
        return true;
    }
    m10Deadline = Time::getMillis() + SETTLE_MS;
    m10SetupPhase = M10SetupPhase::Settling;
    currentDelay = SETTLE_MS;
    return false;
}

#if defined(HAS_QZSS_DCR) || defined(T_DECK) || defined(T_LORA_PAGER)
bool GPS::respondsAsM10()
{
    uint8_t response[768] = {};
    const uint8_t length = makeUBXPacket(0x0A, 0x04, 0, nullptr);
    _serial_gps->write(UBXscratch, length);
    const uint16_t responseLength = getACK(response, sizeof(response), 0x0A, 0x04, 900);
    return responseLength >= 40 && memcmp(&response[30], "000A0000", 8) == 0;
}
#endif


#if defined(HAS_QZSS_DCR)
int32_t GPS::processQzssReceiverConfig()
{
    if (qzssDcrConfigPending.load() && supportsL1sReception() && isGpsSerialInitialized() && _serial_gps &&
        config.position.gps_mode == meshtastic_Config_PositionConfig_GpsMode_ENABLED) {
        const bool qzssReceptionEnabled = QzssDcr::isEnabled();
#if defined(ARCH_ESP32)
        if (gnssModel == GNSS_MODEL_UBLOX10)
            setQzssUartWake(false);
#endif
        if (powerState != GPS_ACTIVE && powerState != GPS_IDLE) {
            up();
            return 500;
        }
        qzssDcrConfigPending.store(false);
        constexpr uint8_t MAX_QZSS_CONFIG_RETRIES = 5;
        const uint8_t attempt = qzssDcrConfigRetries.load();
        if (attempt > 0 && gnssModel != GNSS_MODEL_AG3335) {
            _serial_gps->write(0xFF);
            delay(50);
        }
        clearBuffer();

        bool applied;
        if (gnssModel == GNSS_MODEL_AG3335) {
            qzssL1sParser = {};
            applied = configureAg3335Qzss(qzssReceptionEnabled);
        } else if (gnssModel == GNSS_MODEL_AT6668) {
            qzqsmParser = {};
            applied = configureAt6668Qzss(qzssReceptionEnabled);
        } else {
            const uint8_t *setting = qzssReceptionEnabled ? _message_VALSET_QZSS_DCR_ENABLE : _message_VALSET_QZSS_DCR_DISABLE;
            const uint8_t packetLength = makeUBXPacket(0x06, 0x8A, sizeof(_message_VALSET_QZSS_DCR_ENABLE), setting);
            _serial_gps->write(UBXscratch, packetLength);
            applied = getACK(0x06, 0x8A, 1000) == GNSS_RESPONSE_OK;
        }

        if (QzssDcr::isEnabled() != qzssReceptionEnabled) {
            qzssDcrConfigRetries.store(0);
            qzssDcrConfigPending.store(true);
            return 1;
        }
        if (applied) {
            LOG_INFO("QZSS L1S receiver config ACK: %s", qzssReceptionEnabled ? "enabled" : "disabled");
        } else if (attempt + 1 < MAX_QZSS_CONFIG_RETRIES) {
            qzssDcrConfigRetries.store(attempt + 1);
            qzssDcrConfigPending.store(true);
            LOG_WARN("Failed to update QZSS L1S receiver setting (attempt %u/%u); retrying",
                     static_cast<unsigned>(attempt + 1), static_cast<unsigned>(MAX_QZSS_CONFIG_RETRIES));
            return 1000;
        } else {
            LOG_WARN("Failed to update QZSS L1S receiver setting after %u attempts", static_cast<unsigned>(MAX_QZSS_CONFIG_RETRIES));
        }
        qzssDcrConfigRetries.store(0);
        return 750;
    }
    return 0;
}
#endif

#if defined(HAS_QZSS_DCR)
void GPS::setQzssDcrEnabled(bool enabled)
{
    if (QzssDcr::isEnabled() == enabled || !QzssDcr::setEnabled(enabled))
        return;

    qzssDcrConfigRetries.store(0);
    qzssDcrConfigPending.store(true);
    if (enabled && config.position.gps_mode == meshtastic_Config_PositionConfig_GpsMode_ENABLED)
        this->enabled = true;
    if (!GPSInitFinished || this->enabled) {
        setIntervalFromNow(0);
        concurrency::mainDelay.interrupt();
    }
}

#if defined(T_DECK) || defined(T_LORA_PAGER)
bool GPS::requestM10Reset()
{
    const auto status = m10ResetStatus.load();
    if (status == M10ResetStatus::Requested || status == M10ResetStatus::Running)
        return false;
    if (!_serial_gps || config.position.gps_mode == meshtastic_Config_PositionConfig_GpsMode_NOT_PRESENT) {
        m10ResetStatus.store(M10ResetStatus::Unavailable);
        return false;
    }

    m10ResetStatus.store(M10ResetStatus::Requested);
    enabled = true;
    setIntervalFromNow(0);
    concurrency::mainDelay.interrupt();
    return true;
}
#endif

void QzssDcr::setReceptionEnabled(bool enabled)
{
    if (gps)
        gps->setQzssDcrEnabled(enabled);
    else
        QzssDcr::setEnabled(enabled);
}
#endif
#endif // Exclude GPS
