#include <IRremote.h>
#include <WiFiManager.h>
#include <ESPAsyncWebServer.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include "StatusLed.h"
#include "WifiKeeper.h"

// ========================================
// CONFIGURATION CONSTANTS
// ========================================

// Pin definitions
#define IR_SEND_PIN 15
#define TEMP_SENSOR_PIN 4
#define BOOT_BUTTON_PIN 0  // Built-in BOOT button

// Button constants
const uint8_t BTN_POWER = 1;
const uint8_t BTN_MORE_HOT = 2;
const uint8_t BTN_LESS_HOT = 3;
const uint8_t BTN_TOGGLE_AIR = 4;

// Temperature filtering
const float TEMP_MIN_VALID = 30.0;          // Minimum valid temperature (°F)
const float TEMP_MAX_VALID = 120.0;         // Maximum valid temperature (°F)
const uint8_t TEMP_SAMPLES = 10;            // Number of samples for averaging
const float TEMP_UPDATE_THRESHOLD = 0.5;    // Update UI only if change >= 0.5°F
const float ESP32_HEAT_C = 4.1;             // Internal heat value produced by ESP32 board

// Temperature reading intervals
const unsigned long TEMP_READ_INTERVAL = 500;           // Read sensor 2 times per second
const unsigned long WEATHER_UPDATE_INTERVAL = 1800000;  // Update weather every 30 min
const unsigned long WEATHER_RETRY_INTERVAL = 300000;    // Retry in 5 min after a failure

// WiFi
const char* HOSTNAME = "fireplace";
const char* PORTAL_AP_NAME = "FireplaceRemote";
const uint16_t PORTAL_TIMEOUT_SEC = 300;
// BOOT button at runtime, action on release:
//   hold 3..10 s (LED blinks fast) -> config portal
//   hold >= 10 s (LED solid)       -> factory reset (WiFi, thermostat and network settings)
const unsigned long PORTAL_BUTTON_HOLD_MS = 3000;
const unsigned long FACTORY_RESET_HOLD_MS = 10000;

// Network address: DHCP by default. A static IP can be set in the config portal
// (IP / gateway / subnet / DNS fields) or with POST /network, and is kept in NVS.
// Useful behind a repeater that rewrites client MACs (TP-Link extenders do): the router
// then cannot reserve a DHCP address for the device. Use an address outside the DHCP pool.
const IPAddress FALLBACK_DNS2(8, 8, 8, 8);

// Thermostat defaults
const float DEFAULT_TARGET_TEMP = 72.0;             // Default target temperature (°F)
const float DEFAULT_TEMP_HYSTERESIS = 2.0;          // Turn on when temp drops 2°F below target
const float DEFAULT_OUTDOOR_TEMP_THRESHOLD = 50.0;  // Only run when outdoor < 50°F
const uint8_t DEFAULT_START_HOUR = 8;               // Default schedule start: 8 AM
const uint8_t DEFAULT_END_HOUR = 22;                // Default schedule end: 10 PM
const uint8_t DEFAULT_DAYS_MASK = 0b01111111;       // All days enabled by default (Mon-Sun)

// Manual override duration (milliseconds)
const unsigned long MANUAL_OVERRIDE_DURATION = 300000; // 5 minutes

// Button colors for UI
const char* COLOR_POWER = "#e74c3c";        // Red
const char* COLOR_MORE_HOT = "#e67e22";     // Orange
const char* COLOR_LESS_HOT = "#27ae60";     // Green
const char* COLOR_TOGGLE_AIR = "#3498db";   // Blue

// OpenWeatherMap API
#include "secrets.h"
const String WEATHER_API_URL = "http://api.openweathermap.org/data/2.5/weather?q=" + 
                               WEATHER_CITY + "," + WEATHER_COUNTRY + 
                               "&appid=" + WEATHER_API_KEY + "&units=imperial";

// NTP Configuration for EST/EDT
const char* NTP_SERVER = "pool.ntp.org";
const long GMT_OFFSET_SEC = -5 * 3600;  // EST is UTC-5
const int DAYLIGHT_OFFSET_SEC = 3600;   // DST adds 1 hour

