#pragma once

// WiFi connection supervisor.
//
// The stock auto-reconnect of the ESP32 core retries only for some disconnect reasons and
// gives up silently for others (AUTH_EXPIRE, ASSOC_FAIL, ...), which is typical when a
// repeater reboots or loses its uplink. Here the reconnection is fully owned by the sketch:
//
//   link down  -> WiFi.begin() with backoff 2, 5, 10, 20, 40, 60, 60... s;
//                 every 4th attempt restarts the WiFi radio completely;
//                 no link for LINK_RESTART_MS -> ESP.restart()
//   link up    -> the gateway is pinged every PING_INTERVAL_MS; if it answered before and
//                 now stops answering several times in a row, the association is considered
//                 dead (the repeater may still be beaconing but no longer forwards traffic)
//                 and the link is dropped and re-established;
//                 no gateway reply for UPLINK_RESTART_MS -> ESP.restart()
//
// WiFi event callbacks run in the system event task, so they only set flags;
// all real work happens in WifiKeeper::loop().

#include <WiFi.h>
#include "ping/ping_sock.h"
#include "StatusLed.h"

namespace WifiKeeper {

const unsigned long FIRST_RETRY_MS     = 2000;
const unsigned long MAX_RETRY_MS       = 60000;
const uint8_t       RADIO_RESET_EVERY  = 4;                 // attempts
const unsigned long LINK_RESTART_MS    = 20UL * 60 * 1000;  // reboot after 20 min without WiFi
const unsigned long PING_INTERVAL_MS   = 30000;
const uint8_t       PING_FAILS_WARN    = 2;                 // -> LED NoUplink
const uint8_t       PING_FAILS_REJOIN  = 4;                 // -> drop and rejoin (~2 min)
const unsigned long UPLINK_RESTART_MS  = 30UL * 60 * 1000;  // reboot after 30 min without gateway

// Public statistics (for /status)
static uint32_t reconnectCount = 0;
static uint8_t  lastDisconnectReason = 0;
static unsigned long onlineSince = 0;

static String ssid, pass;
static bool useStaticIp = false;
static IPAddress staticIp, staticGw, staticMask, staticDns1, staticDns2;
static void (*onOnline)() = nullptr;

// Flags from the event task
static volatile bool evGotIp = false;
static volatile bool evLinkLost = false;
static volatile uint8_t evReason = 0;

// Link state
static bool linkUp = false;
static unsigned long downSince = 0;
static unsigned long nextAttemptAt = 0;
static uint8_t attempts = 0;

// Uplink (gateway ping) state
static esp_ping_handle_t pingHandle = nullptr;
static volatile uint8_t pingReplies = 0;
static volatile bool pingDone = false;
static bool pingRunning = false;
static bool gatewayAnswered = false;  // gateway has replied at least once since boot
static uint8_t pingFails = 0;
static unsigned long lastPingAt = 0;
static unsigned long uplinkLostSince = 0;  // first failed ping after a good one; 0 = fine

static inline bool due(unsigned long now, unsigned long at) { return (long)(now - at) >= 0; }

static void onEvent(WiFiEvent_t event, WiFiEventInfo_t info)
{
    switch (event) {
        case ARDUINO_EVENT_WIFI_STA_GOT_IP:
            evGotIp = true;
            break;
        case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
            evReason = info.wifi_sta_disconnected.reason;
            evLinkLost = true;
            break;
        case ARDUINO_EVENT_WIFI_STA_LOST_IP:
            evLinkLost = true;
            break;
        default:
            break;
    }
}

static void onPingSuccess(esp_ping_handle_t, void*) { pingReplies++; }
static void onPingEnd(esp_ping_handle_t, void*)     { pingDone = true; }

static void stopPing()
{
    if (pingHandle) {
        esp_ping_stop(pingHandle);
        esp_ping_delete_session(pingHandle);
        pingHandle = nullptr;
    }
    pingRunning = false;
    pingDone = false;
}

static void startPing()
{
    IPAddress gw = WiFi.gatewayIP();
    if (gw == IPAddress(0, 0, 0, 0)) return;

    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    IP_ADDR4(&cfg.target_addr, gw[0], gw[1], gw[2], gw[3]);
    cfg.count = 3;
    cfg.interval_ms = 300;
    cfg.timeout_ms = 1000;

    esp_ping_callbacks_t cbs = {};
    cbs.on_ping_success = onPingSuccess;
    cbs.on_ping_end = onPingEnd;

    pingReplies = 0;
    pingDone = false;
    if (esp_ping_new_session(&cfg, &cbs, &pingHandle) == ESP_OK && esp_ping_start(pingHandle) == ESP_OK) {
        pingRunning = true;
    } else {
        stopPing();
    }
}

// Static IP is re-applied before every join: a radio restart drops the netif config
static void join()
{
    if (useStaticIp) {
        WiFi.config(staticIp, staticGw, staticMask, staticDns1, staticDns2);
    }
    WiFi.begin(ssid.c_str(), pass.c_str());
}

static void connect(bool radioReset)
{
    if (radioReset) {
        Serial.println("WiFi: restarting radio");
        WiFi.disconnect(true);
        WiFi.mode(WIFI_OFF);
        delay(200);
        WiFi.mode(WIFI_STA);
        WiFi.setSleep(false);
    } else {
        WiFi.disconnect();
    }
    join();
}

static void markLinkDown(unsigned long now)
{
    linkUp = false;
    onlineSince = 0;
    stopPing();
    if (downSince == 0) {
        downSince = now;
        attempts = 0;
        nextAttemptAt = now + FIRST_RETRY_MS;
    }
    StatusLed::set(LedMode::Connecting);
}

// Optional, call before begin(). Without it the address comes from DHCP.
static void setStaticIp(IPAddress ip, IPAddress gw, IPAddress mask, IPAddress dns1, IPAddress dns2)
{
    useStaticIp = true;
    staticIp = ip; staticGw = gw; staticMask = mask; staticDns1 = dns1; staticDns2 = dns2;
}

// Call once from setup(), after credentials are known (WiFiManager)
static void begin(const String& s, const String& p, void (*onlineCallback)())
{
    ssid = s;
    pass = p;
    onOnline = onlineCallback;

    WiFi.onEvent(onEvent);
    WiFi.setAutoReconnect(false);  // reconnection is handled here
    WiFi.setSleep(false);          // modem sleep causes missed beacons with some repeaters

    downSince = millis();
    nextAttemptAt = downSince + 15000;  // give the first WiFi.begin() time before retrying
    StatusLed::set(LedMode::Connecting);
    Serial.printf("WiFi: connecting to %s%s\n", ssid.c_str(), useStaticIp ? (" as " + staticIp.toString()).c_str() : "");
    join();
}

static void loop()
{
    unsigned long now = millis();

    if (evLinkLost) {
        evLinkLost = false;
        if (evReason != WIFI_REASON_ASSOC_LEAVE) lastDisconnectReason = evReason;  // 8 = our own disconnect()
        if (linkUp) {
            Serial.printf("WiFi: link lost, reason %u (%s)\n", evReason,
                          WiFi.STA.disconnectReasonName((wifi_err_reason_t)evReason));
            reconnectCount++;
        }
        markLinkDown(now);
    }

    if (evGotIp) {
        evGotIp = false;
        linkUp = true;
        downSince = 0;
        attempts = 0;
        onlineSince = now;
        pingFails = 0;
        lastPingAt = now - PING_INTERVAL_MS + 3000;  // first gateway check in 3 s
        Serial.printf("WiFi: online, IP %s, RSSI %d dBm, BSSID %s\n",
                      WiFi.localIP().toString().c_str(), WiFi.RSSI(), WiFi.BSSIDstr().c_str());
        StatusLed::set(LedMode::Online);
        if (onOnline) onOnline();
    }

    // ---- Link down: reconnect with backoff ----
    if (!linkUp) {
        if (WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0)) {
            evGotIp = true;  // GOT_IP event was missed; process on next pass
            return;
        }
        if (downSince != 0 && now - downSince >= LINK_RESTART_MS) {
            Serial.println("WiFi: no link for too long - restarting");
            delay(200);
            ESP.restart();
        }
        if (due(now, nextAttemptAt)) {
            attempts++;
            bool radioReset = (attempts % RADIO_RESET_EVERY) == 0;
            Serial.printf("WiFi: reconnect attempt %u (status %d, last reason %u)\n",
                          attempts, WiFi.status(), lastDisconnectReason);
            connect(radioReset);
            unsigned long backoff = 5000UL << min<uint8_t>(attempts - 1, 4);  // 5,10,20,40,80
            nextAttemptAt = now + min(backoff, MAX_RETRY_MS);
        }
        return;
    }

