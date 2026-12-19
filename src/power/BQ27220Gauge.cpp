#include "BQ27220Gauge.h"
#if defined(HAS_PPM) && HAS_PPM && defined(HAS_BQ27220)
#include "SafeFile.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "bq27220.h"
#ifdef ARCH_ESP32
#include <esp32-hal-i2c.h>
#endif

#ifdef BQ27220_USE_GAUGE_SOC
#ifndef BQ27220_TAPER_CURRENT_MA
#define BQ27220_TAPER_CURRENT_MA 180
#endif
static_assert(BQ27220_DESIGN_CAPACITY > 0 && BQ27220_DESIGN_CAPACITY <= 32767,
              "BQ27220_DESIGN_CAPACITY must be in [1, 32767] mAh");
static_assert(BQ27220_TAPER_CURRENT_MA > 0 && BQ27220_TAPER_CURRENT_MA <= 1000,
              "BQ27220_TAPER_CURRENT_MA must be in [1, 1000] mA");
#ifdef BQ25896_TERM_CURRENT_MA
static_assert(BQ27220_TAPER_CURRENT_MA > BQ25896_TERM_CURRENT_MA,
              "BQ27220_TAPER_CURRENT_MA must exceed BQ25896_TERM_CURRENT_MA so charge termination can qualify");
#endif
#endif

bool BQ27220Gauge::probeGauge()
{
#ifdef ARCH_ESP32
    // Use esp32-hal-i2c directly to hold the bus lock atomically across threads/cores.
    return i2cWrite(0, BQ27220_I2C_ADDRESS, nullptr, 0, BQ27220_I2C_TIMEOUT_MS) == ESP_OK;
#else
    Wire.beginTransmission(BQ27220_I2C_ADDRESS);
    return Wire.endTransmission() == 0;
#endif
}

bool BQ27220Gauge::writeGaugeBytes(const uint8_t *data, size_t len)
{
#ifdef ARCH_ESP32
    return i2cWrite(0, BQ27220_I2C_ADDRESS, data, len, BQ27220_I2C_TIMEOUT_MS) == ESP_OK;
#else
    Wire.beginTransmission(BQ27220_I2C_ADDRESS);
    Wire.write(data, len);
    return Wire.endTransmission(true) == 0;
#endif
}

bool BQ27220Gauge::readGaugeBytes(uint8_t reg, uint8_t *out, size_t len)
{
#ifdef ARCH_ESP32
    size_t rxCount = 0;
    return i2cWriteReadNonStop(0, BQ27220_I2C_ADDRESS, &reg, 1, out, len, BQ27220_I2C_TIMEOUT_MS, &rxCount) == ESP_OK &&
           rxCount == len;
#else
    Wire.beginTransmission(BQ27220_I2C_ADDRESS);
    Wire.write(reg);
    if (Wire.endTransmission(true) != 0)
        return false;
    if (Wire.requestFrom(BQ27220_I2C_ADDRESS, static_cast<uint8_t>(len)) != len ||
        static_cast<size_t>(Wire.available()) < len)
        return false;
    for (size_t i = 0; i < len; i++)
        out[i] = static_cast<uint8_t>(Wire.read());
    return true;
#endif
}

bool BQ27220Gauge::readGaugeU16(uint8_t reg, uint16_t &out)
{
    uint8_t buf[2] = {0, 0};
    if (!readGaugeBytes(reg, buf, sizeof(buf)))
        return false;
    out = static_cast<uint16_t>((static_cast<uint16_t>(buf[1]) << 8) | buf[0]);
    return true;
}

bool BQ27220Gauge::writeGaugeSubCmd(uint16_t subCmd)
{
    const uint8_t buf[3] = {
        CommandControl,
        static_cast<uint8_t>(subCmd & 0xFF),
        static_cast<uint8_t>((subCmd >> 8) & 0xFF),
    };
    return writeGaugeBytes(buf, sizeof(buf));
}