// Preferences namespace
const char* PREFS_NAMESPACE = "fireplace";

// ========================================
// IR COMMAND RAW DATA
// ========================================

// Power button - pause ~7150us between repeats
uint16_t rawPower[] = {
    1250, 450,
    1250, 400, 400, 1250, 1250, 400, 1250, 400,
    400, 1300, 400, 1300, 400, 1250, 400, 1300,
    400, 1300, 400, 1250, 1250, 7150
};

// More hot button - pause ~8000us between repeats
uint16_t rawMoreHot[] = {
    1250, 450,
    1250, 450, 400, 1300, 1250, 450, 1250, 450,
    400, 1300, 400, 1300, 1250, 450, 400, 1300,
    400, 1300, 400, 1250, 400, 8000
};

// Less hot button - pause ~8000us between repeats
uint16_t rawLessHot[] = {
    1250, 450,
    1250, 450, 400, 1250, 1250, 450, 1250, 450,
    350, 1300, 400, 1300, 400, 1300, 1250, 450,
    400, 1300, 400, 1250, 400, 8000
};

// Toggle air button - pause ~8000us between repeats
uint16_t rawToggleAir[] = {
    1250, 400,
    1300, 400, 400, 1300, 1250, 400, 1250, 450,
    400, 1250, 400, 1300, 400, 1250, 400, 1300,
    1250, 400, 400, 1300, 400, 8000
};

// ========================================
// GLOBAL VARIABLES
// ========================================

// Temperature sensor
OneWire oneWire(TEMP_SENSOR_PIN);
DallasTemperature sensors(&oneWire);

// Web server
AsyncWebServer server(80);

// Preferences storage
Preferences preferences;

// Temperature tracking
float tempReadings[TEMP_SAMPLES];
uint8_t tempIndex = 0;
float currentTempF = 0.0;
float lastDisplayedTempF = 0.0;
unsigned long lastTempRead = 0;

// Weather tracking
float outdoorTempF = 999.0; // 999 = unknown
unsigned long nextWeatherUpdate = 0;
bool weatherDue = false;

// Thermostat state
bool thermostatEnabled = false;
float targetTemp = DEFAULT_TARGET_TEMP;
uint8_t daysOfWeek = DEFAULT_DAYS_MASK; // Bit 0=Mon, 1=Tue, ..., 6=Sun
uint8_t startHour = DEFAULT_START_HOUR;
uint8_t endHour = DEFAULT_END_HOUR;
float tempHysteresis = DEFAULT_TEMP_HYSTERESIS;
float outdoorTempThreshold = DEFAULT_OUTDOOR_TEMP_THRESHOLD;
bool fireplaceOn = false; // Internal state tracking

// Manual override tracking
unsigned long manualOverrideUntil = 0; // Timestamp when manual override expires

// Time tracking
struct tm timeinfo;

// Deferred actions requested from web handlers (async_tcp task must not block)
volatile bool resetWifiRequested = false;
volatile bool portalRequested = false;
volatile bool restartRequested = false;

// Static IP config (0.0.0.0 = DHCP)
IPAddress netIp, netGateway, netSubnet, netDns;

// BOOT button hold tracking
unsigned long bootButtonDownSince = 0;
bool bootButtonDown = false;
bool bootButtonArmed = false;  // set once the button is seen released (ignores a stuck/held pin)

// ========================================
// FUNCTION PROTOTYPES
// ========================================
void readTemperature();
float getFilteredTemperature();
bool updateOutdoorWeather();
bool timeIsValid();
void sendIRCommand(uint8_t button);
void thermostatLogic();
bool isInSchedule();
void loadSettings();
void saveSettings();
void saveFireplaceState();
void onWiFiOnline();
void handleBootButton();
void factoryReset();
void rebootIntoPortal();
void loadNetConfig();
bool saveNetConfig(const String& ip, const String& gw, const String& sn, const String& dns);

