#pragma once
#include "UptimeClock.h"
#include "concurrency/LockGuard.h"
#include "configuration.h"
#include "mesh/Throttle.h"
#include "sleep.h"
#include <cstdlib>
#include <memory>

#ifdef HAS_I2S
#include <AudioFileSourcePROGMEM.h>
#include <AudioGeneratorRTTTL.h>
#include <AudioOutputI2S.h>
#include <ESP8266SAM.h>
#include "mesh/generated/meshtastic/rtttl.pb.h"
#include <cstring>

#if !MESHTASTIC_EXCLUDE_RTTTL && !MESHTASTIC_EXCLUDE_EXTERNALNOTIFICATION
extern meshtastic_RTTTLConfig rtttlConfig;
#endif

// Variants can use AUDIO_AMP_ENABLE(on) to power the amplifier around playback.
#ifdef USE_PCA95X5
#include PCA95X5_INC
extern PCA95X5_CLS io;
#endif

#ifdef USE_MCP23017
#include "platform/esp32/ExtensionIOMCP23017.h"
#endif

#ifndef AUDIO_OUTPUT_GAIN
#define AUDIO_OUTPUT_GAIN 0.2f
#endif

#ifndef AUDIO_MAX_RTTTL_GAIN
#define AUDIO_MAX_RTTTL_GAIN 1.0f
#endif

class AudioThread
{
  public:
    AudioThread()
    {
        audioOut.SetPinout(DAC_I2S_BCK, DAC_I2S_WS, DAC_I2S_DOUT, DAC_I2S_MCLK);
        audioOut.SetGain(AUDIO_OUTPUT_GAIN);
        if (xTaskCreate(runTask, "Audio", 4096, this, 2, &task) != pdPASS)
            std::abort();
        sleepObserver.observe(&preflightSleep);
    }

    void beginRttl(const void *data, uint32_t len)
    {
        concurrency::LockGuard guard(&playbackLock);
        if (!i2sRtttl && startRttl(data, len))
            xTaskNotifyGive(task);
    }

    void playRttlBlocking(const void *data, uint32_t len)
    {
        concurrency::LockGuard guard(&playbackLock);
        if (i2sRtttl || !startRttl(data, len))
            return;
        while (serviceRttl())
            vTaskDelay(1);
    }

    bool isPlaying()
    {
        concurrency::LockGuard guard(&playbackLock);
        return i2sRtttl != nullptr;
    }

    void stop()
    {
        concurrency::LockGuard guard(&playbackLock);
        stopRttl();
    }

    void readAloud(const char *text)
    {
        concurrency::LockGuard guard(&playbackLock);
        stopRttl();
        ampEnable(true);
        if (!audioOut.begin()) {
            ampEnable(false);
            return;
        }
        playLeadIn();
        auto sam = std::unique_ptr<ESP8266SAM>(new ESP8266SAM);
        sam->Say(&audioOut, text);
        setCPUFast(false);
        audioOut.stop();
        ampEnable(false);
    }

  private:
#ifdef AUDIO_RTTTL_SAMPLE_RATE
    static constexpr int SAMPLE_RATE = AUDIO_RTTTL_SAMPLE_RATE;
#else
    static constexpr int SAMPLE_RATE = 22050;
#endif
    static constexpr int DMA_BUFFER_COUNT = 8;
    static constexpr int DMA_FRAMES_PER_BUFFER = 128; // Configured by AudioOutputI2S.
    static constexpr uint32_t DMA_DRAIN_MS =
        (DMA_BUFFER_COUNT * DMA_FRAMES_PER_BUFFER * 1000 + SAMPLE_RATE - 1) / SAMPLE_RATE + 1;

    class RtttlOutput : public AudioOutputI2S
    {
      public:
        RtttlOutput() : AudioOutputI2S(1, EXTERNAL_I2S, DMA_BUFFER_COUNT) {}

        bool ConsumeSample(int16_t sample[2]) override
        {
            full = !AudioOutputI2S::ConsumeSample(sample);
            return !full;
        }

        bool full = false;
    };

    bool startRttl(const void *data, uint32_t len)
    {
        const float gain = rtttlGain(data, len);
        ampEnable(gain > 0.0f);
#ifdef AUDIO_AMP_SETTLE_MS
        ampEnabledAt = Time::getMillis();
#endif
        setCPUFast(true);
        audioOut.SetGain(gain);
        rtttlFile = std::make_unique<AudioFileSourcePROGMEM>(data, len);
        i2sRtttl = std::make_unique<AudioGeneratorRTTTL>();
        i2sRtttl->SetRate(SAMPLE_RATE);
        if (!i2sRtttl->begin(rtttlFile.get(), &audioOut)) {
            stopRttl();
            return false;
        }
        playLeadIn();
        return true;
    }