#ifdef BQ27220_USE_GAUGE_SOC
meshtastic::bq27220::Profile BQ27220Gauge::makeGaugeProfile() const
{
    meshtastic::bq27220::Profile profile = {};
    profile.designCapacityMah = BQ27220_DESIGN_CAPACITY;
    profile.minValidFccMah = BQ27220_DESIGN_CAPACITY / 3;
    profile.seedFccMah = hasPersistedState ? persistedState.learnedFccMah : 0;
    profile.taperCurrentMa = BQ27220_TAPER_CURRENT_MA;
    return profile;
}

void BQ27220Gauge::loadPersistedState(const meshtastic::bq27220::Profile &profile)
{
    if (persistedLoaded)
        return;
    persistedLoaded = true;
#ifdef FSCom
    uint8_t buf[meshtastic::bq27220::PERSIST_RECORD_SIZE] = {};
    size_t bytesRead = 0;
    bool exists = false;
    {
        concurrency::LockGuard g(spiLock);
        exists = FSCom.exists(BQ27220_PERSIST_PATH);
        if (exists) {
            File f = FSCom.open(BQ27220_PERSIST_PATH, FILE_O_READ);
            if (f) {
                bytesRead = f.read(buf, sizeof(buf));
                f.close();
            }
        }
    }
    if (!exists)
        return;
    meshtastic::bq27220::PersistedState decoded = {};
    if (bytesRead == sizeof(buf) && meshtastic::bq27220::decodePersistedState(buf, bytesRead, profile, decoded)) {
        hasPersistedState = true;
        persistedState = decoded;
        LOG_INFO("BQ27220 loaded persisted FCC seed: %u mAh (cycles=%u)", decoded.learnedFccMah, decoded.totalCycles);
    } else {
        LOG_WARN("BQ27220 ignoring invalid persisted state at %s", BQ27220_PERSIST_PATH);
    }
#else
    (void)profile;
#endif
}

bool BQ27220Gauge::savePersistedState(const meshtastic::bq27220::PersistedState &state) const
{
#ifdef FSCom
    uint8_t buf[meshtastic::bq27220::PERSIST_RECORD_SIZE] = {};
    if (!meshtastic::bq27220::encodePersistedState(state, buf, sizeof(buf)))
        return false;

    {
        concurrency::LockGuard g(spiLock);
        FSCom.mkdir("/prefs");
    }
    SafeFile file(BQ27220_PERSIST_PATH, true);
    size_t written = 0;
    {
        concurrency::LockGuard g(spiLock);
        written = file.write(buf, sizeof(buf));
    }
    return (written == sizeof(buf)) && file.close();
#else
    (void)state;
    return false;
#endif
}

void BQ27220Gauge::syncGaugeConfig()
{
    if (!gaugeReady || gaugeSocReady || gaugeConfigAttemptsLeft == 0)
        return;
    if (gaugeConfigAttemptsLeft < BQ27220_INIT_ATTEMPTS &&
        Throttle::isWithinTimespanMs(lastGaugeConfigAttemptMs, BQ27220_RETRY_INTERVAL_MS))
        return;

    lastGaugeConfigAttemptMs = Time::getMillis();
    gaugeConfigAttemptsLeft--;

    meshtastic::bq27220::Profile profile = makeGaugeProfile();
    loadPersistedState(profile);
    profile.seedFccMah = hasPersistedState ? persistedState.learnedFccMah : 0;

    const meshtastic::bq27220::Bus bus = {
        nullptr,
        [](void *, const uint8_t *data, size_t len) { return writeGaugeBytes(data, len); },
        [](void *, uint8_t reg, uint8_t *out, size_t len) { return readGaugeBytes(reg, out, len); },
        [](void *, uint32_t ms) { delay(ms); },
        [](void *, uint32_t us) { delayMicroseconds(us); },
    };

    const auto res = meshtastic::bq27220::verifyAndSync(bus, profile);
    if (res.ok()) {
        gaugeSocReady = true;
        uint16_t soc = 0, cycles = 0;
        BQ27220BatteryStatus battStatus = {};
        (void)readGaugeU16(CommandStateOfCharge, soc);
        (void)readGaugeU16(CommandBatteryStatus, battStatus.full);
        if (readGaugeU16(CommandCycleCount, cycles))
            lastObservedCycles = cycles;
        lastPersistCheckMs = Time::getMillis();
        if (res.status == meshtastic::bq27220::SyncStatus::Verified) {
            LOG_INFO("BQ27220 config verified (warm boot, skipped CFGUPDATE): fcc=%u mAh soc=%u%% fc=%d", res.fccAfter, soc,
                     (int)battStatus.reg.FC);
        } else {
            LOG_INFO(
                "BQ27220 config updated: entries=%u first=0x%04x(0x%04x->0x%04x) seededFcc=%d fcc=%u->%u mAh soc=%u%% fc=%d",
                res.updatedCount, res.firstMismatchAddr, res.firstMismatchActual, res.firstMismatchExpected,
                (int)res.seededFcc, res.fccBefore, res.fccAfter, soc, (int)battStatus.reg.FC);
        }
    } else {
        LOG_WARN("BQ27220 config sync failed: %s addr=0x%04x (%d retries left); using OCV fallback",
                 meshtastic::bq27220::syncStatusName(res.status), res.failedAddress, (int)gaugeConfigAttemptsLeft);
    }
}

