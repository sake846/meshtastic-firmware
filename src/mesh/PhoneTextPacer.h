#pragma once

#include "mesh/generated/meshtastic/mesh.pb.h"
#include <atomic>
#include <cstdint>

class PhoneTextPacer
{
  public:
    void setEnabled(bool value);
    bool shouldDelay(const meshtastic_MeshPacket *p);
    void noteSent(const meshtastic_MeshPacket *p);
    bool consumeReady();

  private:
    std::atomic<bool> enabled{false};
    std::atomic<bool> pending{false};
    std::atomic<bool> previouslySent{false};
    std::atomic<uint32_t> lastSentMs{0};
};