// ========================================
// HTML PAGE WITH PWA SUPPORT
// ========================================

// ========================================
// HTML PAGE SELECTION
// ========================================
// Comment out USE_COMPRESSED_HTML to use readable version (html.h) for development/debugging
// Uncomment for production to save ~7KB Flash memory

#define USE_COMPRESSED_HTML

#ifdef USE_COMPRESSED_HTML
  #include "html_compressed.h"  // Minified version (22.9 KB) - Production
#else
  #include "html.h"             // Readable version (30.1 KB) - Development
#endif


// ========================================
// TEMPERATURE FUNCTIONS
// ========================================

void readTemperature()
{
    sensors.requestTemperatures();

    // We should substract internal ESP32 produced heat
    float tempC = sensors.getTempCByIndex(0) - ESP32_HEAT_C;
    
    if (tempC != DEVICE_DISCONNECTED_C) {
        float tempF = (tempC * 9.0 / 5.0) + 32.0;
        
        // Filter out invalid readings
        if (tempF >= TEMP_MIN_VALID && tempF <= TEMP_MAX_VALID) {
            tempReadings[tempIndex] = tempF;
            tempIndex = (tempIndex + 1) % TEMP_SAMPLES;
            
            currentTempF = getFilteredTemperature();
        }
    } else {
        Serial.println("Error: Temperature sensor disconnected!");
    }
}

float getFilteredTemperature()
{
    // Calculate average of valid readings
    float sum = 0;
    uint8_t count = 0;
    
    for (uint8_t i = 0; i < TEMP_SAMPLES; i++) {
        if (tempReadings[i] >= TEMP_MIN_VALID && tempReadings[i] <= TEMP_MAX_VALID) {
            sum += tempReadings[i];
            count++;
        }
    }
    
    return (count > 0) ? (sum / count) : 0.0;
}

// ========================================
// WEATHER FUNCTIONS
// ========================================

bool updateOutdoorWeather()
{
    if (!WifiKeeper::online()) {
        Serial.println("WiFi not connected, skipping weather update");
        return false;
    }

    HTTPClient http;
    http.setConnectTimeout(4000);
    http.setTimeout(5000);
    http.begin(WEATHER_API_URL);

    int httpCode = http.GET();
    bool ok = false;

    if (httpCode == 200) {
        String payload = http.getString();
        
        StaticJsonDocument<1024> doc;
        DeserializationError error = deserializeJson(doc, payload);
        
        if (!error) {
            outdoorTempF = doc["main"]["temp"].as<float>();
            ok = true;
            Serial.print("Outdoor temperature: ");
            Serial.print(outdoorTempF, 1);
            Serial.println(" °F");
        } else {
            Serial.println("Failed to parse weather data");
        }
    } else {
        Serial.print("Weather API error: ");
        Serial.println(httpCode);
    }

    http.end();
    return ok;
}

// ========================================
// TIME
// ========================================

bool timeIsValid()
{
    return time(nullptr) > 1700000000;  // NTP synced (system time also survives soft reboots)
}

// ========================================
// IR COMMAND FUNCTION
// ========================================

void sendIRCommand(uint8_t button)
{
    uint16_t* rawData;
    uint16_t length;
    const char* buttonName;

    switch(button)
    {
        case BTN_POWER:
            rawData = rawPower;
            length = sizeof(rawPower) / sizeof(rawPower[0]);
            buttonName = "Power";
            break;

        case BTN_MORE_HOT:
            rawData = rawMoreHot;
            length = sizeof(rawMoreHot) / sizeof(rawMoreHot[0]);
            buttonName = "More Hot";
            break;

        case BTN_LESS_HOT:
            rawData = rawLessHot;
            length = sizeof(rawLessHot) / sizeof(rawLessHot[0]);
            buttonName = "Less Hot";
            break;

        case BTN_TOGGLE_AIR:
            rawData = rawToggleAir;
            length = sizeof(rawToggleAir) / sizeof(rawToggleAir[0]);
            buttonName = "Toggle Air";
            break;

        default:
            Serial.println("Unknown button");
            return;
    }

    Serial.print("IR: ");
    Serial.println(buttonName);

    StatusLed::flash(300);
    IrSender.sendRaw(rawData, length, 38);

    Serial.println("IR: Done");
}

