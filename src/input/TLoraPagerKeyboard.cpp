#if defined(T_LORA_PAGER)

#include "TLoraPagerKeyboard.h"
#include "UptimeClock.h"
#include "main.h"
#include "mesh/Throttle.h"

#include <atomic>

#ifndef LEDC_BACKLIGHT_CHANNEL
#define LEDC_BACKLIGHT_CHANNEL 4
#endif

#ifndef LEDC_BACKLIGHT_BIT_WIDTH
#define LEDC_BACKLIGHT_BIT_WIDTH 8
#endif

#ifndef LEDC_BACKLIGHT_FREQ
#define LEDC_BACKLIGHT_FREQ 1000 // Hz
#endif

#define _TCA8418_COLS 10
#define _TCA8418_ROWS 4
#define _TCA8418_NUM_KEYS 31

namespace
{
std::atomic<uint8_t> keyboardBacklightBrightness{0};
bool keyboardBacklightPwmAttached = false;

bool initializeKeyboardBacklightPwm()
{
    if (keyboardBacklightPwmAttached)
        return true;

    pinMode(KB_BL_PIN, OUTPUT);
    digitalWrite(KB_BL_PIN, LOW);

#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
    keyboardBacklightPwmAttached = ledcAttach(KB_BL_PIN, LEDC_BACKLIGHT_FREQ, LEDC_BACKLIGHT_BIT_WIDTH);
#else
    ledcSetup(LEDC_BACKLIGHT_CHANNEL, LEDC_BACKLIGHT_FREQ, LEDC_BACKLIGHT_BIT_WIDTH);
    ledcAttachPin(KB_BL_PIN, LEDC_BACKLIGHT_CHANNEL);
    keyboardBacklightPwmAttached = true;
#endif
    if (!keyboardBacklightPwmAttached)
        LOG_WARN("Failed to attach keyboard backlight PWM on GPIO %u", KB_BL_PIN);
    return keyboardBacklightPwmAttached;
}

void writeKeyboardBacklight(uint32_t brightness)
{
    if (!initializeKeyboardBacklightPwm())
        return;
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
    ledcWrite(KB_BL_PIN, brightness);
#else
    ledcWrite(LEDC_BACKLIGHT_CHANNEL, brightness);
#endif
}
} // namespace

bool pagerKeyboardBacklightIsEnabled()
{
    return keyboardBacklightBrightness.load() > 0;
}

void pagerKeyboardBacklightSetEnabled(bool enabled)
{
    if (enabled && keyboardBacklightBrightness.load() == 0)
        keyboardBacklightBrightness.store(40);
    else if (!enabled)
        keyboardBacklightBrightness.store(0);
    writeKeyboardBacklight(keyboardBacklightBrightness.load());
}

using Key = TCA8418KeyboardBase::TCA8418Key;

constexpr uint8_t modifierRightShiftKey = 29 - 1; // keynum -1
constexpr uint8_t modifierRightShift = 0b0001;
constexpr uint8_t modifierSymKey = 21 - 1;
constexpr uint8_t modifierSym = 0b0010;
constexpr uint32_t MODIFIER_TIMEOUT_MS = 1500;

static unsigned char TLoraPagerTapMap[_TCA8418_NUM_KEYS][3] = {{'q', 'Q', '1'},
                                                               {'w', 'W', '2'},
                                                               {'e', 'E', '3'},
                                                               {'r', 'R', '4'},
                                                               {'t', 'T', '5'},
                                                               {'y', 'Y', '6'},
                                                               {'u', 'U', '7'},
                                                               {'i', 'I', '8'},
                                                               {'o', 'O', '9'},
                                                               {'p', 'P', '0'},
                                                               {'a', 'A', '*'},
                                                               {'s', 'S', '/'},
                                                               {'d', 'D', '+'},
                                                               {'f', 'F', '-'},
                                                               {'g', 'G', '='},
                                                               {'h', 'H', ':'},
                                                               {'j', 'J', '\''},
                                                               {'k', 'K', '"'},
                                                               {'l', 'L', '@'},
                                                               {Key::SELECT, 0x00, Key::TAB},
                                                               {0x00, 0x00, 0x00},
                                                               {'z', 'Z', '_'},
                                                               {'x', 'X', '$'},
                                                               {'c', 'C', ';'},
                                                               {'v', 'V', '?'},
                                                               {'b', 'B', '!'},
                                                               {'n', 'N', ','},
                                                               {'m', 'M', '.'},
                                                               {0x00, 0x00, 0x00},
                                                               {Key::BSP, 0x00, Key::ESC},
                                                               {' ', 0x00, Key::BL_TOGGLE}};

