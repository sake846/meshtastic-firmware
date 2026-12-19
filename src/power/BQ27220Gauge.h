#pragma once

#include "configuration.h"
#if defined(HAS_PPM) && HAS_PPM && defined(HAS_BQ27220)
#include "BQ27220Config.h"

class BQ27220Gauge
{
  public:
    void runOnce();
    void flush();
    bool isReady() const { return gaugeReady; }
    int getBatteryPercent();
    uint16_t getVoltage();
    void reportChargeTime(bool isCharging, bool vbusIn);

  private:
    // Retry a soldered gauge from the power thread before giving up.
    static constexpr uint8_t BQ27220_INIT_ATTEMPTS = 3;
    static constexpr uint32_t BQ27220_RETRY_INTERVAL_MS = 60 * 1000;
    static constexpr uint32_t BQ27220_I2C_TIMEOUT_MS = 50;
    static constexpr char BQ27220_PERSIST_PATH[] = "/prefs/bq27220.dat";
    static constexpr uint32_t BQ27220_PERSIST_CHECK_INTERVAL_MS = 15UL * 60UL * 1000UL;

    bool gaugeReady = false;
    uint8_t gaugeAttemptsLeft = BQ27220_INIT_ATTEMPTS;
    uint32_t lastGaugeAttemptMs = 0;
#ifdef BQ27220_USE_GAUGE_SOC
    bool gaugeSocReady = false;
    uint8_t gaugeConfigAttemptsLeft = BQ27220_INIT_ATTEMPTS;
    uint32_t lastGaugeConfigAttemptMs = 0;
    bool persistedLoaded = false;
    bool hasPersistedState = false;
    meshtastic::bq27220::PersistedState persistedState = {};
    uint16_t lastObservedCycles = 0;
    uint32_t lastPersistCheckMs = 0;
#endif

    static bool probeGauge();
    static bool writeGaugeBytes(const uint8_t *data, size_t len);
    static bool readGaugeBytes(uint8_t reg, uint8_t *out, size_t len);
    static bool readGaugeU16(uint8_t reg, uint16_t &out);
    static bool writeGaugeSubCmd(uint16_t subCmd);
#ifdef BQ27220_USE_GAUGE_SOC
    meshtastic::bq27220::Profile makeGaugeProfile() const;
    void loadPersistedState(const meshtastic::bq27220::Profile &profile);
    bool savePersistedState(const meshtastic::bq27220::PersistedState &state) const;
    void syncGaugeConfig();
    void checkAndPersistGaugeState(bool forceNow);
#endif
};
#endif