// ========================================
// THERMOSTAT LOGIC
// ========================================

bool isInSchedule()
{
    if (!getLocalTime(&timeinfo, 10)) {  // default timeout would block for 5 s
        return false;
    }
    
    // Check day of week (tm_wday: 0=Sun, 1=Mon, ..., 6=Sat)
    // Convert to our format (0=Mon, 1=Tue, ..., 6=Sun)
    uint8_t dayBit = (timeinfo.tm_wday == 0) ? 6 : (timeinfo.tm_wday - 1);
    
    if (!((daysOfWeek >> dayBit) & 1)) {
        return false; // Day not enabled
    }
    
    // Check hour
    uint8_t currentHour = timeinfo.tm_hour;
    
    if (startHour <= endHour) {
        return (currentHour >= startHour && currentHour < endHour);
    } else {
        // Crosses midnight
        return (currentHour >= startHour || currentHour < endHour);
    }
}

void thermostatLogic()
{
    if (!thermostatEnabled) {
        return;
    }

    // Check if manual override is active
    unsigned long currentTime = millis();
    if (manualOverrideUntil > 0 && currentTime < manualOverrideUntil) {
        return;
    } else if (manualOverrideUntil > 0) {
        Serial.println("Manual override expired - auto control resumed");
        manualOverrideUntil = 0;
    }

    // Without valid time the schedule is unknown: keep the current state
    // instead of turning the fireplace off as "outside schedule"
    if (!timeIsValid()) {
        return;
    }

    // Check outdoor temperature threshold
    if (outdoorTempF != 999.0 && outdoorTempF >= outdoorTempThreshold) {
        if (fireplaceOn) {
            sendIRCommand(BTN_POWER);
            fireplaceOn = false;
            saveFireplaceState();
            Serial.print("Fireplace OFF: outdoor ");
            Serial.print(outdoorTempF, 1);
            Serial.print("°F >= ");
            Serial.println(outdoorTempThreshold, 1);
        }
        return;
    }

    // Check schedule
    if (!isInSchedule()) {
        if (fireplaceOn) {
            sendIRCommand(BTN_POWER);
            fireplaceOn = false;
            saveFireplaceState();
            Serial.println("Fireplace OFF: outside schedule");
        }
        return;
    }

    // Temperature control logic
    float turnOnTemp = targetTemp - tempHysteresis;

    if (!fireplaceOn && currentTempF < turnOnTemp) {
        Serial.print(">>> ON: ");
        Serial.print(currentTempF, 1);
        Serial.print(" < ");
        Serial.println(turnOnTemp, 1);
        sendIRCommand(BTN_POWER);
        fireplaceOn = true;
        saveFireplaceState();
    }
    else if (fireplaceOn && currentTempF >= targetTemp) {
        Serial.print(">>> OFF: ");
        Serial.print(currentTempF, 1);
        Serial.print(" >= ");
        Serial.println(targetTemp, 1);
        sendIRCommand(BTN_POWER);
        fireplaceOn = false;
        saveFireplaceState();
    }
}

// ========================================
// SETTINGS FUNCTIONS
// ========================================

void loadSettings()
{
    preferences.begin(PREFS_NAMESPACE, false);

    thermostatEnabled = preferences.getBool("enabled", false);
    targetTemp = preferences.getFloat("target", DEFAULT_TARGET_TEMP);
    daysOfWeek = preferences.getUChar("days", DEFAULT_DAYS_MASK);
    startHour = preferences.getUChar("startHour", DEFAULT_START_HOUR);
    endHour = preferences.getUChar("endHour", DEFAULT_END_HOUR);
    tempHysteresis = preferences.getFloat("hysteresis", DEFAULT_TEMP_HYSTERESIS);
    outdoorTempThreshold = preferences.getFloat("threshold", DEFAULT_OUTDOOR_TEMP_THRESHOLD);
    fireplaceOn = preferences.getBool("fireplaceOn", false);

    preferences.end();

    Serial.println("Settings loaded");
    Serial.print("Thermostat: ");
    Serial.println(thermostatEnabled ? "ON" : "OFF");
    Serial.print("Target: ");
    Serial.print(targetTemp, 1);
    Serial.println("°F");
    Serial.print("Fireplace: ");
    Serial.println(fireplaceOn ? "ON" : "OFF");
}

