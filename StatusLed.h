#pragma once

// Status indication with the on-board LED (GPIO 2 on most ESP32-WROOM DevKit boards).
// Patterns are driven by a 50 ms Ticker (esp_timer task), so they keep running
// while loop() is blocked by HTTP requests, sensor conversion or the config portal.

#include <Arduino.h>
#include <Ticker.h>

#ifndef STATUS_LED_PIN
#define STATUS_LED_PIN 2
#endif
#ifndef STATUS_LED_ACTIVE_LOW
#define STATUS_LED_ACTIVE_LOW 0
#endif

enum class LedMode : uint8_t {
    Off,
    Connecting,   // slow blink 1 Hz: WiFi link is down, reconnecting
    NoUplink,     // double blink every 2 s: associated, but gateway does not answer
    Online,       // short heartbeat every 5 s: everything is fine
    Portal,       // fast blink 5 Hz: configuration access point "FireplaceRemote" is active
    Solid         // steady light (BOOT held long enough for factory reset)
};

namespace StatusLed {

const uint32_t TICK_MS = 50;

static Ticker ticker;
static volatile LedMode mode = LedMode::Off;
static volatile LedMode overrideMode = LedMode::Off;
static volatile bool overrideActive = false;
static volatile uint32_t tick = 0;
static volatile uint32_t flashTicks = 0;

static inline void write(bool on)
{
    digitalWrite(STATUS_LED_PIN, (on ^ STATUS_LED_ACTIVE_LOW) ? HIGH : LOW);
}

static void onTick()
{
    uint32_t t = tick++;

    if (flashTicks > 0) {
        flashTicks--;
        write(true);
        return;
    }

    bool on = false;
    switch (overrideActive ? overrideMode : mode) {
        case LedMode::Connecting: on = (t % 20) < 10; break;
        case LedMode::NoUplink:   { uint32_t p = t % 40; on = (p < 2) || (p >= 4 && p < 6); } break;
        case LedMode::Online:     on = (t % 100) < 2; break;
        case LedMode::Portal:     on = (t % 4) < 2; break;
        case LedMode::Solid:      on = true; break;
        default:                  on = false; break;
    }
    write(on);
}

static void begin()
{
    pinMode(STATUS_LED_PIN, OUTPUT);
    write(false);
    ticker.attach_ms(TICK_MS, onTick);
}

static void set(LedMode m)
{
    if (mode != m) {
        mode = m;
        tick = 0;  // start the new pattern from its beginning
    }
}

// Temporary pattern on top of the network status (button hold countdown)
static void setOverride(LedMode m)
{
    if (!overrideActive || overrideMode != m) {
        overrideMode = m;
        overrideActive = true;
        tick = 0;
    }
}

static void clearOverride()
{
    overrideActive = false;
}

// Solid light for a short time (e.g. IR command sent), then back to the current pattern
static void flash(uint32_t ms)
{
    flashTicks = ms / TICK_MS;
}

}  // namespace StatusLed
