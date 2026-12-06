#include "BHI260APSensor.h"

#if !defined(ARCH_STM32WL) && !MESHTASTIC_EXCLUDE_I2C && defined(HAS_BHI260AP) && __has_include(<SensorBHI260AP.hpp>)
#define BOSCH_BHI260_KLIO

#include "UptimeClock.h"
#include "detect/ScanI2CTwoWire.h"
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
void BHI260APSensor::onGravityVector(uint8_t, const uint8_t *data, uint32_t size, uint64_t *timestamp,
                                     void *user_data)
{
    if (!data || size < 6 || !timestamp)
        return;

    auto *self = static_cast<BHI260APSensor *>(user_data);
    bhy2_data_xyz gravity{};
    bhy2_parse_xyz(data, &gravity);
    self->processGravityVector(gravity.x * self->gravityScale, gravity.y * self->gravityScale,
                               gravity.z * self->gravityScale, *timestamp);
}

void BHI260APSensor::processGravityVector(float x, float y, float z, uint64_t timestamp)
{
    const float magnitude = sqrtf(x * x + y * y + z * z);
    if (magnitude < 0.001f)
        return;

    x /= magnitude;
    y /= magnitude;
    z /= magnitude;

    if (!config.display.wake_on_tap_or_motion || !screen || screen->isScreenOn() || !tiltWakeReady) {
        hasTiltReference = false;
        tiltReturnPending = false;
        return;
    }

    if (!hasTiltReference) {
        referenceGravity[0] = x;
        referenceGravity[1] = y;
        referenceGravity[2] = z;
        hasTiltReference = true;
        return;
    }

    if (!tiltReturnPending) {
        const float fromReference = referenceGravity[0] * x + referenceGravity[1] * y + referenceGravity[2] * z;
        if (fromReference <= 0.5f) {
            tiltedGravity[0] = x;
            tiltedGravity[1] = y;
            tiltedGravity[2] = z;
            tiltStartedAt = timestamp;
            tiltReturnPending = true;
        }
        return;
    }

    constexpr uint64_t tiltReturnWindowTicks = 3 * 1000 * 64; // BHI timestamps use 15.625 us ticks.
    if (timestamp - tiltStartedAt > tiltReturnWindowTicks) {
        hasTiltReference = false;
        tiltReturnPending = false;
        return;
    }

    const float fromTilt = tiltedGravity[0] * x + tiltedGravity[1] * y + tiltedGravity[2] * z;
    if (fromTilt <= 0.5f) {
        hasTiltReference = false;
        tiltReturnPending = false;
        wakeScreen();
    }
}

void BHI260APSensor::setTiltWakeEnabled(bool enabled)
{
    constexpr uint8_t gravityVector = static_cast<uint8_t>(BoschSensorID::GRAVITY_VECTOR_WAKE_UP);
    if (enabled == tiltWakeReady)
        return;

    if (enabled) {
        gravityScale = sensor.getScaling(gravityVector);
        tiltWakeReady = sensor.onResultEvent(gravityVector, onGravityVector, this) &&
                        sensor.configure(gravityVector, 25.0f, 1000);
        if (!tiltWakeReady) {
            sensor.removeResultEvent(gravityVector, onGravityVector);
            LOG_WARN("BHI260AP gravity stream unavailable, tilt-return wake disabled");
        }
    } else {
        sensor.removeResultEvent(gravityVector, onGravityVector);
        sensor.configure(gravityVector, 0, 0);
        tiltWakeReady = false;
        hasTiltReference = false;
        tiltReturnPending = false;
    }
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
        // Existing Pager configs predate this gesture and may still have wake-on-motion disabled.
        config.display.wake_on_tap_or_motion = true;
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
#ifdef BHI260AP_INT
#ifdef T_LORA_PAGER
    if (!BHI_IRQ && !Throttle::hasElapsed(lastPollMs, MOTION_SENSOR_IRQ_KEEPALIVE_MS))
        return MOTION_SENSOR_IRQ_KEEPALIVE_MS;
    pollSensor();
    return MOTION_SENSOR_IRQ_KEEPALIVE_MS;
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
