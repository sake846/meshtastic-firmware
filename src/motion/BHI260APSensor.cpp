#include "BHI260APSensor.h"

#if !defined(ARCH_STM32WL) && !MESHTASTIC_EXCLUDE_I2C && defined(HAS_BHI260AP) && __has_include(<SensorBHI260AP.hpp>)
#define BOSCH_BHI260_KLIO

#include "UptimeClock.h"
#include "detect/ScanI2CTwoWire.h"
#include "graphics/MuiScreen.h"
#include "mesh/Throttle.h"
#include <BoschFirmware.h>
#include <cstring>
#include <math.h>

#ifdef BHI260AP_INT
static volatile bool BHI_IRQ = false;
#endif

BHI260APSensor::BHI260APSensor(ScanI2C::FoundDevice foundDevice) : MotionSensor::MotionSensor(foundDevice) {}

#ifndef T_LORA_PAGER
void BHI260APSensor::onWristTilt(uint8_t, const uint8_t *, uint32_t, uint64_t *, void *user_data)
{
    static_cast<BHI260APSensor *>(user_data)->wakeRequested = true;
}
#endif
#ifdef T_LORA_PAGER
void BHI260APSensor::onGravityVector(uint8_t, const uint8_t *data, uint32_t size, uint64_t *, void *user_data)
{
    auto *self = static_cast<BHI260APSensor *>(user_data);
    ++self->gravityCallbackCount;
    if (!data || size < 6) {
        ++self->gravityInvalidPayloadCount;
        return;
    }

    bhy2_data_xyz gravity{};
    bhy2_parse_xyz(data, &gravity);
    // Only the direction is needed; normalization cancels the sensor's scale.
    self->processGravityVector(gravity.x, gravity.y, gravity.z);
}

void BHI260APSensor::processGravityVector(float x, float y, float z)
{
    const float magnitude = sqrtf(x * x + y * y + z * z);
    if (magnitude < 0.001f)
        return;

    x /= magnitude;
    y /= magnitude;
    z /= magnitude;

    ++gravityVectorCount;
    lastGravityVectorMs = Time::getMillis();

    const bool muiActive = config.display.displaymode == meshtastic_Config_DisplayConfig_DisplayMode_COLOR;
    const bool screenOn = muiActive ? !graphics::isMuiScreenSleeping() : screen && screen->isScreenOn();
    if (Throttle::hasElapsed(lastTiltStatusLogMs, 1000)) {
        lastTiltStatusLogMs = Time::getMillis();
        LOG_DEBUG("BHI260AP tilt sample: enabled=%d screen=%s ref=%d gravity=%d,%d,%d",
                  config.display.wake_on_tap_or_motion && tiltWakeReady, screenOn ? "on" : "off", hasTiltReference,
                  static_cast<int>(x * 1000), static_cast<int>(y * 1000), static_cast<int>(z * 1000));
    }

    if (!config.display.wake_on_tap_or_motion || (!muiActive && !screen) || !tiltWakeReady) {
        hasTiltReference = false;
        hasTiltGestureStart = false;
        peakTiltDegrees = 0.0f;
        return;
    }

    if (screenOn || !hasTiltReference) {
        const bool hadReference = hasTiltReference;
        referenceGravity[0] = x;
        referenceGravity[1] = y;
        referenceGravity[2] = z;
        hasTiltReference = true;
        hasTiltGestureStart = false;
        lastTiltReferenceUpdateMs = Time::getMillis();
        peakTiltDegrees = 0.0f;
        if (!hadReference)
            LOG_DEBUG("BHI260AP tilt wake reference captured");
        return;
    }

    constexpr float MIN_TILT_DEGREES = 60.0f;
    constexpr float RETURN_DEGREES = 30.0f;
    constexpr uint32_t MAX_TILT_RETURN_MS = 2000;
    constexpr uint32_t TILT_REFERENCE_REFRESH_MS = 10000;
    constexpr float RADIANS_TO_DEGREES = 57.2957795f;
    if (!hasTiltGestureStart && Throttle::hasElapsed(lastTiltReferenceUpdateMs, TILT_REFERENCE_REFRESH_MS)) {
        referenceGravity[0] = x;
        referenceGravity[1] = y;
        referenceGravity[2] = z;
        lastTiltReferenceUpdateMs = Time::getMillis();
        peakTiltDegrees = 0.0f;
        return;
    }
    const float fromReference = referenceGravity[0] * x + referenceGravity[1] * y + referenceGravity[2] * z;
    const float tiltDegrees = acosf(fmaxf(-1.0f, fminf(1.0f, fromReference))) * RADIANS_TO_DEGREES;
    peakTiltDegrees = fmaxf(peakTiltDegrees, tiltDegrees);
    if (!hasTiltGestureStart && peakTiltDegrees >= MIN_TILT_DEGREES) {
        tiltGestureStartedMs = Time::getMillis();
        hasTiltGestureStart = true;
    }
    if (hasTiltGestureStart && Throttle::hasElapsed(tiltGestureStartedMs, MAX_TILT_RETURN_MS + 1)) {
        referenceGravity[0] = x;
        referenceGravity[1] = y;
        referenceGravity[2] = z;
        lastTiltReferenceUpdateMs = Time::getMillis();
        hasTiltGestureStart = false;
        peakTiltDegrees = 0.0f;
        return;
    }
    if (peakTiltDegrees >= MIN_TILT_DEGREES && peakTiltDegrees - tiltDegrees >= RETURN_DEGREES) {
        LOG_INFO("BHI260AP tilt wake triggered (peak=%d deg, returned=%d deg)", static_cast<int>(peakTiltDegrees),
                 static_cast<int>(peakTiltDegrees - tiltDegrees));
        hasTiltReference = false;
        hasTiltGestureStart = false;
        peakTiltDegrees = 0.0f;
        if (muiActive)
            graphics::wakeMuiScreenForMotion();
        wakeScreen();
    }
}

