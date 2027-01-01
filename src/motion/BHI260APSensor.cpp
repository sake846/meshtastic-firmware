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
void BHI260APSensor::onAcceleration(uint8_t, const uint8_t *data, uint32_t size, uint64_t *timestamp, void *user_data)
{
    auto *self = static_cast<BHI260APSensor *>(user_data);
    ++self->accelerationCallbackCount;
    if (!data || size < 6 || !timestamp) {
        ++self->accelerationInvalidPayloadCount;
        self->resetPickupGesture();
        return;
    }

    bhy2_data_xyz acceleration{};
    bhy2_parse_xyz(data, &acceleration);
    // Use sensor time so samples read in one FIFO batch retain their spacing.
    constexpr uint64_t SENSOR_TICKS_PER_MS = 64;
    self->processPickupSample(acceleration.x, acceleration.y, acceleration.z, *timestamp / SENSOR_TICKS_PER_MS);
}

void BHI260APSensor::resetPickupGesture()
{
    pickupState = PickupState::WaitingForRest;
    hasStablePose = false;
}

void BHI260APSensor::processPickupSample(float x, float y, float z, uint64_t sampleMs)
{
    const float magnitude = sqrtf(x * x + y * y + z * z);
    if (magnitude < 0.001f) {
        resetPickupGesture();
        return;
    }

    x /= magnitude;
    y /= magnitude;
    z /= magnitude;

    ++accelerationSampleCount;
    lastAccelerationSampleMs = Time::getMillis();

    const float magnitudeG = magnitude * accelerationScale;
    const bool muiActive = config.display.displaymode == meshtastic_Config_DisplayConfig_DisplayMode_COLOR;
    const bool screenOn = muiActive ? !graphics::isMuiScreenSleeping() : screen && screen->isScreenOn();
    if (Throttle::hasElapsed(lastTiltStatusLogMs, 1000)) {
        lastTiltStatusLogMs = lastAccelerationSampleMs;
        LOG_DEBUG("BHI260AP pickup sample: enabled=%d screen=%s state=%d direction=%d,%d,%d magnitude=%d mg",
                  config.display.wake_on_tap_or_motion && tiltWakeReady, screenOn ? "on" : "off", static_cast<int>(pickupState),
                  static_cast<int>(x * 1000), static_cast<int>(y * 1000), static_cast<int>(z * 1000),
                  static_cast<int>(magnitudeG * 1000));
    }

    if (!config.display.wake_on_tap_or_motion || (!muiActive && !screen) || !tiltWakeReady || screenOn) {
        resetPickupGesture();
        return;
    }

    constexpr uint32_t MAX_SAMPLE_GAP_MS = 300;
    constexpr uint32_t REST_HOLD_MS = 2500;
    constexpr uint32_t PICKUP_WINDOW_MS = 2000;
    constexpr uint32_t VIEW_HOLD_MS = 300;
    constexpr float FLAT_Z_MIN = 0.9781f;      // cos(12 degrees)
    constexpr float VIEW_Z_MIN = 0.1736f;      // cos(80 degrees)
    constexpr float VIEW_Z_MAX = 0.9063f;      // cos(25 degrees)
    constexpr float STABLE_POSE_DOT = 0.9962f; // cos(5 degrees)
    constexpr float MAX_ACCELERATION_DELTA_G = 0.075f;

    if (Throttle::hasElapsedAt(sampleMs, lastPickupSampleMs, MAX_SAMPLE_GAP_MS))
        resetPickupGesture();
    lastPickupSampleMs = sampleMs;

    const bool quiet = fabsf(magnitudeG - 1.0f) <= MAX_ACCELERATION_DELTA_G;
    const bool flat = fabsf(z) >= FLAT_Z_MIN;
    const bool samePose = hasStablePose && stablePose[0] * x + stablePose[1] * y + stablePose[2] * z >= STABLE_POSE_DOT;
    if (pickupState == PickupState::Resting) {
        if (quiet && flat && samePose)
            return;
        restingZSign = copysignf(1.0f, stablePose[2]);
        pickupStartedMs = sampleMs;
        hasStablePose = false;
        pickupState = PickupState::Lifting;
    }

    const bool lifting = pickupState == PickupState::Lifting;
    const float viewingZ = z * restingZSign;
    if (lifting && (viewingZ <= 0.0f || Throttle::hasElapsedAt(sampleMs, pickupStartedMs, PICKUP_WINDOW_MS))) {
        resetPickupGesture();
        return;
    }

    const bool viewable = viewingZ >= VIEW_Z_MIN && viewingZ <= VIEW_Z_MAX;
    if (!quiet || (lifting ? !viewable : !flat)) {
        hasStablePose = false;
        return;
    }
    if (!hasStablePose || !samePose) {
        stablePose[0] = x;
        stablePose[1] = y;
        stablePose[2] = z;
        stablePoseSinceMs = sampleMs;
        hasStablePose = true;
        return;
    }

    if (!lifting) {
        if (Throttle::hasElapsedAt(sampleMs, stablePoseSinceMs, REST_HOLD_MS))
            pickupState = PickupState::Resting;
        return;
    }
    if (!Throttle::hasElapsedAt(sampleMs, stablePoseSinceMs, VIEW_HOLD_MS))
        return;

    LOG_INFO("BHI260AP pickup wake triggered (z=%d/1000)", static_cast<int>(viewingZ * 1000));
    resetPickupGesture();
    if (muiActive)
        graphics::wakeMuiScreenForMotion();
    wakeScreen();
}