void BQ27220Gauge::checkAndPersistGaugeState(bool forceNow)
{
    if (!gaugeReady || !gaugeSocReady)
        return;
    if (!forceNow && Throttle::isWithinTimespanMs(lastPersistCheckMs, BQ27220_PERSIST_CHECK_INTERVAL_MS))
        return;

    lastPersistCheckMs = Time::getMillis();

    uint16_t liveDesign = 0, liveFcc = 0, liveCycles = 0;
    if (!readGaugeU16(CommandDesignCapacity, liveDesign) || !readGaugeU16(CommandFullChargeCapacity, liveFcc) ||
        !readGaugeU16(CommandCycleCount, liveCycles))
        return;

    const meshtastic::bq27220::Profile profile = makeGaugeProfile();
    if (liveDesign != profile.designCapacityMah) {
        LOG_WARN("BQ27220 mid-session POR detected (design=%u mAh != %u); re-syncing", liveDesign, profile.designCapacityMah);
        gaugeSocReady = false;
        gaugeConfigAttemptsLeft = 1;
        if (!forceNow)
            syncGaugeConfig();
        return;
    }

    meshtastic::bq27220::PersistedState nextState = {};
    if (meshtastic::bq27220::shouldPersistState(profile, hasPersistedState, persistedState, liveDesign, liveFcc, liveCycles,
                                                lastObservedCycles, nextState)) {
        if (savePersistedState(nextState)) {
            hasPersistedState = true;
            persistedState = nextState;
            lastObservedCycles = liveCycles;
            LOG_INFO("BQ27220 persisted learned state: fcc=%u mAh cycles=%u", nextState.learnedFccMah, nextState.totalCycles);
        } else {
            LOG_WARN("BQ27220 failed to persist learned state to %s", BQ27220_PERSIST_PATH);
        }
    } else if (liveCycles < lastObservedCycles) {
        lastObservedCycles = liveCycles;
    }
}
#endif

