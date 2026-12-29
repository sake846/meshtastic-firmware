#pragma once

#include <cstddef>
#include <cstdint>

struct _meshtastic_MeshPacket;

namespace QzssDcr
{
inline constexpr char SETTINGS_FILE_NAME[] = "/prefs/qzss_dcr.dat";
inline constexpr uint8_t MAX_QZSS_SATELLITES = 10;
inline constexpr uint32_t MICHIBIKI_NODE_NUM = 0x515A5301;
inline constexpr uint32_t MICHIBIKI_NODE_NUM_BASE = MICHIBIKI_NODE_NUM - 1;

struct SatelliteStatus {
    uint8_t svId;
    uint8_t cno;
};

struct SatelliteReceptionStatus {
    uint8_t cno;
    uint8_t messageType;
    uint32_t lastL1SAgeSeconds;
    bool hasL1S;
};

enum class DiagnosticSource : uint8_t { UbloxM10, AirohaAg3335, CasicAt6668 };

bool setupChannel(bool createIfMissing);
void ensureChannelIfEnabled();
void begin();
bool isEnabled();
bool isForwardingEnabled();
bool setForwardingEnabled(bool enabled);
bool isWakeOnMessageEnabled();
bool setWakeOnMessageEnabled(bool enabled);
bool isCompactDisplayEnabled();
bool setCompactDisplayEnabled(bool enabled);
bool isMarineInfoExcluded();
bool setMarineInfoExcluded(bool excluded);
bool isMeshText(const _meshtastic_MeshPacket &packet);
void handleMeshText(const _meshtastic_MeshPacket &packet);
bool isUbloxM10Detected();
bool getCapturedSatellite(uint8_t &svId, uint8_t *ageSeconds = nullptr);
bool getSatelliteStatus(SatelliteStatus *satellites, uint8_t &count);
bool getLastSatelliteCno(uint8_t svId, uint8_t &cno);
bool getSatelliteReceptionStatus(uint8_t svId, SatelliteReceptionStatus &status);
void logDiagnostics(const char *powerState, DiagnosticSource source);
void recordAirohaFrame2017(bool valid);
void setUbloxM10Detected(bool detected);
bool setEnabled(bool enabled);
void setReceptionEnabled(bool enabled);
void handleAirohaL1sMessage(uint8_t prn, uint8_t messageType, const uint8_t *data);
void handleQzqsmMessage(uint8_t satelliteId, const uint8_t *frame, std::size_t length);
void recordEmptyQzqsm();
void recordQzqsmParseError(bool checksumError);
void reset();
bool beginReceiveBatch();
bool consumeByte(uint8_t byte);
} // namespace QzssDcr