void BHI260APSensor::setTiltWakeEnabled(bool enabled)
{
    constexpr uint8_t accelerometer = static_cast<uint8_t>(BoschSensorID::ACCEL_CORRECTED_WAKE_UP);
    sensor.removeResultEvent(accelerometer, onAcceleration);
    accelerationCallbackReady = false;
    lastPickupSampleMs = 0;
    resetPickupGesture();

    if (!enabled) {
        sensor.configure(accelerometer, 0, 0);
        tiltWakeReady = false;
        LOG_INFO("BHI260AP tilt wake disabled");
        return;
    }

    accelerationScale = sensor.getScaling(accelerometer);
    accelerationCallbackReady = sensor.onResultEvent(accelerometer, onAcceleration, this);
    tiltWakeReady = accelerationScale > 0.0f && accelerationCallbackReady && sensor.configure(accelerometer, 10.0f, 0);
    if (!tiltWakeReady) {
        sensor.removeResultEvent(accelerometer, onAcceleration);
        accelerationCallbackReady = false;
        sensor.configure(accelerometer, 0, 0);
        LOG_WARN("BHI260AP tilt wake unavailable (sensor setup failed)");
        return;
    }

    LOG_INFO("BHI260AP pickup wake enabled (accelerometer 10 Hz)");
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
        const bool hasSample = accelerationSampleCount > 0;
        const uint32_t sampleAgeMs = hasSample ? now - lastAccelerationSampleMs : 0;
        bool irqPending = false;
#ifdef BHI260AP_INT
        irqPending = BHI_IRQ;
#endif
        LOG_INFO("BHI260AP status: config=%d callback=%d ready=%d irq=%d polls=%lu callbacks=%lu invalid=%lu samples=%lu "
                 "sample_seen=%d sample_age_ms=%lu",
                 config.display.wake_on_tap_or_motion, accelerationCallbackReady, tiltWakeReady, irqPending,
                 static_cast<unsigned long>(sensorPollCount), static_cast<unsigned long>(accelerationCallbackCount),
                 static_cast<unsigned long>(accelerationInvalidPayloadCount), static_cast<unsigned long>(accelerationSampleCount),
                 hasSample, static_cast<unsigned long>(sampleAgeMs));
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