    // ---- Link up: check the gateway ----
    if (pingRunning && pingDone) {
        uint8_t replies = pingReplies;
        stopPing();
        if (replies > 0) {
            if (!gatewayAnswered) Serial.println("WiFi: gateway answers ping");
            gatewayAnswered = true;
            pingFails = 0;
            uplinkLostSince = 0;
            StatusLed::set(LedMode::Online);
        } else if (gatewayAnswered) {
            // Gateway that answered before went silent - count it
            pingFails++;
            if (uplinkLostSince == 0) uplinkLostSince = now;
            Serial.printf("WiFi: gateway does not answer (%u)\n", pingFails);
            if (pingFails >= PING_FAILS_WARN) StatusLed::set(LedMode::NoUplink);
            if (pingFails >= PING_FAILS_REJOIN) {
                Serial.println("WiFi: dropping dead association");
                reconnectCount++;
                markLinkDown(now);
                connect(true);
                nextAttemptAt = now + 15000;
                return;
            }
        }
        // If the gateway never answered (ICMP blocked?), ping results are ignored
    }

    if (uplinkLostSince != 0 && now - uplinkLostSince >= UPLINK_RESTART_MS) {
        Serial.println("WiFi: no gateway for too long - restarting");
        delay(200);
        ESP.restart();
    }

    if (!pingRunning && now - lastPingAt >= PING_INTERVAL_MS) {
        lastPingAt = now;
        startPing();
    }
}

static bool online() { return linkUp; }

}  // namespace WifiKeeper