void BQ27220Gauge::runOnce()
{
    if (!gaugeReady) {
        if (gaugeAttemptsLeft == 0)
            return;
        if (gaugeAttemptsLeft < BQ27220_INIT_ATTEMPTS &&
            Throttle::isWithinTimespanMs(lastGaugeAttemptMs, BQ27220_RETRY_INTERVAL_MS))
            return;

        lastGaugeAttemptMs = Time::getMillis();
        gaugeAttemptsLeft--;

        // Probe first: an absent or sleeping gauge costs one transaction.
        if (!probeGauge()) {
            LOG_WARN("BQ27220 not responding at 0x%x", BQ27220_I2C_ADDRESS);
            return;
        }

        // Verify the BQ27220 identity and exit any stale CFGUPDATE without issuing a
        // hardware reset or overwriting Data Memory with foreign CEDV tables.
        if (!writeGaugeSubCmd(Control_DEVICE_NUMBER)) {
            LOG_WARN("BQ27220 device ID request failed (%d retries left)", (int)gaugeAttemptsLeft);
            return;
        }
        delay(15);
        uint16_t devId = 0;
        if (!readGaugeU16(CommandMACData, devId) || devId != BQ27220_DEVICE_ID) {
            LOG_WARN("BQ27220 unexpected device ID 0x%04x (%d retries left)", devId, (int)gaugeAttemptsLeft);
            return;
        }

        BQ27220OperationStatus opStatus = {};
        if (!readGaugeU16(CommandOperationStatus, opStatus.full) || opStatus.full == 0xFFFF) {
            LOG_WARN("BQ27220 operation status read failed (%d retries left)", (int)gaugeAttemptsLeft);
            return;
        }
        if (opStatus.reg.CFGUPDATE) {
            if (!writeGaugeSubCmd(Control_EXIT_CFG_UPDATE)) {
                LOG_WARN("BQ27220 exit CFGUPDATE failed (%d retries left)", (int)gaugeAttemptsLeft);
                return;
            }
            delay(50);
            if (!readGaugeU16(CommandOperationStatus, opStatus.full) || opStatus.full == 0xFFFF || opStatus.reg.CFGUPDATE) {
                LOG_WARN("BQ27220 stuck in CFGUPDATE (%d retries left)", (int)gaugeAttemptsLeft);
                return;
            }
        }
        if (!opStatus.reg.INITCOMP) {
            LOG_WARN("BQ27220 init not complete yet (%d retries left)", (int)gaugeAttemptsLeft);
            return;
        }
#ifndef BQ27220_USE_GAUGE_SOC
        if (opStatus.reg.SEC != Bq27220OperationStatusSecSealed && writeGaugeSubCmd(Control_SEALED)) {
            delay(5);
        }
#endif

        gaugeReady = true;
#ifdef BQ27220_USE_GAUGE_SOC
        syncGaugeConfig();
#endif
        uint16_t mv = 0, design = 0, full = 0, rem = 0, rawCurr = 0, rawAvgCurr = 0;
        (void)readGaugeU16(CommandVoltage, mv);
        (void)readGaugeU16(CommandDesignCapacity, design);
        (void)readGaugeU16(CommandFullChargeCapacity, full);
        (void)readGaugeU16(CommandRemainingCapacity, rem);
        const bool hasCurr = readGaugeU16(CommandCurrent, rawCurr);
        const bool hasAvgCurr = readGaugeU16(CommandAverageCurrent, rawAvgCurr);
        LOG_INFO("BQ27220 ready: voltage=%u mV design=%u mAh full=%u mAh rem=%u mAh curr=%d mA avg=%d mA", mv, design, full,
                 rem, hasCurr ? static_cast<int>(static_cast<int16_t>(rawCurr)) : 0,
                 hasAvgCurr ? static_cast<int>(static_cast<int16_t>(rawAvgCurr)) : 0);
        return;
    }
#ifdef BQ27220_USE_GAUGE_SOC
    if (!gaugeSocReady) {
        syncGaugeConfig();
    } else {
        checkAndPersistGaugeState(false);
    }
#endif
}

void BQ27220Gauge::flush()
{
#ifdef BQ27220_USE_GAUGE_SOC
    checkAndPersistGaugeState(true);
#endif
}

int BQ27220Gauge::getBatteryPercent()
{
#ifdef BQ27220_USE_GAUGE_SOC
    if (gaugeReady && gaugeSocReady) {
        uint16_t soc = 0;
        if (readGaugeU16(CommandStateOfCharge, soc) && soc <= 100)
            return static_cast<int>(soc);
    }
#endif
    return -1;
}

uint16_t BQ27220Gauge::getVoltage()
{
    uint16_t mv = 0;
    if (gaugeReady && readGaugeU16(CommandVoltage, mv) && mv > 0 && mv != 0xFFFF)
        return mv;
    return 0;
}

void BQ27220Gauge::reportChargeTime(bool isCharging, bool vbusIn)
{
    uint16_t val = 0;
    if (isCharging) {
        if (readGaugeU16(CommandTimeToFull, val))
            LOG_TRACE("BQ27220 time to full charge: %u min", val);
    } else if (!vbusIn) {
        uint16_t rem = 0;
        if (readGaugeU16(CommandTimeToEmpty, val) && readGaugeU16(CommandRemainingCapacity, rem))
            LOG_TRACE("BQ27220 time to empty: %u min (%u mAh)", val, rem);
    }
}
#endif