void BHI260APSensor::setTiltWakeEnabled(bool enabled)
{
    constexpr uint8_t gravityVector = static_cast<uint8_t>(BoschSensorID::GRAVITY_VECTOR_WAKE_UP);
    sensor.removeResultEvent(gravityVector, onGravityVector);
    gravityCallbackReady = false;
    hasTiltReference = false;
    hasTiltGestureStart = false;
    peakTiltDegrees = 0.0f;

    if (!enabled) {
        sensor.configure(gravityVector, 0, 0);
        tiltWakeReady = false;
        LOG_INFO("BHI260AP tilt wake disabled");
        return;
    }

    gravityCallbackReady = sensor.onResultEvent(gravityVector, onGravityVector, this);
    tiltWakeReady = gravityCallbackReady && sensor.configure(gravityVector, 10.0f, 0);
    if (!tiltWakeReady) {
        sensor.removeResultEvent(gravityVector, onGravityVector);
        sensor.configure(gravityVector, 0, 0);
        LOG_WARN("BHI260AP tilt wake unavailable (sensor setup failed)");
        return;
    }

    LOG_INFO("BHI260AP tilt wake enabled (gravity stream 10 Hz)");
}
#endif
// https://github.com/lewisxhe/SensorLib/blob/master/examples/Sensors/IMU/BHI260AP_InterruptSettings/BHI260AP_InterruptSettings.ino

bool BHI260APSensor::init()
{
    const uint32_t startedAt = Time::getMillis();
    const auto address = static_cast<unsigned>(deviceAddress());
    LOG_INFO("Initializing BHI260AP sensor at 0x%02x", address);
    sensor.setFirmware(bosch_firmware_image, bosch_firmware_size, bosch_firmware_type);
    sensor.setBootFromFlash(bosch_firmware_type);
    if (sensor.begin(*ScanI2CTwoWire::fetchI2CBus(device.address), deviceAddress())) {
        sensor.setRemapAxes(SensorRemap::TOP_LAYER_BOTTOM_RIGHT_CORNER);
        BoschSensorInfo info = sensor.getSensorInfo();

        LOG_INFO("Product ID     : %02x\n", info.getProductId());
        LOG_INFO("Kernel version : %04u\n", info.getKernelVersion());
        LOG_INFO("User version   : %04u\n", info.getUserVersion());
        LOG_INFO("ROM version    : %04u\n", info.getRomVersion());
        LOG_INFO("Power state    : %s\n", (info.getHostStatus() & BHY2_HST_POWER_STATE) ? "sleeping" : "active");
        LOG_INFO("Host interface : %s\n", (info.getHostStatus() & BHY2_HST_HOST_PROTOCOL) ? "SPI" : "I2C");
        LOG_INFO("Feature status : 0x%02x\n", info.getFeatStatus());

        stepCounter = std::make_unique<SensorStepCounter>(sensor);

        // sensor.configAccelerometer(sensor.RANGE_2G, sensor.ODR_100HZ, sensor.BW_NORMAL_AVG4, sensor.PERF_CONTINUOUS_MODE);
        // sensor.enableAccelerometer();

#ifdef BHI260AP_INT
        // Defaults: active-high, level-triggered, push-pull, FIFO sources unmasked.
        InterruptConfig intConfig;
        sensor.configureInterrupt(intConfig);
        pinMode(BHI260AP_INT, INPUT);
        attachInterrupt(BHI260AP_INT, [] { BHI_IRQ = true; }, RISING);
#endif

#ifdef T_LORA_PAGER
        setTiltWakeEnabled(config.display.wake_on_tap_or_motion);
#else
        // Wrist tilt wakes the screen on boards that use the stock gesture.
        constexpr uint8_t wristTilt = static_cast<uint8_t>(BoschSensorID::WRIST_TILT_GESTURE);
        if (sensor.onResultEvent(wristTilt, onWristTilt, this) && sensor.configure(wristTilt, 1.0f, 0)) {
            LOG_DEBUG("BHI260AP wrist tilt wake enabled");
        } else {
            LOG_WARN("BHI260AP firmware has no wrist tilt gesture, motion wake unavailable");
        }
#endif

#ifdef T_LORA_PAGER
        stepCounterReady = stepCounter->enable(1.0, 1000);
#else
        stepCounterReady = stepCounter->enable(1.0, 0);
#endif
        if (!stepCounterReady)
            LOG_WARN("BHI260AP step counter unavailable");
        LOG_INFO("BHI260AP init ok after %lu ms", static_cast<unsigned long>(Time::getMillis() - startedAt));
        return true;
    }
    const char *error = sensor.getError();
    LOG_WARN("BHI260AP init failed at 0x%02x after %lu ms (SensorLib %.*s)", address,
             static_cast<unsigned long>(Time::getMillis() - startedAt), static_cast<int>(std::strcspn(error, "\n")), error);
    return false;
}