void saveSettings()
{
    preferences.begin(PREFS_NAMESPACE, false);

    preferences.putBool("enabled", thermostatEnabled);
    preferences.putFloat("target", targetTemp);
    preferences.putUChar("days", daysOfWeek);
    preferences.putUChar("startHour", startHour);
    preferences.putUChar("endHour", endHour);
    preferences.putFloat("hysteresis", tempHysteresis);
    preferences.putFloat("threshold", outdoorTempThreshold);
    preferences.putBool("fireplaceOn", fireplaceOn);

    preferences.end();

    Serial.println("Settings saved");
}

void saveFireplaceState()
{
    preferences.begin(PREFS_NAMESPACE, false);
    preferences.putBool("fireplaceOn", fireplaceOn);
    preferences.end();
}

// ========================================
// WIFI FUNCTIONS
// ========================================

// Called by WifiKeeper from loop() every time the connection is (re)established
void onWiFiOnline()
{
    configTime(GMT_OFFSET_SEC, DAYLIGHT_OFFSET_SEC, NTP_SERVER);
    weatherDue = true;
}

void loadNetConfig()
{
    preferences.begin(PREFS_NAMESPACE, true);
    netIp      = IPAddress(preferences.getUInt("netIp", 0));
    netGateway = IPAddress(preferences.getUInt("netGw", 0));
    netSubnet  = IPAddress(preferences.getUInt("netSn", 0));
    netDns     = IPAddress(preferences.getUInt("netDns", 0));
    preferences.end();
}

// Empty or invalid ip -> DHCP. Missing gateway/subnet/dns are derived from ip (x.x.x.1, /24).
bool saveNetConfig(const String& ip, const String& gw, const String& sn, const String& dns)
{
    IPAddress a, g, m, d;
    bool isStatic = ip.length() > 0 && a.fromString(ip) && a != IPAddress(0, 0, 0, 0);
    if (isStatic) {
        if (!g.fromString(gw)) g = IPAddress(a[0], a[1], a[2], 1);
        if (!m.fromString(sn)) m = IPAddress(255, 255, 255, 0);
        if (!d.fromString(dns)) d = g;
    } else {
        a = g = m = d = IPAddress(0, 0, 0, 0);
    }

    preferences.begin(PREFS_NAMESPACE, false);
    preferences.putUInt("netIp", (uint32_t)a);
    preferences.putUInt("netGw", (uint32_t)g);
    preferences.putUInt("netSn", (uint32_t)m);
    preferences.putUInt("netDns", (uint32_t)d);
    preferences.end();

    netIp = a; netGateway = g; netSubnet = m; netDns = d;
    Serial.printf("Network config saved: %s\n", isStatic ? a.toString().c_str() : "DHCP");
    return isStatic;
}

// Config portal is started on the next boot, before the web server takes port 80
void rebootIntoPortal()
{
    preferences.begin(PREFS_NAMESPACE, false);
    preferences.putBool("portal", true);
    preferences.end();
    Serial.println("Rebooting into config portal...");
    delay(500);
    ESP.restart();
}

void factoryReset()
{
    Serial.println("\n*** FACTORY RESET ***");

    preferences.begin(PREFS_NAMESPACE, false);
    preferences.clear();
    preferences.end();

    WiFiManager wifiManager;
    wifiManager.resetSettings();

    Serial.println("Reset complete - restarting...");
    delay(1000);
    ESP.restart();
}