    void stopRttl()
    {
        if (!i2sRtttl)
            return;

        i2sRtttl->stop();
        i2sRtttl.reset();
        rtttlFile.reset();
        setCPUFast(false);
        ampEnable(false);
    }

    bool serviceRttl()
    {
        if (!i2sRtttl)
            return false;

        if (i2sRtttl->isRunning()) {
#ifdef AUDIO_AMP_SETTLE_MS
            if (!Throttle::hasElapsed(ampEnabledAt, AUDIO_AMP_SETTLE_MS))
                return true;
#endif
            // The library yields after each note, even if the DMA queue has room.
            audioOut.full = false;
            while (i2sRtttl->loop()) {
                if (audioOut.full)
                    return true;
            }
            drainStarted = Time::getMillis();
        } else if (Throttle::hasElapsed(drainStarted, DMA_DRAIN_MS)) {
            // Stopping clears the DMA queue, so wait for the last note to play.
            stopRttl();
            return false;
        }
        return true;
    }

    static void runTask(void *arg)
    {
        auto &audio = *static_cast<AudioThread *>(arg);
        for (;;) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            for (;;) {
                {
                    concurrency::LockGuard guard(&audio.playbackLock);
                    if (!audio.serviceRttl())
                        break;
                }
                vTaskDelay(1);
            }
        }
    }

    int onSleep(void *deepSleep) { return !deepSleep && isPlaying(); }

    static bool parseRtttlVolume(const char *rtttl, uint32_t len, uint32_t &volume)
    {
        for (uint32_t i = 0; i + 3 < len && rtttl[i] != ':'; ++i) {
            if (rtttl[i] != '~' || rtttl[i + 1] != 'v' || rtttl[i + 2] != '=')
                continue;

            uint32_t parsed = 0;
            uint32_t j = i + 3;
            while (j < len && rtttl[j] >= '0' && rtttl[j] <= '9') {
                parsed = parsed * 10 + static_cast<uint32_t>(rtttl[j++] - '0');
                if (parsed > 100)
                    parsed = 100;
            }
            if (j > i + 3) {
                volume = parsed;
                return true;
            }
            break;
        }
        return false;
    }

    static float rtttlGain(const void *data, uint32_t len)
    {
        const auto *rtttl = static_cast<const char *>(data);
        if (len >= 7 && std::strncmp(rtttl, "Silent:", 7) == 0)
            return 0.0f;

        uint32_t volume = 50;
        if (!parseRtttlVolume(rtttl, len, volume)) {
#if !MESHTASTIC_EXCLUDE_RTTTL && !MESHTASTIC_EXCLUDE_EXTERNALNOTIFICATION
            if (std::strncmp(rtttlConfig.ringtone, "Silent:", 7) == 0)
                return 0.0f;
            parseRtttlVolume(rtttlConfig.ringtone, strnlen(rtttlConfig.ringtone, sizeof(rtttlConfig.ringtone)), volume);
#endif
        }
        if (volume == 0)
            return 0.0f;

        const float norm = static_cast<float>(volume) / 100.0f;
        const float curved = AUDIO_MAX_RTTTL_GAIN * (0.15f * norm + 0.85f * norm * norm);
        return (curved < (1.0f / 64.0f)) ? (1.0f / 64.0f) : curved;
    }

    static void ampEnable(bool on)
    {
#ifdef AUDIO_AMP_ENABLE
        AUDIO_AMP_ENABLE(on);
#else
        (void)on;
#endif
    }

    // Some codecs need silent frames after power-up to avoid clipping the start.
    void playLeadIn()
    {
#ifdef AUDIO_TAKE_LEAD_IN_MS
        const uint32_t leadInMs = AUDIO_TAKE_LEAD_IN_MS();
        if (!leadInMs)
            return;
        const uint32_t until = Time::timerEndsAtMillis(leadInMs);
        int16_t silence[2] = {0, 0};
        while (!Throttle::deadlinePassed(until)) {
            if (!audioOut.ConsumeSample(silence))
                delay(1);
        }
#endif
    }

    concurrency::Lock playbackLock;
    TaskHandle_t task = nullptr;
    CallbackObserver<AudioThread, void *> sleepObserver = CallbackObserver<AudioThread, void *>(this, &AudioThread::onSleep);
    RtttlOutput audioOut;
    std::unique_ptr<AudioFileSourcePROGMEM> rtttlFile;
    std::unique_ptr<AudioGeneratorRTTTL> i2sRtttl;
#ifdef AUDIO_AMP_SETTLE_MS
    uint32_t ampEnabledAt = 0;
#endif
    uint32_t drainStarted = 0;
};

#endif