int32_t BHI260APSensor::runOnce()
{
#ifdef T_LORA_PAGER
    if (Throttle::hasElapsed(lastTiltPollLogMs, 5000)) {
        const uint32_t now = Time::getMillis();
        lastTiltPollLogMs = now;
        const bool hasVector = gravityVectorCount > 0;
        const uint32_t vectorAgeMs = hasVector ? now - lastGravityVectorMs : 0;
        bool irqPending = false;
#ifdef BHI260AP_INT
        irqPending = BHI_IRQ;
#endif
        LOG_INFO("BHI260AP status: config=%d callback=%d ready=%d irq=%d polls=%lu callbacks=%lu invalid=%lu vectors=%lu vector_seen=%d vector_age_ms=%lu",
                 config.display.wake_on_tap_or_motion, gravityCallbackReady, tiltWakeReady, irqPending,
                 static_cast<unsigned long>(sensorPollCount), static_cast<unsigned long>(gravityCallbackCount),
                 static_cast<unsigned long>(gravityInvalidPayloadCount), static_cast<unsigned long>(gravityVectorCount), hasVector,
                 static_cast<unsigned long>(vectorAgeMs));
    }
#endif

#ifdef BHI260AP_INT
#ifdef T_LORA_PAGER
    const int32_t interval = tiltWakeReady ? MOTION_SENSOR_CHECK_INTERVAL_MS : MOTION_SENSOR_IRQ_KEEPALIVE_MS;
    if (!BHI_IRQ && !Throttle::hasElapsed(lastPollMs, MOTION_SENSOR_IRQ_KEEPALIVE_MS))
        return interval;
    pollSensor();
    return interval;
#else
    // The INT line is the fast path; the keepalive keeps the step counter alive without it.
    if (!BHI_IRQ && !Throttle::hasElapsed(lastPollMs, MOTION_SENSOR_IRQ_KEEPALIVE_MS))
        return MOTION_SENSOR_CHECK_INTERVAL_MS;
    pollSensor();
    // Tick fast for tilt latency; without the INT line every tick would be an I2C drain.
    return MOTION_SENSOR_CHECK_INTERVAL_MS;
#endif
#else
    pollSensor();
    return 1000;
#endif
}

bool BHI260APSensor::pollSensor()
{
#ifdef T_LORA_PAGER
    ++sensorPollCount;
#endif
#ifdef BHI260AP_INT
    BHI_IRQ = false;
    lastPollMs = Time::getMillis();
#endif

    sensor.update();
    const bool stepUpdated = stepCounterReady && stepCounter->hasUpdated();
    if (stepUpdated) {
#ifdef MESHTASTIC_INCLUDE_INKHUD
        stepTracker().hardwareTotal(stepCounter->getStepCount());
#endif
#if !defined(MESHTASTIC_EXCLUDE_SCREEN) && HAS_SCREEN
        if (screen)
            screen->steps = stepCounter->getStepCount();
#endif
    }
#ifndef T_LORA_PAGER
    if (wakeRequested) {
        wakeRequested = false;
        wakeScreen();
    }
#endif
    return stepUpdated;
}

#endif