TLoraPagerKeyboard::TLoraPagerKeyboard() : TCA8418KeyboardBase(_TCA8418_ROWS, _TCA8418_COLS)
{
    reset();
}

void TLoraPagerKeyboard::reset(void)
{
    TCA8418KeyboardBase::reset();
    modifierFlag = 0;
    enableInterrupts();
    setBacklight(false);
}

void TLoraPagerKeyboard::trigger()
{
    const uint8_t count = keyCount();
    for (uint8_t i = 0; i < count; ++i) {
        // KEY_EVENT_A pops the oldest event and shifts the FIFO.
        const uint8_t event = readRegister(TCA8418_REG_KEY_EVENT_A);
        if (event == 0)
            break;
        if (event & 0x80)
            pressed(event & 0x7F);
    }
}

void TLoraPagerKeyboard::setBacklight(bool on)
{
    writeKeyboardBacklight(on ? keyboardBacklightBrightness.load() : 0);
}

bool TLoraPagerKeyboard::isBacklightEnabled() const
{
    return pagerKeyboardBacklightIsEnabled();
}

void TLoraPagerKeyboard::setBacklightEnabled(bool on)
{
    pagerKeyboardBacklightSetEnabled(on);
}

void TLoraPagerKeyboard::pressed(uint8_t key)
{
    if (state == Init || key == 0 || key > _TCA8418_NUM_KEYS)
        return;

    if (config.device.buzzer_mode == meshtastic_Config_DeviceConfig_BuzzerMode_ALL_ENABLED ||
        config.device.buzzer_mode == meshtastic_Config_DeviceConfig_BuzzerMode_SYSTEM_ONLY) {
        hapticFeedback();
    }

    if (modifierFlag && Throttle::hasElapsed(lastModifierMs, MODIFIER_TIMEOUT_MS))
        modifierFlag = 0;

    const uint8_t keyIndex = key - 1;
    if (keyIndex == modifierRightShiftKey || keyIndex == modifierSymKey) {
        modifierFlag ^= keyIndex == modifierRightShiftKey ? modifierRightShift : modifierSym;
        lastModifierMs = Time::getMillis();
        return;
    }

    const uint8_t column = (modifierFlag & modifierSym) ? 2 : ((modifierFlag & modifierRightShift) ? 1 : 0);
    const auto character = TLoraPagerTapMap[keyIndex][column];
    modifierFlag = 0;
    if (character == Key::BL_TOGGLE) {
        toggleBacklight();
        return;
    }

    queueEvent(character);
}

void TLoraPagerKeyboard::hapticFeedback()
{
    drv.setWaveform(0, 14); // strong buzz 100%
    drv.setWaveform(1, 0);  // end waveform
    drv.go();
}

// toggle brightness of the backlight in three steps
void TLoraPagerKeyboard::toggleBacklight(bool off)
{
    uint8_t currentBrightness = keyboardBacklightBrightness.load();
    if (off) {
        keyboardBacklightBrightness.store(0);
    } else {
        if (currentBrightness == 0) {
            keyboardBacklightBrightness.store(40);
        } else if (currentBrightness == 40) {
            keyboardBacklightBrightness.store(127);
        } else if (currentBrightness >= 127) {
            keyboardBacklightBrightness.store(0);
        }
    }
    LOG_DEBUG("Toggle backlight: %d", keyboardBacklightBrightness.load());

    setBacklight(true);
}

#endif
