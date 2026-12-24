#include "TCA8418KeyboardBase.h"
#include <cstdint>

uint8_t pagerKeyboardBacklightGetBrightness();
void pagerKeyboardBacklightSetBrightness(uint8_t brightness);
void pagerKeyboardBacklightSetLightSleepKeepAlive(bool enabled);
void pagerKeyboardBacklightStoreBrightness();
bool pagerKeyboardBacklightIsEnabled();
void pagerKeyboardBacklightSetEnabled(bool enabled);

class TLoraPagerKeyboard : public TCA8418KeyboardBase
{
  public:
    TLoraPagerKeyboard();
    void reset(void) override;
    void trigger(void) override;
    void setBacklight(bool on) override;
    bool isBacklightEnabled() const override;
    void setBacklightEnabled(bool on) override;
    virtual ~TLoraPagerKeyboard() {}

  protected:
    void pressed(uint8_t key) override;
    void hapticFeedback(void);
    void toggleBacklight(bool off = false);

  private:
    uint8_t modifierFlag = 0;
    uint32_t lastModifierMs = 0;
};
