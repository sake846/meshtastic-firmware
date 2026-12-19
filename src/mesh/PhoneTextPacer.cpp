#include "PhoneTextPacer.h"
#include "Throttle.h"
#include "UptimeClock.h"

namespace
{
constexpr uint32_t PHONE_TEXT_PACKET_INTERVAL_MS = 1000;

bool isPhoneTextPacket(const meshtastic_MeshPacket *p)
{
    return p && p->which_payload_variant == meshtastic_MeshPacket_decoded_tag &&
           p->decoded.portnum == meshtastic_PortNum_TEXT_MESSAGE_APP;
}
} // namespace

void PhoneTextPacer::setEnabled(bool value)
{
    const bool wasEnabled = enabled.exchange(value);
    if (value && !wasEnabled) {
        previouslySent = false;
        pending = false;
    } else if (!value) {
        pending = false;
        previouslySent = false;
    }
}

bool PhoneTextPacer::shouldDelay(const meshtastic_MeshPacket *p)
{
    if (!enabled.load() || !isPhoneTextPacket(p) || !previouslySent.load())
        return false;

    if (Throttle::isWithinTimespanMs(lastSentMs.load(), PHONE_TEXT_PACKET_INTERVAL_MS)) {
        pending.store(true);
        return true;
    }

    pending.store(false);
    return false;
}

void PhoneTextPacer::noteSent(const meshtastic_MeshPacket *p)
{
    if (!enabled.load() || !isPhoneTextPacket(p))
        return;

    lastSentMs.store(Time::getMillis());
    previouslySent.store(true);
    pending.store(false);
}

bool PhoneTextPacer::consumeReady()
{
    return enabled.load() && pending.load() && previouslySent.load() &&
           Throttle::hasElapsed(lastSentMs.load(), PHONE_TEXT_PACKET_INTERVAL_MS) && pending.exchange(false);
}