// Not checked at boot: holding GPIO0 low during reset puts the ESP32 into the ROM
// download mode, so the firmware would not even start.
void handleBootButton()
{
    bool pressed = digitalRead(BOOT_BUTTON_PIN) == LOW;

    if (!bootButtonArmed) {
        bootButtonArmed = !pressed;
        return;
    }

    if (pressed) {
        if (!bootButtonDown) {
            bootButtonDown = true;
            bootButtonDownSince = millis();
        }
        unsigned long held = millis() - bootButtonDownSince;
        if (held >= FACTORY_RESET_HOLD_MS) {
            StatusLed::setOverride(LedMode::Solid);
        } else if (held >= PORTAL_BUTTON_HOLD_MS) {
            StatusLed::setOverride(LedMode::Portal);
        }
        return;
    }

    if (bootButtonDown) {
        bootButtonDown = false;
        unsigned long held = millis() - bootButtonDownSince;
        StatusLed::clearOverride();
        if (held >= FACTORY_RESET_HOLD_MS) {
            factoryReset();
        } else if (held >= PORTAL_BUTTON_HOLD_MS) {
            rebootIntoPortal();
        }
    }
}

// ========================================
// SETUP
// ========================================

void setup()
{
    Serial.begin(115200);
    Serial.println("\n=== Fireplace Remote Control ===");
    Serial.printf("Reset reason: %d\n", (int)esp_reset_reason());

    StatusLed::begin();
    StatusLed::set(LedMode::Connecting);

    pinMode(BOOT_BUTTON_PIN, INPUT_PULLUP);

    // Initialize
    for (uint8_t i = 0; i < TEMP_SAMPLES; i++) {
        tempReadings[i] = 0;
    }
    
    sensors.begin();
    Serial.println("Sensor initialized");
    
    loadSettings();

    // ---- WiFi ----
    // The config portal is opened only when there are no saved credentials or it was
    // requested explicitly. If the AP is merely unavailable (repeater rebooting after a
    // power outage), the device boots normally and WifiKeeper keeps trying in background.
    WiFi.setHostname(HOSTNAME);
    WiFi.mode(WIFI_STA);

    loadNetConfig();

    WiFiManager wifiManager;
    wifiManager.setConfigPortalTimeout(PORTAL_TIMEOUT_SEC);
    wifiManager.setHostname(HOSTNAME);

    // Static IP fields in the portal, prefilled with the saved values (empty = DHCP).
    // WiFiManager does not persist them, so they are captured from the form here.
    wifiManager.setShowStaticFields(true);
    wifiManager.setShowDnsFields(true);
    if (netIp != IPAddress(0, 0, 0, 0)) {
        wifiManager.setSTAStaticIPConfig(netIp, netGateway, netSubnet, netDns);
    }
    wifiManager.setPreSaveConfigCallback([&wifiManager]() {
        saveNetConfig(wifiManager.server->arg("ip"), wifiManager.server->arg("gw"),
                      wifiManager.server->arg("sn"), wifiManager.server->arg("dns"));
    });

    preferences.begin(PREFS_NAMESPACE, false);
    bool portalRequestedAtBoot = preferences.getBool("portal", false);
    if (portalRequestedAtBoot) preferences.remove("portal");
    preferences.end();

    if (portalRequestedAtBoot || !wifiManager.getWiFiIsSaved()) {
        Serial.println("Starting config portal");
        StatusLed::set(LedMode::Portal);
        if (!wifiManager.startConfigPortal(PORTAL_AP_NAME)) {
            Serial.println("Config portal timeout");
            if (!wifiManager.getWiFiIsSaved()) {
                delay(1000);
                ESP.restart();  // still nothing to connect to
            }
        }
        WiFi.mode(WIFI_STA);
    }

    if (netIp != IPAddress(0, 0, 0, 0)) {
        WifiKeeper::setStaticIp(netIp, netGateway, netSubnet, netDns, FALLBACK_DNS2);
    }
    WifiKeeper::begin(wifiManager.getWiFiSSID(), wifiManager.getWiFiPass(), onWiFiOnline);

    // 2nd argument is the feedback LED *pin*, not a flag (false/true would mean GPIO0/GPIO1).
    // Default pin = LED_BUILTIN, which is not defined for ESP32 DevKit -> no IR feedback;
    // the status LED is flashed by sendIRCommand() instead.
    IrSender.begin(IR_SEND_PIN, USE_DEFAULT_FEEDBACK_LED_PIN);
    Serial.println("IR ready");

    readTemperature();
    
    // Web server routes

    server.on("/", HTTP_GET, [](AsyncWebServerRequest *request){
        // Get current time
        time_t now;
        time(&now);

        // Create initial data script to inject into HTML
        String initialDataScript = "<script>const INITIAL_DATA = {"
                                   "\"indoor\":" + String(currentTempF, 1) +
                                   ",\"outdoor\":" + String(outdoorTempF, 1) +
                                   ",\"fireplaceOn\":" + String(fireplaceOn ? "true" : "false") +
                                   ",\"timestamp\":" + String(now) +
                                   "};</script>";

        // Combine static HTML with injected data
        String html = String(index_html);
        html.replace("</head>", initialDataScript + "</head>");

        request->send(200, "text/html", html);
    });

    server.on("/temperature", HTTP_GET, [](AsyncWebServerRequest *request){
        time_t now;
        time(&now);

        String json = "{\"indoor\":" + String(currentTempF, 1) +
                      ",\"outdoor\":" + String(outdoorTempF, 1) +
                      ",\"fireplaceOn\":" + String(fireplaceOn ? "true" : "false") +
                      ",\"timestamp\":" + String(now) + "}";
        request->send(200, "application/json", json);
    });
    
    server.on("/settings", HTTP_GET, [](AsyncWebServerRequest *request){
        String json = "{\"enabled\":" + String(thermostatEnabled ? "true" : "false") +
                      ",\"target\":" + String((int)targetTemp) +
                      ",\"days\":" + String(daysOfWeek) +
                      ",\"startHour\":" + String(startHour) +
                      ",\"endHour\":" + String(endHour) +
                      ",\"hysteresis\":" + String(tempHysteresis, 1) +
                      ",\"threshold\":" + String(outdoorTempThreshold, 1) + "}";
        request->send(200, "application/json", json);
    });
    
    server.on("/settings", HTTP_POST, [](AsyncWebServerRequest *request){}, NULL,
    [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total){
        StaticJsonDocument<256> doc;
        DeserializationError error = deserializeJson(doc, data, len);
        
        if (!error) {
            thermostatEnabled = doc["enabled"];
            targetTemp = doc["target"];
            daysOfWeek = doc["days"];
            startHour = doc["startHour"];
            endHour = doc["endHour"];
            
            saveSettings();
            request->send(200, "text/plain", "OK");
        } else {
            request->send(400, "text/plain", "Invalid JSON");
        }
    });
    
    server.on("/cmd", HTTP_GET, [](AsyncWebServerRequest *request){
        if (request->hasParam("button")) {
            uint8_t button = request->getParam("button")->value().toInt();

            if (button >= BTN_POWER && button <= BTN_TOGGLE_AIR) {
                sendIRCommand(button);

                if (button == BTN_POWER) {
                    fireplaceOn = !fireplaceOn;
                    saveFireplaceState();
                }

                manualOverrideUntil = millis() + MANUAL_OVERRIDE_DURATION;
                Serial.println("Manual override: 5 min");

                request->send(200, "text/plain", "OK");
            } else {
                request->send(400, "text/plain", "Invalid button");
            }
        } else {
            request->send(400, "text/plain", "Missing button");
        }
    });

    server.on("/advanced", HTTP_POST, [](AsyncWebServerRequest *request){}, NULL,
    [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total){
        StaticJsonDocument<128> doc;
        DeserializationError error = deserializeJson(doc, data, len);

        if (!error) {
            tempHysteresis = doc["hysteresis"];
            outdoorTempThreshold = doc["threshold"];
            saveSettings();
            request->send(200, "text/plain", "OK");
        } else {
            request->send(400, "text/plain", "Invalid JSON");
        }
    });

    server.on("/resetwifi", HTTP_POST, [](AsyncWebServerRequest *request){
        request->send(200, "text/plain", "Resetting...");
        resetWifiRequested = true;  // handled in loop() after the response is sent
    });

    server.on("/portal", HTTP_POST, [](AsyncWebServerRequest *request){
        request->send(200, "text/plain", "Starting config portal...");
        portalRequested = true;
    });

    // {"ip":"192.168.1.13","gateway":"192.168.1.1","subnet":"255.255.255.0","dns":"192.168.1.1"}
    // {"ip":""} -> DHCP. Applied after restart.
    server.on("/network", HTTP_POST, [](AsyncWebServerRequest *request){}, NULL,
    [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total){
        StaticJsonDocument<256> doc;
        if (deserializeJson(doc, data, len)) {
            request->send(400, "text/plain", "Invalid JSON");
            return;
        }
        bool isStatic = saveNetConfig(doc["ip"] | "", doc["gateway"] | "", doc["subnet"] | "", doc["dns"] | "");
        request->send(200, "text/plain", isStatic ? "Static IP saved, restarting" : "DHCP saved, restarting");
        restartRequested = true;
    });

    server.on("/status", HTTP_GET, [](AsyncWebServerRequest *request){
        unsigned long now = millis();
        String json = "{\"uptime\":" + String(now / 1000) +
                      ",\"online\":" + String(WifiKeeper::online() ? "true" : "false") +
                      ",\"onlineFor\":" + String(WifiKeeper::onlineSince ? (now - WifiKeeper::onlineSince) / 1000 : 0) +
                      ",\"ssid\":\"" + WiFi.SSID() + "\"" +
                      ",\"bssid\":\"" + WiFi.BSSIDstr() + "\"" +
                      ",\"rssi\":" + String(WiFi.RSSI()) +
                      ",\"ip\":\"" + WiFi.localIP().toString() + "\"" +
                      ",\"gateway\":\"" + WiFi.gatewayIP().toString() + "\"" +
                      ",\"staticIp\":" + String(netIp != IPAddress(0, 0, 0, 0) ? "true" : "false") +
                      ",\"reconnects\":" + String(WifiKeeper::reconnectCount) +
                      ",\"lastReason\":" + String(WifiKeeper::lastDisconnectReason) +
                      ",\"resetReason\":" + String((int)esp_reset_reason()) +
                      ",\"timeValid\":" + String(timeIsValid() ? "true" : "false") +
                      ",\"freeHeap\":" + String(ESP.getFreeHeap()) + "}";
        request->send(200, "application/json", json);
    });

    // AsyncWebServer binds to all interfaces, so it can start before WiFi is up
    server.begin();
    Serial.println("=== Server started ===");
}

// ========================================
// LOOP
// ========================================

void loop()
{
    WifiKeeper::loop();
    handleBootButton();

    if (resetWifiRequested) {
        delay(500);  // let the HTTP response go out
        WiFiManager wifiManager;
        wifiManager.resetSettings();
        delay(500);
        ESP.restart();
    }

    if (restartRequested) {
        delay(500);
        ESP.restart();
    }

    if (portalRequested) {
        delay(500);
        rebootIntoPortal();
    }

    unsigned long currentMillis = millis();

    if (currentMillis - lastTempRead >= TEMP_READ_INTERVAL) {
        lastTempRead = currentMillis;
        readTemperature();
        thermostatLogic();
    }

    if (WifiKeeper::online() && (weatherDue || (long)(currentMillis - nextWeatherUpdate) >= 0)) {
        weatherDue = false;
        bool ok = updateOutdoorWeather();
        nextWeatherUpdate = millis() + (ok ? WEATHER_UPDATE_INTERVAL : WEATHER_RETRY_INTERVAL);
    }
}
