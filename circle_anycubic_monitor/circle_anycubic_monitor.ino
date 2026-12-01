#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <ArduinoOTA.h>
#include <ArduinoJson.h>
#include <ArduinoWebsockets.h>

#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_GC9A01A.h>
#include <lvgl.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

using namespace websockets;

/**********************************************************
 * FIRMWARE VERSION
 **********************************************************/
#define FW_VERSION "0.11.16"
#define FW_DISPLAY_VERSION "0.11.16"

/**********************************************************
 * DISPLAY PIN CONFIGURATION
 **********************************************************/
#define TFT_CS   7
#define TFT_DC   2
#define TFT_RST  3
#define TFT_SCLK 4
#define TFT_MOSI 6

SPIClass spi(FSPI);
Adafruit_GC9A01A tft(&spi, TFT_DC, TFT_CS, TFT_RST);

static lv_display_t *disp;
static lv_color_t draw_buf[240 * 40];

/**********************************************************
 * WEB SERVER / STORAGE / WEBSOCKET OBJECTS
 **********************************************************/
WebServer server(80);
DNSServer dnsServer;
Preferences prefs;
WebsocketsClient wsClient;

/**********************************************************
 * CONFIGURATION STRUCTURE
 *
 * Ukládá:
 * - WiFi údaje
 * - Home Assistant URL
 * - Long Lived Token
 * - entity tiskárny
 **********************************************************/
struct Config {
  String wifiSsid;
  String wifiPass;
  String haUrl;
  String haToken;
  String otaPass;
  String tzName;
  String tzPosix;

  String entityPhase;
  String entityStatus;
  String entityProgress;
  String entityFilament;
  String entityFinishTime;
  String entityNozzleTemp;
  String entityBedTemp;
  String entityCurrentLayer;
  String entityTotalLayers;
  String entityFilamentWeight;
};

/**********************************************************
 * PRINTER DATA STRUCTURE
 *
 * Aktuální hodnoty z Home Assistantu.
 * Plní se jednorázově přes REST při startu
 * a potom živě přes WebSocket.
 **********************************************************/
struct PrinterData {
  String phase = "";
  String status = "";
  String filament = "";
  String finishTime = "";

  float progress = NAN;
  float nozzleTemp = NAN;
  float bedTemp = NAN;
  float currentLayer = NAN;
  float totalLayers = NAN;
  float filamentUsedMm = NAN;
};

Config cfg;
PrinterData data;

/**********************************************************
 * ACCESS POINT CONFIGURATION
 *
 * AP se spustí pouze pokud se zařízení nepřipojí
 * k uložené domácí WiFi.
 **********************************************************/
const char* apSsid = "ANYCUBIC-KOBRA";
const char* apPass = "anycubickobra";

/**********************************************************
 * TIMERS AND STATE FLAGS
 **********************************************************/
unsigned long lastTick = 0;
unsigned long lastUiUpdate = 0;
unsigned long lastWsReconnectAttempt = 0;
unsigned long lastWsRxMs = 0;
unsigned long lastWsPingMs = 0;
unsigned long lastWsHaPongMs = 0;
unsigned long wsConnectionStartedMs = 0;
unsigned long lastWsRestFallbackMs = 0;
unsigned long lastRuntimeRestRequestMs = 0;
unsigned long lastWifiReconnectAttempt = 0;

const unsigned long uiUpdateInterval = 200;
const unsigned long wsReconnectBaseInterval = 5000;
const unsigned long wsReconnectMaxInterval = 30000;
const unsigned long wsAuthTimeout = 20000;
const unsigned long wsPingInterval = 20000;
const unsigned long wsRxTimeout = 45000;
const unsigned long wsRestFallbackInterval = 60000;
const unsigned long runtimeRestRequestInterval = 1000;
const unsigned long wifiReconnectInterval = 15000;
const unsigned long initialStateTotalTimeout = 7000;
const int initialStateRequestTimeout = 900;

const char* defaultTzName = "UTC+1 - Czech Republic, Germany, France, Italy";
const char* defaultTzPosix = "CET-1CEST,M3.5.0,M10.5.0/3";

bool portalMode = false;
bool wsAuthenticated = false;
bool wsSubscribed = false;
bool firstHaReadDone = false;
bool uiDirty = true;
bool haAuthInvalid = false;
bool wsConnectFailed = false;
bool wsNeedsReconnect = true;
bool wsRefreshPending = false;
bool wsHasConnectedOnce = false;
bool wsFailureRecorded = false;
bool runtimeStateRefreshActive = false;
int runtimeStateRefreshIndex = 0;
uint8_t wsConsecutiveFailures = 0;
unsigned long wsReconnectDelayMs = wsReconnectBaseInterval;
uint32_t wsReconnectCount = 0;
volatile bool wifiDisconnectedEvent = false;
volatile bool wifiGotIpEvent = false;
bool otaReady = false;
bool otaActive = false;

int wsNextId = 1;
int wsSubscribeId = 0;
int wsHeartbeatId = 0;
int otaProgress = 0;

/**********************************************************
 * FINISH / PROGRESS STATE
 **********************************************************/
unsigned long finishDisplayUntilMs = 0;
bool finishSeen = false;
bool printWasActive = false;

float displayedArcValue = 0;
bool arcSmoothWasActive = false;

static lv_point_precise_t nozzleIconPoints[] = {
  {2, 1}, {12, 1}, {10, 6}, {8, 9}, {7, 13}, {6, 9}, {4, 6}, {2, 1}
};

static lv_point_precise_t bedIconPoints[] = {
  {1, 3}, {15, 3}, {15, 8}, {1, 8}, {1, 3}, {4, 8}, {4, 11}, {12, 11}, {12, 8}
};

/**********************************************************
 * LVGL OBJECTS
 **********************************************************/
lv_obj_t *progress_arc;
lv_obj_t *status_label;
lv_obj_t *center_label;
lv_obj_t *preparing_label;
lv_obj_t *bottom_label;
lv_obj_t *temps_label;
lv_obj_t *temp_row;
lv_obj_t *nozzle_icon;
lv_obj_t *bed_icon;
lv_obj_t *nozzle_temp_label;
lv_obj_t *bed_temp_label;
lv_obj_t *detail_label;

void serviceDisplayDuringSetup(uint16_t waitMs = 2);
void showBootMessage(String title, String detail = "");
void normalizeTimeZoneConfig();

/**********************************************************
 * TIME HELPER
 *
 * Vrací aktuální čas v sekundách.
 * Pokud ještě není synchronizovaný NTP čas,
 * použije millis().
 **********************************************************/
uint32_t currentSeconds() {
  time_t realNow = time(nullptr);
  return realNow > 100000 ? (uint32_t)realNow : millis() / 1000;
}

bool finishDisplayActive() {
  return finishDisplayUntilMs > 0 && (long)(finishDisplayUntilMs - millis()) >= 0;
}

/**********************************************************
 * LVGL DISPLAY FLUSH CALLBACK
 *
 * Přenáší vykreslený LVGL buffer na GC9A01A displej.
 **********************************************************/
void flush_cb(lv_display_t *display, const lv_area_t *area, uint8_t *px_map) {
  int32_t w = area->x2 - area->x1 + 1;
  int32_t h = area->y2 - area->y1 + 1;

  tft.drawRGBBitmap(area->x1, area->y1, (uint16_t *)px_map, w, h);
  lv_display_flush_ready(display);
}

/**********************************************************
 * CONFIG LOAD
 *
 * Načte konfiguraci z NVS flash paměti ESP32.
 * Data přežijí restart i nahrání nového firmware,
 * pokud se nesmaže celá flash.
 **********************************************************/
void loadConfig() {
  if (!prefs.begin("cbm", true)) {
    Serial.println("ERROR: cannot open Preferences for reading");
    return;
  }

  cfg.wifiSsid = prefs.getString("wifi_ssid", "");
  cfg.wifiPass = prefs.getString("wifi_pass", "");
  cfg.haUrl = prefs.getString("ha_url", "");
  cfg.haToken = prefs.getString("ha_token", "");
  cfg.otaPass = prefs.getString("ota_pass", "");
  cfg.tzName = prefs.getString("tz_name", defaultTzName);
  cfg.tzPosix = prefs.getString("tz_posix", defaultTzPosix);

  cfg.entityPhase = prefs.getString("ent_phase", "");
  cfg.entityStatus = prefs.getString("ent_status", "");
  cfg.entityProgress = prefs.getString("ent_progress", "");
  cfg.entityFilament = prefs.getString("ent_filament", "");
  cfg.entityFinishTime = prefs.getString("ent_finish", "");
  cfg.entityNozzleTemp = prefs.getString("ent_nozzle", "");
  cfg.entityBedTemp = prefs.getString("ent_bed", "");
  cfg.entityCurrentLayer = prefs.getString("ent_layer", "");
  cfg.entityTotalLayers = prefs.getString("ent_layers", "");
  cfg.entityFilamentWeight = prefs.getString("ent_weight", "");

  prefs.end();

  normalizeTimeZoneConfig();
}

bool verifyPreference(const char *key, const String &expected) {
  String actual = prefs.getString(key, "");
  Serial.print("NVS readback ");
  Serial.print(key);
  if (strcmp(key, "wifi_pass") == 0 || strcmp(key, "ha_token") == 0 || strcmp(key, "ota_pass") == 0) {
    Serial.print("=(redacted, length ");
    Serial.print(actual.length());
    Serial.println(")");
  } else {
    Serial.print("=");
    Serial.println(actual);
  }
  return actual == expected;
}

/**********************************************************
 * CONFIG SAVE
 *
 * Uloží konfiguraci do NVS flash paměti ESP32.
 **********************************************************/
bool saveConfig() {
  if (!prefs.begin("cbm", false)) {
    Serial.println("ERROR: cannot open Preferences for writing");
    return false;
  }

  prefs.putString("wifi_ssid", cfg.wifiSsid);
  prefs.putString("wifi_pass", cfg.wifiPass);
  prefs.putString("ha_url", cfg.haUrl);
  prefs.putString("ha_token", cfg.haToken);
  prefs.putString("ota_pass", cfg.otaPass);
  prefs.putString("tz_name", cfg.tzName);
  prefs.putString("tz_posix", cfg.tzPosix);

  prefs.putString("ent_phase", cfg.entityPhase);
  prefs.putString("ent_status", cfg.entityStatus);
  prefs.putString("ent_progress", cfg.entityProgress);
  prefs.putString("ent_filament", cfg.entityFilament);
  prefs.putString("ent_finish", cfg.entityFinishTime);
  prefs.putString("ent_nozzle", cfg.entityNozzleTemp);
  prefs.putString("ent_bed", cfg.entityBedTemp);
  prefs.putString("ent_layer", cfg.entityCurrentLayer);
  prefs.putString("ent_layers", cfg.entityTotalLayers);
  prefs.putString("ent_weight", cfg.entityFilamentWeight);

  prefs.end();

  // Reopen read-only and verify the complete configuration before reporting
  // success or restarting. `putString()` returns zero for both a successful
  // empty string and a failed write, so compare the values after NVS commit.
  if (!prefs.begin("cbm", true)) {
    Serial.println("ERROR: cannot reopen Preferences for verification");
    return false;
  }

  bool verified = true;
  verified = verifyPreference("wifi_ssid", cfg.wifiSsid) && verified;
  verified = verifyPreference("wifi_pass", cfg.wifiPass) && verified;
  verified = verifyPreference("ha_url", cfg.haUrl) && verified;
  verified = verifyPreference("ha_token", cfg.haToken) && verified;
  verified = verifyPreference("ota_pass", cfg.otaPass) && verified;
  verified = verifyPreference("tz_name", cfg.tzName) && verified;
  verified = verifyPreference("tz_posix", cfg.tzPosix) && verified;
  verified = verifyPreference("ent_phase", cfg.entityPhase) && verified;
  verified = verifyPreference("ent_status", cfg.entityStatus) && verified;
  verified = verifyPreference("ent_progress", cfg.entityProgress) && verified;
  verified = verifyPreference("ent_filament", cfg.entityFilament) && verified;
  verified = verifyPreference("ent_finish", cfg.entityFinishTime) && verified;
  verified = verifyPreference("ent_nozzle", cfg.entityNozzleTemp) && verified;
  verified = verifyPreference("ent_bed", cfg.entityBedTemp) && verified;
  verified = verifyPreference("ent_layer", cfg.entityCurrentLayer) && verified;
  verified = verifyPreference("ent_layers", cfg.entityTotalLayers) && verified;
  verified = verifyPreference("ent_weight", cfg.entityFilamentWeight) && verified;

  prefs.end();
  Serial.println(verified ? "Preferences save verified" : "ERROR: Preferences verification failed");
  return verified;
}

/**********************************************************
 * WEB CONFIGURATION PAGE
 *
 * Hlavní konfigurační stránka zařízení.
 **********************************************************/
String htmlEscape(String value) {
  value.replace("&", "&amp;");
  value.replace("\"", "&quot;");
  value.replace("'", "&#39;");
  value.replace("<", "&lt;");
  value.replace(">", "&gt;");
  return value;
}

String jsonEscape(String value) {
  value.replace("\\", "\\\\");
  value.replace("\"", "\\\"");
  value.replace("\n", "\\n");
  value.replace("\r", "\\r");
  value.replace("\t", "\\t");
  return value;
}

String normalizedUrl(String rawUrl) {
  rawUrl.trim();

  if (rawUrl.endsWith("/")) {
    rawUrl.remove(rawUrl.length() - 1);
  }

  return rawUrl;
}

String posixTzForName(String name) {
  if (name == "UTC-10 - Hawaii") return "HST10";
  if (name == "UTC-9 - Alaska") return "AKST9AKDT,M3.2.0,M11.1.0";
  if (name == "UTC-8 - USA/Canada Pacific") return "PST8PDT,M3.2.0,M11.1.0";
  if (name == "UTC-7 - USA/Canada Mountain") return "MST7MDT,M3.2.0,M11.1.0";
  if (name == "UTC-7 - Arizona no DST") return "MST7";
  if (name == "UTC-6 - USA/Canada Central, Mexico") return "CST6CDT,M3.2.0,M11.1.0";
  if (name == "UTC-5 - USA/Canada Eastern, Caribbean") return "EST5EDT,M3.2.0,M11.1.0";
  if (name == "UTC-4 - Canada Atlantic, Caribbean") return "AST4ADT,M3.2.0,M11.1.0";
  if (name == "UTC-3:30 - Newfoundland") return "NST3:30NDT,M3.2.0,M11.1.0";
  if (name == "UTC-3 - Brazil, Argentina") return "<-03>3";
  if (name == "UTC-1 - Cape Verde, Azores") return "<-01>1";
  if (name == "UTC - United Kingdom, Ireland, Portugal") return "GMT0BST,M3.5.0/1,M10.5.0";
  if (name == "UTC - Iceland, Ghana, Senegal") return "UTC0";
  if (name == "UTC+1 - Czech Republic, Germany, France, Italy") return "CET-1CEST,M3.5.0,M10.5.0/3";
  if (name == "UTC+2 - Finland, Ukraine, Greece, Egypt, South Africa") return "EET-2EEST,M3.5.0/3,M10.5.0/4";
  if (name == "UTC+3 - Turkey, Saudi Arabia, Moscow") return "<+03>-3";
  if (name == "UTC+4 - UAE, Oman, Georgia") return "<+04>-4";
  if (name == "UTC+4:30 - Afghanistan") return "<+0430>-4:30";
  if (name == "UTC+5 - Pakistan, Kazakhstan") return "PKT-5";
  if (name == "UTC+5:30 - India, Sri Lanka") return "IST-5:30";
  if (name == "UTC+5:45 - Nepal") return "<+0545>-5:45";
  if (name == "UTC+6 - Bangladesh, Kazakhstan") return "<+06>-6";
  if (name == "UTC+6:30 - Myanmar") return "<+0630>-6:30";
  if (name == "UTC+7 - Thailand, Vietnam, Western Indonesia") return "<+07>-7";
  if (name == "UTC+8 - China, Singapore, Western Australia") return "CST-8";
  if (name == "UTC+9 - Japan, South Korea") return "JST-9";
  if (name == "UTC+9:30 - Central Australia") return "ACST-9:30ACDT,M10.1.0,M4.1.0/3";
  if (name == "UTC+10 - Eastern Australia") return "AEST-10AEDT,M10.1.0,M4.1.0/3";
  if (name == "UTC+11 - Solomon Islands, New Caledonia") return "<+11>-11";
  if (name == "UTC+12 - New Zealand, Fiji") return "NZST-12NZDT,M9.5.0,M4.1.0/3";
  if (name == "UTC+13 - Samoa, Tonga") return "<+13>-13";
  if (name == "UTC+14 - Kiribati Line Islands") return "<+14>-14";
  if (name == "UTC") return "UTC0";
  if (name == "Custom") return "";

  if (name == "Europe/Prague") return "CET-1CEST,M3.5.0,M10.5.0/3";
  if (name == "Europe/London") return "GMT0BST,M3.5.0/1,M10.5.0";
  if (name == "Europe/Berlin") return "CET-1CEST,M3.5.0,M10.5.0/3";
  if (name == "America/New_York") return "EST5EDT,M3.2.0,M11.1.0";
  if (name == "America/Chicago") return "CST6CDT,M3.2.0,M11.1.0";
  if (name == "America/Denver") return "MST7MDT,M3.2.0,M11.1.0";
  if (name == "America/Los_Angeles") return "PST8PDT,M3.2.0,M11.1.0";
  if (name == "America/Phoenix") return "MST7";
  if (name == "Asia/Tokyo") return "JST-9";
  if (name == "Australia/Sydney") return "AEST-10AEDT,M10.1.0,M4.1.0/3";
  if (name == "UTC") return "UTC0";
  return "";
}

void normalizeTimeZoneConfig() {
  cfg.tzName.trim();
  cfg.tzPosix.trim();

  if (cfg.tzName == "Europe/Prague" || cfg.tzName == "Europe/Berlin") {
    cfg.tzName = "UTC+1 - Czech Republic, Germany, France, Italy";
  } else if (cfg.tzName == "Europe/London") {
    cfg.tzName = "UTC - United Kingdom, Ireland, Portugal";
  } else if (cfg.tzName == "America/New_York") {
    cfg.tzName = "UTC-5 - USA/Canada Eastern, Caribbean";
  } else if (cfg.tzName == "America/Chicago") {
    cfg.tzName = "UTC-6 - USA/Canada Central, Mexico";
  } else if (cfg.tzName == "America/Denver") {
    cfg.tzName = "UTC-7 - USA/Canada Mountain";
  } else if (cfg.tzName == "America/Los_Angeles") {
    cfg.tzName = "UTC-8 - USA/Canada Pacific";
  } else if (cfg.tzName == "America/Phoenix") {
    cfg.tzName = "UTC-7 - Arizona no DST";
  } else if (cfg.tzName == "Asia/Tokyo") {
    cfg.tzName = "UTC+9 - Japan, South Korea";
  } else if (cfg.tzName == "Australia/Sydney") {
    cfg.tzName = "UTC+10 - Eastern Australia";
  }

  if (cfg.tzName.isEmpty()) {
    cfg.tzName = defaultTzName;
  }

  if (cfg.tzName != "Custom") {
    String mapped = posixTzForName(cfg.tzName);
    if (!mapped.isEmpty()) {
      cfg.tzPosix = mapped;
    } else {
      cfg.tzName = defaultTzName;
      cfg.tzPosix = defaultTzPosix;
    }
  }

  if (cfg.tzPosix.isEmpty()) {
    cfg.tzName = defaultTzName;
    cfg.tzPosix = defaultTzPosix;
  }
}

String htmlPage() {
  String page = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Circle Anycubic Monitor</title>
<style>
body{background:#111;color:white;font-family:-apple-system,BlinkMacSystemFont,sans-serif;padding:20px;}
.card{max-width:550px;margin:auto;background:#1c1c1e;padding:20px;border-radius:18px;}
input,select{width:100%;padding:12px;margin-top:5px;margin-bottom:10px;border-radius:10px;border:none;background:#2c2c2e;color:white;box-sizing:border-box;}
button{width:100%;padding:14px;border:none;border-radius:12px;background:#0072CE;color:white;font-size:18px;font-weight:bold;margin-top:10px;}
button.secondary{background:#3a3a3c;font-size:15px;padding:11px;}
a{color:#00A3E0;text-decoration:none;}
a.danger{color:#ff453a;}
label{display:block;margin-top:10px;}
.small{color:#aaa;font-size:14px;line-height:1.4;}
.status{color:#aaa;font-size:13px;min-height:18px;margin-top:6px;}
.suggestions{display:none;background:#2c2c2e;border:1px solid #444;border-radius:10px;margin-top:-4px;margin-bottom:10px;overflow:hidden;}
.suggestion{padding:10px 12px;border-bottom:1px solid #3a3a3c;cursor:pointer;word-break:break-word;}
.suggestion:last-child{border-bottom:none;}
.suggestion:hover{background:#3a3a3c;}
.suggestion small{display:block;color:#aaa;margin-top:3px;}
.config-transfer{margin:14px 0;}
.config-warning{background:#4a2600;border:1px solid #ff9f0a;color:#ffe0b2;padding:12px;border-radius:10px;font-weight:bold;line-height:1.4;}
.links{margin-top:18px;display:flex;gap:14px;flex-wrap:wrap;}
</style>
</head>
<body>
<div class="card">
<h2>Circle Anycubic Monitor</h2>
<p class="small">Firmware: %FW_DISPLAY_VERSION%</p>

<form action="/save" method="POST">

<label>WiFi SSID</label>
<input id="wifi_ssid" name="wifi_ssid" value="%WIFI_SSID%">
<div id="wifi_suggestions" class="suggestions"></div>
<button class="secondary" type="button" onclick="scanWifi()">Scan WiFi</button>
<div id="wifi_status" class="status"></div>

<label>WiFi Password</label>
<input id="wifi_pass" name="wifi_pass" type="password" value="%WIFI_PASS%">
<button class="secondary" type="button" onclick="togglePassword('wifi_pass',this)">Show password</button>

<label>Home Assistant URL</label>
<input name="ha_url" value="%HA_URL%">

<label>Long Lived Token</label>
<input id="ha_token" name="ha_token" type="password" value="%HA_TOKEN%">
<button class="secondary" type="button" onclick="togglePassword('ha_token',this)">Show token</button>

<label>OTA Password</label>
<input id="ota_pass" name="ota_pass" type="password" value="%OTA_PASS%">
<button class="secondary" type="button" onclick="togglePassword('ota_pass',this)">Show password</button>

<label>Time Zone</label>
<input id="tz_name" name="tz_name" value="%TZ_NAME%" autocomplete="off">
<div id="tz_suggestions" class="suggestions"></div>

<label>POSIX Time Zone</label>
<input id="tz_posix" name="tz_posix" value="%TZ_POSIX%">
<p class="small">Used for clock and finish time conversion. Choose Custom to edit manually.</p>

%ENTITY_SECTION%

<div class="config-transfer">
%CONFIG_EXPORT_BUTTON%
<button class="secondary" type="button" onclick="document.getElementById('config_import_file').click()">Import Config (JSON)</button>
<input id="config_import_file" type="file" accept=".json" style="display:none">
<div id="config_transfer_status" class="status" role="status"></div>
<p class="config-warning">Warning: the JSON backup contains credentials in plain text, including the Wi-Fi password, Home Assistant token, and any OTA password. Store it securely; do not share or publish it.</p>
</div>

<button type="submit">Save and Restart</button>
</form>

<div class="links">
<a href="/diagnostics">Diagnostics</a>
<a href="/restart">Restart device</a>
<a class="danger" href="/factory-reset">Factory reset</a>
</div>

</div>

<script>
function togglePassword(id,button){
  const input=document.getElementById(id);
  if(input.type==='password'){
    input.type='text';
    button.textContent='Hide';
  }else{
    input.type='password';
    button.textContent=id==='ha_token'?'Show token':'Show password';
  }
}

const portalMode = %PORTAL_MODE%;

function exportConfigJson(){
  const form=document.querySelector('form[action="/save"]');
  const config={_warning:'Warning: this file contains credentials in plain text, including the Wi-Fi password, Home Assistant token, and any OTA password. Do not share or publish it.'};
  for(const element of form.elements){
    if(element.name) config[element.name]=element.value;
  }
  const blob=new Blob([JSON.stringify(config,null,2)],{type:'application/json'});
  const url=URL.createObjectURL(blob);
  const link=document.createElement('a');
  link.href=url;
  link.download='circle-anycubic-monitor-backup.json';
  document.body.appendChild(link);
  link.click();
  link.remove();
  setTimeout(()=>URL.revokeObjectURL(url),1000);
  document.getElementById('config_transfer_status').textContent='Configuration backup downloaded.';
}

function importConfigJson(file){
  const status=document.getElementById('config_transfer_status');
  if(!file) return;
  const reader=new FileReader();
  reader.onload=function(){
    try{
      const config=JSON.parse(reader.result);
      if(!config||typeof config!=='object'||Array.isArray(config)){
        throw new Error('The JSON root must be an object.');
      }
      const form=document.querySelector('form[action="/save"]');
      let imported=0;
      for(const [name,value] of Object.entries(config)){
        if(name==='_warning') continue;
        const field=form.elements.namedItem(name);
        if(field&&typeof value==='string'){
          field.value=value;
          imported++;
        }
      }
      if(imported===0) throw new Error('No configuration fields recognized.');
      if(portalMode){
        document.getElementById('entity_config_section').style.display='block';
      }
      status.textContent='Import completed. Check the fields, then press Save and Restart to apply the configuration.';
    }catch(error){
      status.textContent='Import failed: '+error.message;
    }
  };
  reader.onerror=function(){status.textContent='Import failed: unable to read the selected file.';};
  reader.readAsText(file);
}

document.addEventListener('DOMContentLoaded',function(){
  document.getElementById('config_import_file').addEventListener('change',function(){
    importConfigJson(this.files&&this.files[0]);
    this.value='';
  });
});

const tzOptions=[
  {label:'UTC-10 - Hawaii',region:'Americas / Pacific',keywords:'hawaii honolulu pacific',posix:'HST10'},
  {label:'UTC-9 - Alaska',region:'Americas',keywords:'alaska anchorage',posix:'AKST9AKDT,M3.2.0,M11.1.0'},
  {label:'UTC-8 - USA/Canada Pacific',region:'Americas',keywords:'usa canada pacific california washington oregon british columbia vancouver los angeles seattle',posix:'PST8PDT,M3.2.0,M11.1.0'},
  {label:'UTC-7 - USA/Canada Mountain',region:'Americas',keywords:'usa canada mountain colorado alberta denver calgary',posix:'MST7MDT,M3.2.0,M11.1.0'},
  {label:'UTC-7 - Arizona no DST',region:'Americas',keywords:'arizona phoenix no daylight saving',posix:'MST7'},
  {label:'UTC-6 - USA/Canada Central, Mexico',region:'Americas',keywords:'usa canada mexico central texas illinois manitoba chicago mexico city',posix:'CST6CDT,M3.2.0,M11.1.0'},
  {label:'UTC-5 - USA/Canada Eastern, Caribbean',region:'Americas',keywords:'usa canada eastern florida new york ontario quebec caribbean cuba jamaica',posix:'EST5EDT,M3.2.0,M11.1.0'},
  {label:'UTC-4 - Canada Atlantic, Caribbean',region:'Americas',keywords:'atlantic canada nova scotia new brunswick puerto rico dominican republic caribbean',posix:'AST4ADT,M3.2.0,M11.1.0'},
  {label:'UTC-3:30 - Newfoundland',region:'Americas',keywords:'newfoundland canada st johns',posix:'NST3:30NDT,M3.2.0,M11.1.0'},
  {label:'UTC-3 - Brazil, Argentina',region:'Americas',keywords:'brazil argentina uruguay chile greenland buenos aires sao paulo rio',posix:'<-03>3'},
  {label:'UTC-1 - Cape Verde, Azores',region:'Atlantic',keywords:'cape verde azores cabo verde',posix:'<-01>1'},
  {label:'UTC - United Kingdom, Ireland, Portugal',region:'Europe / Atlantic',keywords:'uk united kingdom britain ireland portugal london dublin lisbon daylight saving',posix:'GMT0BST,M3.5.0/1,M10.5.0'},
  {label:'UTC - Iceland, Ghana, Senegal',region:'Europe / Africa',keywords:'iceland ghana senegal morocco no daylight saving',posix:'UTC0'},
  {label:'UTC+1 - Czech Republic, Germany, France, Italy',region:'Europe',keywords:'czech republic germany france italy spain netherlands belgium austria poland central europe',posix:'CET-1CEST,M3.5.0,M10.5.0/3'},
  {label:'UTC+2 - Finland, Ukraine, Greece, Egypt, South Africa',region:'Europe / Africa',keywords:'finland ukraine greece baltics egypt south africa eastern europe',posix:'EET-2EEST,M3.5.0/3,M10.5.0/4'},
  {label:'UTC+3 - Turkey, Saudi Arabia, Moscow',region:'Europe / Middle East',keywords:'turkey saudi arabia qatar kuwait iraq moscow russia east africa',posix:'<+03>-3'},
  {label:'UTC+4 - UAE, Oman, Georgia',region:'Middle East / Asia',keywords:'uae united arab emirates dubai oman georgia armenia azerbaijan',posix:'<+04>-4'},
  {label:'UTC+4:30 - Afghanistan',region:'Asia',keywords:'afghanistan kabul',posix:'<+0430>-4:30'},
  {label:'UTC+5 - Pakistan, Kazakhstan',region:'Asia',keywords:'pakistan kazakhstan uzbekistan tajikistan',posix:'PKT-5'},
  {label:'UTC+5:30 - India, Sri Lanka',region:'Asia',keywords:'india sri lanka delhi mumbai kolkata colombo',posix:'IST-5:30'},
  {label:'UTC+5:45 - Nepal',region:'Asia',keywords:'nepal kathmandu',posix:'<+0545>-5:45'},
  {label:'UTC+6 - Bangladesh, Kazakhstan',region:'Asia',keywords:'bangladesh kazakhstan bhutan dhaka almaty',posix:'<+06>-6'},
  {label:'UTC+6:30 - Myanmar',region:'Asia',keywords:'myanmar yangon burma',posix:'<+0630>-6:30'},
  {label:'UTC+7 - Thailand, Vietnam, Western Indonesia',region:'Asia',keywords:'thailand vietnam cambodia laos western indonesia bangkok jakarta',posix:'<+07>-7'},
  {label:'UTC+8 - China, Singapore, Western Australia',region:'Asia / Australia',keywords:'china singapore malaysia philippines taiwan hong kong western australia perth beijing',posix:'CST-8'},
  {label:'UTC+9 - Japan, South Korea',region:'Asia',keywords:'japan korea south korea tokyo seoul',posix:'JST-9'},
  {label:'UTC+9:30 - Central Australia',region:'Australia',keywords:'central australia adelaide darwin south australia northern territory',posix:'ACST-9:30ACDT,M10.1.0,M4.1.0/3'},
  {label:'UTC+10 - Eastern Australia',region:'Australia / Pacific',keywords:'eastern australia sydney melbourne brisbane tasmania',posix:'AEST-10AEDT,M10.1.0,M4.1.0/3'},
  {label:'UTC+11 - Solomon Islands, New Caledonia',region:'Pacific',keywords:'solomon islands new caledonia vanuatu',posix:'<+11>-11'},
  {label:'UTC+12 - New Zealand, Fiji',region:'Pacific',keywords:'new zealand fiji auckland wellington',posix:'NZST-12NZDT,M9.5.0,M4.1.0/3'},
  {label:'UTC+13 - Samoa, Tonga',region:'Pacific',keywords:'samoa tonga',posix:'<+13>-13'},
  {label:'UTC+14 - Kiribati Line Islands',region:'Pacific',keywords:'kiribati line islands kiritimati',posix:'<+14>-14'},
  {label:'UTC',region:'Universal',keywords:'utc gmt zulu universal',posix:'UTC0'},
  {label:'Custom',region:'Advanced',keywords:'manual custom posix',posix:''}
];

function setTimeZone(option){
  const name=document.getElementById('tz_name');
  const posix=document.getElementById('tz_posix');
  name.value=option.label;
  posix.readOnly=option.label!=='Custom';
  if(option.label!=='Custom'){
    posix.value=option.posix;
  }
  document.getElementById('tz_suggestions').style.display='none';
}

function renderTimeZoneSuggestions(){
  const input=document.getElementById('tz_name');
  const box=document.getElementById('tz_suggestions');
  const q=input.value.trim().toLowerCase();
  const matches=tzOptions.filter(o=>{
    const text=(o.label+' '+o.region+' '+o.keywords+' '+o.posix).toLowerCase();
    return !q||text.includes(q);
  }).slice(0,35);
  box.innerHTML='';

  matches.forEach(option=>{
    const row=document.createElement('div');
    row.className='suggestion';
    row.textContent=option.label;

    const small=document.createElement('small');
    small.textContent=option.label==='Custom'?'Manual POSIX time zone':option.region+' | '+option.posix;
    row.appendChild(small);

    row.addEventListener('mousedown',ev=>{
      ev.preventDefault();
      setTimeZone(option);
    });

    box.appendChild(row);
  });

  box.style.display=matches.length?'block':'none';
}

function setupTimeZoneAutocomplete(){
  const input=document.getElementById('tz_name');
  const posix=document.getElementById('tz_posix');
  const selected=tzOptions.find(o=>o.label===input.value);

  if(selected){
    posix.readOnly=selected.label!=='Custom';
    if(selected.label!=='Custom'){
      posix.value=selected.posix;
    }
  }else{
    posix.readOnly=false;
  }

  input.addEventListener('focus',renderTimeZoneSuggestions);
  input.addEventListener('input',renderTimeZoneSuggestions);
}

async function scanWifi(){
  const status=document.getElementById('wifi_status');
  status.textContent='Scanning...';
  renderWifiSuggestions([]);
  try{
    const res=await fetch('/wifi-scan');
    const networks=await res.json();
    renderWifiSuggestions(networks);
    status.textContent=networks.length+' networks found';
  }catch(e){
    status.textContent='WiFi scan failed';
  }
}

function renderWifiSuggestions(networks){
  const box=document.getElementById('wifi_suggestions');
  const input=document.getElementById('wifi_ssid');
  box.innerHTML='';

  if(networks.length===0){
    box.style.display='none';
    return;
  }

  networks.forEach(n=>{
    const row=document.createElement('div');
    row.className='suggestion';
    row.textContent=n.ssid;

    const small=document.createElement('small');
    small.textContent=n.rssi+' dBm'+(n.secure?' - secured':' - open');
    row.appendChild(small);

    row.addEventListener('mousedown',ev=>{
      ev.preventDefault();
      input.value=n.ssid;
      box.style.display='none';
      document.getElementById('wifi_status').textContent='Selected '+n.ssid;
    });

    box.appendChild(row);
  });

  box.style.display='block';
}

document.addEventListener('click',ev=>{
  const wifiBox=document.getElementById('wifi_suggestions');
  const wifiInput=document.getElementById('wifi_ssid');
  if(ev.target!==wifiInput&&!wifiBox.contains(ev.target)){
    wifiBox.style.display='none';
  }

  const tzBox=document.getElementById('tz_suggestions');
  const tzInput=document.getElementById('tz_name');
  if(ev.target!==tzInput&&!tzBox.contains(ev.target)){
    tzBox.style.display='none';
  }
});

window.addEventListener('load',setupTimeZoneAutocomplete);
</script>
</body>
</html>
)rawliteral";

  String entitySection = R"rawliteral(
<div id="entity_config_section" style="display:%ENTITY_DISPLAY%">
<p class="small">Paste the Home Assistant entity IDs for your Anycubic Kobra X. Examples are shown in each field.</p>
<label>Phase Entity</label>
<input name="ent_phase" value="%ENT_PHASE%" placeholder="sensor.kobra_x_current_status">

<label>Print Status Entity</label>
<input name="ent_status" value="%ENT_STATUS%" placeholder="sensor.kobra_x_job_state">

<label>Progress Entity</label>
<input name="ent_progress" value="%ENT_PROGRESS%" placeholder="sensor.kobra_x_job_progress">

<label>Filament Entity</label>
<input name="ent_filament" value="%ENT_FILAMENT%" placeholder="sensor.kobra_x_ace_loaded_slot">

<label>Finish Time Entity</label>
<input name="ent_finish" value="%ENT_FINISH%" placeholder="sensor.kobra_x_job_eta">

<label>Nozzle Temp Entity</label>
<input name="ent_nozzle" value="%ENT_NOZZLE%" placeholder="sensor.kobra_x_nozzle_temperature">

<label>Bed Temp Entity</label>
<input name="ent_bed" value="%ENT_BED%" placeholder="sensor.kobra_x_hotbed_temperature">

<label>Current Layer Entity</label>
<input name="ent_layer" value="%ENT_LAYER%" placeholder="sensor.kobra_x_job_current_layer">

<label>Total Layers Entity</label>
<input name="ent_layers" value="%ENT_LAYERS%" placeholder="sensor.kobra_x_job_total_layers">

<label>Filament Used (mm) Entity</label>
<input name="ent_weight" value="%ENT_WEIGHT%" placeholder="sensor.kobra_x_job_filament_used">
</div>
)rawliteral";

  page.replace("%ENTITY_SECTION%", entitySection);
  page.replace("%ENTITY_DISPLAY%", portalMode ? "none" : "block");
  page.replace("%CONFIG_EXPORT_BUTTON%", portalMode ? "" : "<button class='secondary' type='button' onclick='exportConfigJson()'>Export Config (JSON)</button>");
  page.replace("%PORTAL_MODE%", portalMode ? "true" : "false");

  page.replace("%FW_VERSION%", FW_VERSION);
  page.replace("%FW_DISPLAY_VERSION%", FW_DISPLAY_VERSION);

  page.replace("%WIFI_SSID%", htmlEscape(cfg.wifiSsid));
  page.replace("%WIFI_PASS%", htmlEscape(cfg.wifiPass));
  page.replace("%HA_URL%", htmlEscape(cfg.haUrl));
  page.replace("%HA_TOKEN%", htmlEscape(cfg.haToken));
  page.replace("%OTA_PASS%", htmlEscape(cfg.otaPass));
  page.replace("%TZ_NAME%", htmlEscape(cfg.tzName));
  page.replace("%TZ_POSIX%", htmlEscape(cfg.tzPosix));

  page.replace("%ENT_PHASE%", htmlEscape(cfg.entityPhase));
  page.replace("%ENT_STATUS%", htmlEscape(cfg.entityStatus));
  page.replace("%ENT_PROGRESS%", htmlEscape(cfg.entityProgress));
  page.replace("%ENT_FILAMENT%", htmlEscape(cfg.entityFilament));
  page.replace("%ENT_FINISH%", htmlEscape(cfg.entityFinishTime));
  page.replace("%ENT_NOZZLE%", htmlEscape(cfg.entityNozzleTemp));
  page.replace("%ENT_BED%", htmlEscape(cfg.entityBedTemp));
  page.replace("%ENT_LAYER%", htmlEscape(cfg.entityCurrentLayer));
  page.replace("%ENT_LAYERS%", htmlEscape(cfg.entityTotalLayers));
  page.replace("%ENT_WEIGHT%", htmlEscape(cfg.entityFilamentWeight));

  return page;
}

/**********************************************************
 * DIAGNOSTICS PAGE
 *
 * Jednoduchá diagnostická stránka:
 * - IP adresa
 * - WiFi RSSI
 * - stav WebSocketu
 * - aktuální data tiskárny
 **********************************************************/
String diagnosticsPage() {
  String page = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Diagnostics</title>
<style>
body{background:#111;color:white;font-family:-apple-system,BlinkMacSystemFont,sans-serif;padding:20px;}
.card{max-width:550px;margin:auto;background:#1c1c1e;padding:20px;border-radius:18px;}
.row{display:flex;justify-content:space-between;border-bottom:1px solid #333;padding:9px 0;gap:16px;}
.key{color:#aaa;}
.value{text-align:right;word-break:break-word;}
a{color:#00A3E0;text-decoration:none;}
</style>
</head>
<body>
<div class="card">
<h2>Diagnostics</h2>
%ROWS%
<br>
<a href="/">Back</a>
</div>
</body>
</html>
)rawliteral";

  String rows = "";

  auto addRow = [&](String key, String value) {
    rows += "<div class='row'><div class='key'>";
    rows += htmlEscape(key);
    rows += "</div><div class='value'>";
    rows += htmlEscape(value);
    rows += "</div></div>";
  };

  addRow("Firmware", FW_VERSION);
  addRow("Mode", portalMode ? "AP Portal" : "WiFi Client");
  addRow("WiFi", WiFi.status() == WL_CONNECTED ? "Connected" : "Disconnected");
  addRow("IP", WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : WiFi.softAPIP().toString());
  addRow("RSSI", WiFi.status() == WL_CONNECTED ? String(WiFi.RSSI()) + " dBm" : "-");
  addRow("Free heap", String(ESP.getFreeHeap()));
  addRow("HA URL", cfg.haUrl);
  addRow("HA Auth Invalid", haAuthInvalid ? "Yes" : "No");
  addRow("Time Zone", cfg.tzName);
  addRow("POSIX TZ", cfg.tzPosix);
  addRow("WS Auth", wsAuthenticated ? "OK" : "No");
  addRow("WS Subscribed", wsSubscribed ? "OK" : "No");
  addRow("WS Connect Failed", wsConnectFailed ? "Yes" : "No");
  addRow("Last WS RX", lastWsRxMs == 0 ? "Never" : String((millis() - lastWsRxMs) / 1000) + "s ago");
  addRow("Last HA WS Pong", lastWsHaPongMs == 0 ? "Never" : String((millis() - lastWsHaPongMs) / 1000) + "s ago");
  addRow("WS Reconnects", String(wsReconnectCount));
  addRow("WS Retry Backoff", String(wsReconnectDelayMs / 1000) + "s");
  addRow("First HA read", firstHaReadDone ? "OK" : "No");
  addRow("OTA", otaReady ? (otaActive ? "Updating " + String(otaProgress) + "%" : "Ready") : "Disabled");
  addRow("OTA Password", cfg.otaPass.isEmpty() ? "Not set" : "Set");
  addRow("Phase", data.phase);
  addRow("Status", data.status);
  addRow("Progress", isnan(data.progress) ? "-" : String(data.progress, 1));
  addRow("Filament", data.filament);
  addRow("Nozzle", isnan(data.nozzleTemp) ? "-" : String(data.nozzleTemp, 1));
  addRow("Bed", isnan(data.bedTemp) ? "-" : String(data.bedTemp, 1));
  addRow("Layer", (isnan(data.currentLayer) || isnan(data.totalLayers)) ? "-" : String((int)data.currentLayer) + " / " + String((int)data.totalLayers));
  addRow("Filament Used", isnan(data.filamentUsedMm) ? "-" : String(data.filamentUsedMm, 0) + " mm");

  page.replace("%ROWS%", rows);

  return page;
}

/**********************************************************
 * WEB SERVER HANDLERS
 **********************************************************/
void handleRoot() {
  server.send(200, "text/html", htmlPage());
}

void handleDiagnostics() {
  server.send(200, "text/html", diagnosticsPage());
}

void handleWifiScan() {
  int count = WiFi.scanNetworks(false, true);
  String json = "[";

  for (int i = 0; i < count; i++) {
    if (i > 0) json += ",";

    json += "{\"ssid\":\"";
    json += jsonEscape(WiFi.SSID(i));
    json += "\",\"rssi\":";
    json += String(WiFi.RSSI(i));
    json += ",\"secure\":";
    json += (WiFi.encryptionType(i) == WIFI_AUTH_OPEN) ? "false" : "true";
    json += "}";
  }

  json += "]";
  WiFi.scanDelete();

  server.send(200, "application/json", json);
}

String restartReturnPage(String title, String message, String guidance) {
  String guidanceBlock = "";
  if (guidance.length() > 0) {
    guidanceBlock = "<p class=\"small\">" + htmlEscape(guidance) + "</p>";
  }

  String page = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>%TITLE%</title>
<style>
body{background:#111;color:white;font-family:-apple-system,BlinkMacSystemFont,sans-serif;padding:20px;}
.card{max-width:550px;margin:auto;background:#1c1c1e;padding:20px;border-radius:18px;}
.small{color:#aaa;font-size:14px;line-height:1.4;}
a{color:#00A3E0;text-decoration:none;}
</style>
</head>
<body>
<div class="card">
<h2>%TITLE%</h2>
<p>%MESSAGE%</p>
%GUIDANCE_BLOCK%
<p class="small">If the device keeps the same network address, this page will try to reopen the configuration automatically.</p>
<p><a href="/">Try opening configuration</a></p>
</div>
<script>
function tryOpenConfig(){
  fetch('/',{cache:'no-store'})
    .then(r=>{
      if(r.ok){
        window.location.href='/';
      }else{
        setTimeout(tryOpenConfig,1000);
      }
    })
    .catch(()=>setTimeout(tryOpenConfig,1000));
}
setTimeout(tryOpenConfig,3000);
</script>
</body>
</html>
)rawliteral";

  page.replace("%TITLE%", htmlEscape(title));
  page.replace("%MESSAGE%", htmlEscape(message));
  page.replace("%GUIDANCE_BLOCK%", guidanceBlock);
  return page;
}

void handleRestart() {
  server.send(200, "text/html", restartReturnPage(
    "Restarting...",
    "Restarting device...",
    ""
  ));
  delay(800);
  ESP.restart();
}

void handleFactoryReset() {
  String page = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Factory Reset</title>
<style>
body{background:#111;color:white;font-family:-apple-system,BlinkMacSystemFont,sans-serif;padding:20px;}
.card{max-width:550px;margin:auto;background:#1c1c1e;padding:20px;border-radius:18px;}
.warn{color:#ff453a;font-weight:bold;}
button{width:100%;padding:14px;border:none;border-radius:12px;background:#ff453a;color:white;font-size:18px;font-weight:bold;margin-top:10px;}
a{display:block;color:#00A3E0;text-decoration:none;margin-top:18px;}
</style>
</head>
<body>
<div class="card">
<h2>Factory Reset</h2>
<p class="warn">This will erase WiFi, Home Assistant, OTA, time zone, and entity configuration.</p>
<p>The device will restart and open the setup portal if it cannot connect to WiFi.</p>
<form action="/factory-reset-confirm" method="POST">
<button type="submit">Confirm Factory Reset</button>
</form>
<a href="/">Cancel and go back</a>
</div>
</body>
</html>
)rawliteral";

  server.send(200, "text/html", page);
}

void handleFactoryResetConfirm() {
  prefs.begin("cbm", false);
  prefs.clear();
  prefs.end();

  server.send(200, "text/html", "<h2>Factory reset done.</h2><p>Restarting...</p>");
  delay(1200);
  ESP.restart();
}

void handleSave() {
  Serial.printf("POST /save received %d argument(s)\n", server.args());
  for (int i = 0; i < server.args(); i++) {
    String argName = server.argName(i);
    String argValue = server.arg(i);
    Serial.print("POST ");
    Serial.print(argName);
    if (argName == "wifi_pass" || argName == "ha_token" || argName == "ota_pass") {
      Serial.print("=(redacted, length ");
      Serial.print(argValue.length());
      Serial.println(")");
    } else {
      Serial.print("=");
      Serial.println(argValue);
    }
  }

  const char *requiredBaseArgs[] = {
    "wifi_ssid", "wifi_pass", "ha_url", "ha_token",
    "ota_pass", "tz_name", "tz_posix"
  };
  for (const char *argName : requiredBaseArgs) {
    if (!server.hasArg(argName)) {
      Serial.print("ERROR: POST missing required field ");
      Serial.println(argName);
      server.send(400, "text/plain", String("Missing form field: ") + argName);
      return;
    }
  }

  const char *entityArgs[] = {
    "ent_phase", "ent_status", "ent_progress", "ent_filament",
    "ent_finish", "ent_nozzle", "ent_bed", "ent_layer",
    "ent_layers", "ent_weight"
  };
  bool anyEntityArg = false;
  bool allEntityArgs = true;
  for (const char *argName : entityArgs) {
    anyEntityArg |= server.hasArg(argName);
    allEntityArgs &= server.hasArg(argName);
  }
  if (anyEntityArg && !allEntityArgs) {
    Serial.println("ERROR: incomplete entity configuration POST; refusing partial save");
    server.send(400, "text/plain", "Some entity fields were missing from the form submission. Nothing was saved; please reload and retry.");
    return;
  }

  cfg.wifiSsid = server.arg("wifi_ssid");
  cfg.wifiPass = server.arg("wifi_pass");
  cfg.haUrl = server.arg("ha_url");
  cfg.haToken = server.arg("ha_token");
  cfg.otaPass = server.arg("ota_pass");
  cfg.tzName = server.arg("tz_name");
  cfg.tzPosix = server.arg("tz_posix");
  normalizeTimeZoneConfig();

  if (server.hasArg("ent_phase")) cfg.entityPhase = server.arg("ent_phase");
  if (server.hasArg("ent_status")) cfg.entityStatus = server.arg("ent_status");
  if (server.hasArg("ent_progress")) cfg.entityProgress = server.arg("ent_progress");
  if (server.hasArg("ent_filament")) cfg.entityFilament = server.arg("ent_filament");
  if (server.hasArg("ent_finish")) cfg.entityFinishTime = server.arg("ent_finish");
  if (server.hasArg("ent_nozzle")) cfg.entityNozzleTemp = server.arg("ent_nozzle");
  if (server.hasArg("ent_bed")) cfg.entityBedTemp = server.arg("ent_bed");
  if (server.hasArg("ent_layer")) cfg.entityCurrentLayer = server.arg("ent_layer");
  if (server.hasArg("ent_layers")) cfg.entityTotalLayers = server.arg("ent_layers");
  if (server.hasArg("ent_weight")) cfg.entityFilamentWeight = server.arg("ent_weight");

  Serial.println(anyEntityArg ? "POST includes all 10 entity fields" : "POST has no entity fields; preserving existing mappings");

  if (!saveConfig()) {
    server.send(500, "text/plain", "Configuration could not be verified in flash. Please retry without restarting the device.");
    return;
  }

  server.send(200, "text/html", restartReturnPage(
    "Saved.",
    "Restarting device...",
    "If this was the first setup, reconnect to your normal WiFi network, find this device in your router or network device list, then open its IP address to finish configuration."
  ));
  delay(1200);
  ESP.restart();
}

/**********************************************************
 * WEB SERVER SETUP
 **********************************************************/
void setupWebServer() {
  server.on("/", handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/diagnostics", handleDiagnostics);
  server.on("/wifi-scan", handleWifiScan);
  server.on("/restart", handleRestart);
  server.on("/factory-reset", HTTP_GET, handleFactoryReset);
  server.on("/factory-reset-confirm", HTTP_POST, handleFactoryResetConfirm);
  server.onNotFound([]() {
    if (portalMode) {
      server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
      server.send(302, "text/plain", "Redirecting to setup portal");
    } else {
      server.send(404, "text/plain", "Not found");
    }
  });
  server.begin();

  Serial.println("Web server started");
}

/**********************************************************
 * CONFIGURATION PORTAL
 *
 * Spustí vlastní hotspot pouze pokud není možné
 * připojit se k uložené WiFi síti.
 **********************************************************/
void startPortal() {
  portalMode = true;

  // Keep setup mode isolated from station reconnect attempts. A moderate TX
  // level avoids stressing the small C3 board while remaining suitable nearby.
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, false);
  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);
  WiFi.setTxPower(WIFI_POWER_11dBm);
  bool apStarted = WiFi.softAP(apSsid, apPass, 1, false, 4);

  if (apStarted) {
    dnsServer.start(53, "*", WiFi.softAPIP());
    Serial.println("Captive DNS started");
  } else {
    Serial.println("ERROR: SoftAP start failed");
  }

  setupWebServer();

  Serial.println("Portal started");
  Serial.print("AP IP: ");
  Serial.println(WiFi.softAPIP());
  Serial.print("AP SSID: ");
  Serial.println(apSsid);
}

/**********************************************************
 * WIFI CONNECTION
 *
 * Připojení k domácí WiFi.
 * Pokud se připojení podaří, web server běží
 * na lokální IP adrese zařízení.
 **********************************************************/
bool connectWifi() {
  if (cfg.wifiSsid.isEmpty()) return false;

  showBootMessage("WiFi", "Connecting");

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setTxPower(WIFI_POWER_11dBm);
  WiFi.setAutoReconnect(true);
  WiFi.begin(cfg.wifiSsid.c_str(), cfg.wifiPass.c_str());

  Serial.print("Connecting to WiFi");

  unsigned long start = millis();
  unsigned long lastDot = 0;

  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    serviceDisplayDuringSetup(20);

    if (millis() - lastDot >= 500) {
      lastDot = millis();
      Serial.print(".");
    }
  }

  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    portalMode = false;

    Serial.println("WiFi connected.");
    Serial.print("STA IP: ");
    Serial.println(WiFi.localIP());

    setupWebServer();
    showBootMessage("WiFi", WiFi.localIP().toString());

    return true;
  }

  return false;
}

void handleWiFiEvent(arduino_event_id_t event, arduino_event_info_t) {
  if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    wifiDisconnectedEvent = true;
  } else if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
    wifiGotIpEvent = true;
  }
}

/**********************************************************
 * HOME ASSISTANT URL HELPERS
 **********************************************************/
String normalizedHaUrl() {
  String url = cfg.haUrl;
  url.trim();

  if (url.endsWith("/")) {
    url.remove(url.length() - 1);
  }

  return url;
}

String buildRestUrl(String entityId) {
  String url = normalizedHaUrl();
  url += "/api/states/";
  url += entityId;
  return url;
}

String buildWsUrl() {
  String url = normalizedHaUrl();

  if (url.startsWith("https://")) {
    url.replace("https://", "wss://");
  } else if (url.startsWith("http://")) {
    url.replace("http://", "ws://");
  } else {
    url = "ws://" + url;
  }

  url += "/api/websocket";
  return url;
}

/**********************************************************
 * DATA CONVERSION HELPERS
 **********************************************************/
String normalizePrinterState(String value) {
  value.trim();

  if (value.equalsIgnoreCase("none") ||
      value.equalsIgnoreCase("null")) {
    return "";
  }

  if (value.equalsIgnoreCase("unavailable")) {
    return "unavailable";
  }

  return value;
}

float stateToFloat(String value) {
  value.trim();

  if (value.isEmpty() ||
      value.equalsIgnoreCase("unknown") ||
      value.equalsIgnoreCase("unavailable") ||
      value.equalsIgnoreCase("none") ||
      value.equalsIgnoreCase("null")) {
    return NAN;
  }

  char *endPtr = nullptr;
  float parsed = strtof(value.c_str(), &endPtr);

  if (endPtr == value.c_str()) {
    return NAN;
  }

  while (*endPtr == ' ' || *endPtr == '\t') {
    endPtr++;
  }

  if (*endPtr != '\0' || !isfinite(parsed)) {
    return NAN;
  }

  return parsed;
}

bool isKnownEntity(const char *entityId) {
  if (entityId == nullptr) return false;
  return cfg.entityPhase.equals(entityId) ||
         cfg.entityStatus.equals(entityId) ||
         cfg.entityProgress.equals(entityId) ||
         cfg.entityFilament.equals(entityId) ||
         cfg.entityFinishTime.equals(entityId) ||
         cfg.entityNozzleTemp.equals(entityId) ||
         cfg.entityBedTemp.equals(entityId) ||
         cfg.entityCurrentLayer.equals(entityId) ||
         cfg.entityTotalLayers.equals(entityId) ||
         cfg.entityFilamentWeight.equals(entityId);
}

/**********************************************************
 * PRINTER DATA UPDATE
 *
 * Aktualizuje interní data podle entity_id.
 **********************************************************/
void updatePrinterData(const char *entityId, const char *rawState) {
  if (entityId == nullptr || rawState == nullptr) return;
  String state = normalizePrinterState(String(rawState));

  if (cfg.entityPhase.equals(entityId)) {
    data.phase = state;
  } else if (cfg.entityStatus.equals(entityId)) {
    data.status = state;
  } else if (cfg.entityProgress.equals(entityId)) {
    data.progress = stateToFloat(state);
  } else if (cfg.entityFilament.equals(entityId)) {
    data.filament = state;
  } else if (cfg.entityFinishTime.equals(entityId)) {
    data.finishTime = state;
  } else if (cfg.entityNozzleTemp.equals(entityId)) {
    data.nozzleTemp = stateToFloat(state);
  } else if (cfg.entityBedTemp.equals(entityId)) {
    data.bedTemp = stateToFloat(state);
  } else if (cfg.entityCurrentLayer.equals(entityId)) {
    data.currentLayer = stateToFloat(state);
  } else if (cfg.entityTotalLayers.equals(entityId)) {
    data.totalLayers = stateToFloat(state);
  } else if (cfg.entityFilamentWeight.equals(entityId)) {
    data.filamentUsedMm = stateToFloat(state);
  }
}

void serviceUiDuringRest() {
  server.handleClient();
  if (portalMode) {
    dnsServer.processNextRequest();
  }

  if (otaReady) {
    ArduinoOTA.handle();
  }

  serviceDisplayDuringSetup();
}

/**********************************************************
 * HOME ASSISTANT REST API
 *
 * Used during startup to populate state before the WebSocket events arrive.
 **********************************************************/
bool readOneInitialState(String entityId) {
  if (entityId.isEmpty()) return false;

  HTTPClient http;

  http.begin(buildRestUrl(entityId));
  http.useHTTP10(true);
  http.setReuse(false);
  http.setConnectTimeout(initialStateRequestTimeout);
  http.setTimeout(initialStateRequestTimeout);
  http.addHeader("Authorization", "Bearer " + cfg.haToken);
  http.addHeader("Content-Type", "application/json");

  int code = http.GET();

  if (code != 200) {
    Serial.print("REST state error ");
    Serial.print(code);
    Serial.print(" for ");
    Serial.println(entityId);
    http.end();
    return false;
  }

  StaticJsonDocument<64> filter;
  filter["state"] = true;
  StaticJsonDocument<256> doc;
  DeserializationError error = deserializeJson(
    doc,
    http.getStream(),
    DeserializationOption::Filter(filter)
  );

  http.end();

  if (error) {
    Serial.print("REST state JSON error for ");
    Serial.print(entityId);
    Serial.print(": ");
    Serial.println(error.c_str());
    return false;
  }

  String state = doc["state"] | "";

  updatePrinterData(entityId.c_str(), state.c_str());

  Serial.print("REST state: ");
  Serial.print(entityId);
  Serial.print(" = ");
  Serial.println(state);

  return true;
}

void readInitialStates(bool showProgress = true) {
  if (WiFi.status() != WL_CONNECTED) return;
  if (cfg.haUrl.isEmpty() || cfg.haToken.isEmpty()) return;

  Serial.println(showProgress ? "Reading initial HA states..." : "Refreshing HA states...");

  int loaded = 0;
  unsigned long start = millis();

  const int totalEntities = 10;
  String entities[totalEntities] = {
    cfg.entityPhase,
    cfg.entityStatus,
    cfg.entityProgress,
    cfg.entityFilament,
    cfg.entityFinishTime,
    cfg.entityNozzleTemp,
    cfg.entityBedTemp,
    cfg.entityCurrentLayer,
    cfg.entityTotalLayers,
    cfg.entityFilamentWeight
  };

  for (int i = 0; i < totalEntities; i++) {
    if (millis() - start > initialStateTotalTimeout) {
      Serial.println("Initial HA states timeout, continuing boot.");
      if (showProgress) {
        showBootMessage("HA", "REST timeout");
      }
      serviceUiDuringRest();
      break;
    }

    if (showProgress) {
      showBootMessage("HA", "Reading " + String(i + 1) + "/" + String(totalEntities));
    }
    loaded += readOneInitialState(entities[i]) ? 1 : 0;
    serviceUiDuringRest();
  }

  if (loaded > 0) {
    firstHaReadDone = true;
  }

  uiDirty = true;

  Serial.print("Initial states loaded: ");
  Serial.println(loaded);
  lastWsRestFallbackMs = millis();
}

/**********************************************************
 * HOME ASSISTANT WEBSOCKET API
 *
 * Živé změny stavů z Home Assistantu.
 * Po připojení se přihlásí přes Long Lived Token
 * a odebírá state_changed eventy.
 **********************************************************/
void recordWsFailure(const char *reason) {
  if (!wsFailureRecorded) {
    wsFailureRecorded = true;
    if (wsConsecutiveFailures < 4) wsConsecutiveFailures++;

    switch (wsConsecutiveFailures) {
      case 0: wsReconnectDelayMs = wsReconnectBaseInterval; break;
      case 1: wsReconnectDelayMs = 5000; break;
      case 2: wsReconnectDelayMs = 10000; break;
      case 3: wsReconnectDelayMs = 20000; break;
      default: wsReconnectDelayMs = wsReconnectMaxInterval; break;
    }
  }

  Serial.print("WS reconnect scheduled after ");
  Serial.print(reason);
  Serial.print("; backoff ");
  Serial.print(wsReconnectDelayMs / 1000);
  Serial.println("s");
}

void scheduleRuntimeStateRefresh() {
  runtimeStateRefreshActive = true;
  runtimeStateRefreshIndex = 0;
  lastRuntimeRestRequestMs = 0;
}

String configuredEntityAt(int index) {
  switch (index) {
    case 0: return cfg.entityPhase;
    case 1: return cfg.entityStatus;
    case 2: return cfg.entityProgress;
    case 3: return cfg.entityFilament;
    case 4: return cfg.entityFinishTime;
    case 5: return cfg.entityNozzleTemp;
    case 6: return cfg.entityBedTemp;
    case 7: return cfg.entityCurrentLayer;
    case 8: return cfg.entityTotalLayers;
    case 9: return cfg.entityFilamentWeight;
    default: return "";
  }
}

void subscribeStateChanged() {
  int id = wsNextId++;
  wsSubscribeId = id;
  wsSubscribed = false;

  String msg = "{\"id\":";
  msg += String(id);
  msg += ",\"type\":\"subscribe_events\",\"event_type\":\"state_changed\"}";

  Serial.println("Subscribing to state_changed...");
  if (!wsClient.available() || !wsClient.send(msg)) {
    Serial.println("WS subscribe send failed: socket is closed");
    wsNeedsReconnect = true;
    recordWsFailure("subscribe send failure");
  }
}

void handleWsStateChanged(const char *msg) {
  // HA events include complete attributes, sometimes with large metadata
  // objects the monitor never reads. Filter them before parsing to limit heap
  // use for every state_changed event received on the shared WebSocket.
  StaticJsonDocument<256> filter;
  filter["type"] = true;
  filter["event"]["event_type"] = true;
  filter["event"]["data"]["entity_id"] = true;
  filter["event"]["data"]["new_state"]["state"] = true;
  StaticJsonDocument<512> doc;

  DeserializationError error = deserializeJson(
    doc,
    msg,
    DeserializationOption::Filter(filter)
  );

  if (error) {
    Serial.print("WS JSON error: ");
    Serial.println(error.c_str());
    return;
  }

  const char *type = doc["type"] | "";
  if (strcmp(type, "event") != 0) return;

  const char *eventType = doc["event"]["event_type"] | "";
  if (strcmp(eventType, "state_changed") != 0) return;

  const char *entityId = doc["event"]["data"]["entity_id"] | "";
  const char *state = doc["event"]["data"]["new_state"]["state"] | "";

  if (entityId[0] == '\0') return;

  if (!isKnownEntity(entityId)) return;

  updatePrinterData(entityId, state);
  firstHaReadDone = true;
  uiDirty = true;

  Serial.print("WS update: ");
  Serial.print(entityId);
  Serial.print(" = ");
  Serial.println(state);
}

void onWsMessage(WebsocketsMessage message) {
  // `data()` converts the message's std::string into a second Arduino String.
  // Parse the message buffer in place to avoid a full-size extra heap copy.
  const char *msg = message.c_str();
  if (msg == nullptr) return;
  lastWsRxMs = millis();

  if (strstr(msg, "\"type\":\"auth_required\"") != nullptr) {
    Serial.println("WS auth_required");

    String auth = "{\"type\":\"auth\",\"access_token\":\"";
    auth += cfg.haToken;
    auth += "\"}";

    if (!wsClient.available() || !wsClient.send(auth)) {
      Serial.println("WS auth send failed: socket is closed");
      wsNeedsReconnect = true;
      recordWsFailure("auth send failure");
    } else {
      Serial.println("WS auth message sent");
    }
    return;
  }

  if (strstr(msg, "\"type\":\"auth_ok\"") != nullptr) {
    Serial.println("WS AUTH OK");
    wsAuthenticated = true;
    haAuthInvalid = false;
    wsConsecutiveFailures = 0;
    wsReconnectDelayMs = wsReconnectBaseInterval;
    wsFailureRecorded = false;
    subscribeStateChanged();
    uiDirty = true;
    return;
  }

  if (strstr(msg, "\"type\":\"auth_invalid\"") != nullptr) {
    Serial.println("WS AUTH INVALID");
    StaticJsonDocument<256> authError;
    if (!deserializeJson(authError, msg) && authError["message"].is<const char*>()) {
      Serial.print("HA auth error: ");
      Serial.println(authError["message"].as<const char*>());
    }
    wsAuthenticated = false;
    wsSubscribed = false;
    haAuthInvalid = true;
    wsNeedsReconnect = true;
    recordWsFailure("HA rejected authentication");
    uiDirty = true;
    return;
  }

  if (strstr(msg, "\"type\":\"pong\"") != nullptr) {
    StaticJsonDocument<128> doc;
    DeserializationError error = deserializeJson(doc, msg);
    if (!error && (int)(doc["id"] | 0) == wsHeartbeatId) {
      lastWsHaPongMs = millis();
    }
    return;
  }

  if (strstr(msg, "\"type\":\"result\"") != nullptr) {
    DynamicJsonDocument doc(1024);
    DeserializationError error = deserializeJson(doc, msg);

    if (error) {
      Serial.print("WS result JSON error: ");
      Serial.println(error.c_str());
      return;
    }

    int id = doc["id"] | 0;
    bool success = doc["success"] | false;

    if (id == wsSubscribeId) {
      wsSubscribed = success;

      if (success) {
        Serial.println("WS SUBSCRIBE OK");
        lastWsHaPongMs = millis();
        wsConsecutiveFailures = 0;
        wsReconnectDelayMs = wsReconnectBaseInterval;
        wsFailureRecorded = false;
      } else {
        Serial.println("WS SUBSCRIBE FAILED");
        recordWsFailure("state_changed subscription rejected");
        wsNeedsReconnect = true;
      }

      uiDirty = true;
    }

    if (!success && doc["error"]["message"].is<const char*>()) {
      Serial.print("WS result error: ");
      Serial.println(doc["error"]["message"].as<const char*>());
    }

    return;
  }

  if (strstr(msg, "\"event_type\":\"state_changed\"") != nullptr) {
    handleWsStateChanged(msg);
    return;
  }
}

void onWsEvent(WebsocketsEvent event, String eventData) {
  if (event == WebsocketsEvent::ConnectionOpened) {
    Serial.println("WebSocket transport opened");
    wsConnectionStartedMs = millis();
    lastWsRxMs = millis();
    lastWsHaPongMs = 0;
    lastWsPingMs = lastWsRxMs;
    wsConnectFailed = false;
    uiDirty = true;
  }

  if (event == WebsocketsEvent::ConnectionClosed) {
    Serial.print("WebSocket connection closed: ");
    Serial.println(eventData);
    wsAuthenticated = false;
    wsSubscribed = false;
    wsConnectFailed = true;
    wsNeedsReconnect = true;
    recordWsFailure("connection closed");
    uiDirty = true;
  }

  if (event == WebsocketsEvent::GotPing) {
    lastWsRxMs = millis();
    if (wsClient.available() && wsClient.pong(eventData)) {
      Serial.println("WS control PING received; control PONG sent");
    } else {
      Serial.println("WS control PING received; control PONG send failed");
      wsNeedsReconnect = true;
      recordWsFailure("control PONG send failure");
    }
  }

  if (event == WebsocketsEvent::GotPong) {
    lastWsRxMs = millis();
    Serial.println("WS Pong");
  }
}

bool connectWebSocket() {
  if (cfg.haUrl.isEmpty() || cfg.haToken.isEmpty()) return false;
  if (WiFi.status() != WL_CONNECTED) return false;

  lastWsReconnectAttempt = millis();

  String url = buildWsUrl();

  Serial.print("Connecting WebSocket: ");
  Serial.println(url);

  // TinyWebsockets has no setReconnectInterval(); reconnect scheduling is
  // handled by the main loop. Dispose of any live/stale connection first.
  if (wsClient.available()) {
    Serial.println("Closing previous WebSocket before connect");
    wsClient.close();
  }

  wsClient.onMessage(onWsMessage);
  wsClient.onEvent(onWsEvent);

  wsFailureRecorded = false;
  bool ok = wsClient.connect(url);

  if (ok) {
    Serial.println("WS connect OK");
    if (wsHasConnectedOnce) {
      wsReconnectCount++;
    } else {
      wsHasConnectedOnce = true;
    }
    lastWsRxMs = millis();
    lastWsPingMs = lastWsRxMs;
    lastWsHaPongMs = 0;
    wsConnectionStartedMs = lastWsRxMs;
    wsConnectFailed = false;
    wsNeedsReconnect = false;
    return true;
  }

  Serial.println("WS connect failed");
  Serial.print("WS close reason code: ");
  Serial.println((int)wsClient.getCloseReason());
  wsConnectFailed = true;
  wsNeedsReconnect = true;
  recordWsFailure("WebSocket TCP/HTTP upgrade failed");
  return false;
}

/**********************************************************
 * PRINTER STATE HELPERS
 **********************************************************/
bool statusPaused() {
  return data.status.equalsIgnoreCase("pause") ||
         data.status.equalsIgnoreCase("paused") ||
         data.phase.equalsIgnoreCase("pause") ||
         data.phase.equalsIgnoreCase("paused");
}

bool objectDetectionPhase() {
  return data.phase.equalsIgnoreCase("heatbed_surface_foreign_object_detection") ||
         data.phase.equalsIgnoreCase("heatbed_underside_foreign_object_detection");
}

bool objectDetection() {
  return objectDetectionPhase() && statusPaused();
}

bool isOfflineState() {
  return data.phase.equalsIgnoreCase("offline") ||
         data.phase.equalsIgnoreCase("unavailable") ||
         data.status.equalsIgnoreCase("offline") ||
         data.status.equalsIgnoreCase("unavailable");
}

bool isFinishedState() {
  return data.phase.equalsIgnoreCase("finish") ||
         data.phase.equalsIgnoreCase("finished") ||
         data.phase.equalsIgnoreCase("complete") ||
         data.phase.equalsIgnoreCase("completed") ||
         data.status.equalsIgnoreCase("finish") ||
         data.status.equalsIgnoreCase("finished") ||
         data.status.equalsIgnoreCase("complete") ||
         data.status.equalsIgnoreCase("completed");
}

bool isErrorState() {
  return data.phase.equalsIgnoreCase("error") ||
         data.phase.equalsIgnoreCase("failed") ||
         data.phase.equalsIgnoreCase("fault") ||
         data.status.equalsIgnoreCase("error") ||
         data.status.equalsIgnoreCase("failed") ||
         data.status.equalsIgnoreCase("fault");
}

bool isUnknownState() {
  return data.phase.equalsIgnoreCase("unknown") ||
         data.status.equalsIgnoreCase("unknown");
}

bool isPrinting();

bool isPreparingState() {
  if (isPrinting()) return false;

  return data.phase.equalsIgnoreCase("preheating") ||
         data.phase.equalsIgnoreCase("checking") ||
         data.phase.equalsIgnoreCase("downloading") ||
         data.phase.equalsIgnoreCase("preparing") ||
         data.phase.equalsIgnoreCase("moving") ||
         data.phase.equalsIgnoreCase("busy") ||
         data.status.equalsIgnoreCase("preheating") ||
         data.status.equalsIgnoreCase("checking") ||
         data.status.equalsIgnoreCase("downloading") ||
         data.status.equalsIgnoreCase("preparing") ||
         data.status.equalsIgnoreCase("moving") ||
         data.status.equalsIgnoreCase("busy");
}

bool isIdleOrOffline() {
  return data.phase.equalsIgnoreCase("idle") ||
         data.phase.equalsIgnoreCase("available") ||
         data.phase.equalsIgnoreCase("operational") ||
         data.phase.equalsIgnoreCase("free") ||
         isFinishedState() ||
         data.status.equalsIgnoreCase("idle") ||
         data.status.equalsIgnoreCase("available") ||
         data.status.equalsIgnoreCase("operational") ||
         data.status.equalsIgnoreCase("free") ||
         isOfflineState();
}

bool isFinishRaw() {
  return isFinishedState();
}

bool isPrinting() {
  if (statusPaused() || isErrorState() || isFinishedState()) return false;

  bool explicitPrinting = data.phase.equalsIgnoreCase("printing") ||
                          data.status.equalsIgnoreCase("printing");
  bool activeBusyPhase = data.phase.equalsIgnoreCase("busy") &&
                         isfinite(data.progress) && data.progress > 0 &&
                         isfinite(data.filamentUsedMm) && data.filamentUsedMm > 0;

  return explicitPrinting || activeBusyPhase;
}

float realProgress() {
  if (isnan(data.progress)) return 0;

  float progress = data.progress;

  if (progress < 0) progress = 0;
  if (progress > 100) progress = 100;

  return progress;
}

/**********************************************************
 * DATE / TIME TEXT HELPERS
 **********************************************************/
String currentTimeText() {
  time_t now = time(nullptr);

  if (now < 100000) return "--:--";

  struct tm* t = localtime(&now);

  char buffer[16];
  snprintf(buffer, sizeof(buffer), "%02d:%02d", t->tm_hour, t->tm_min);
  return String(buffer);
}

String currentDateText() {
  time_t now = time(nullptr);

  if (now < 100000) return "";

  struct tm* t = localtime(&now);

  char buffer[20];
  snprintf(buffer, sizeof(buffer), "%02d.%02d.%04d", t->tm_mday, t->tm_mon + 1, t->tm_year + 1900);
  return String(buffer);
}

long daysFromCivil(int year, unsigned month, unsigned day) {
  year -= month <= 2;
  const int era = (year >= 0 ? year : year - 399) / 400;
  const unsigned yoe = (unsigned)(year - era * 400);
  const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097L + (long)doe - 719468L;
}

bool isDigitAt(const String &value, int index) {
  return index >= 0 &&
         index < (int)value.length() &&
         value[index] >= '0' &&
         value[index] <= '9';
}

int twoDigitsAt(const String &value, int index) {
  if (!isDigitAt(value, index) || !isDigitAt(value, index + 1)) return -1;
  return (value[index] - '0') * 10 + (value[index + 1] - '0');
}

int fourDigitsAt(const String &value, int index) {
  if (!isDigitAt(value, index) ||
      !isDigitAt(value, index + 1) ||
      !isDigitAt(value, index + 2) ||
      !isDigitAt(value, index + 3)) {
    return -1;
  }

  return (value[index] - '0') * 1000 +
         (value[index + 1] - '0') * 100 +
         (value[index + 2] - '0') * 10 +
         (value[index + 3] - '0');
}

String finishTimeText() {
  String value = normalizePrinterState(data.finishTime);

  if (value.isEmpty() || value.equalsIgnoreCase("unknown") || value.equalsIgnoreCase("unavailable")) return "";

  if (value.length() == 5 &&
      isDigitAt(value, 0) &&
      isDigitAt(value, 1) &&
      value[2] == ':' &&
      isDigitAt(value, 3) &&
      isDigitAt(value, 4)) {
    return value;
  }

  if (value.length() >= 19 && value[4] == '-' && value[7] == '-' && value[10] == 'T') {
    int year = fourDigitsAt(value, 0);
    int month = twoDigitsAt(value, 5);
    int day = twoDigitsAt(value, 8);
    int hour = twoDigitsAt(value, 11);
    int minute = twoDigitsAt(value, 14);
    int second = twoDigitsAt(value, 17);

    if (year > 1970 && month >= 1 && month <= 12 && day >= 1 && day <= 31 &&
        hour >= 0 && hour <= 23 && minute >= 0 && minute <= 59 && second >= 0 && second <= 59) {
      int zoneStart = 19;
      while (zoneStart < (int)value.length() && value[zoneStart] != '+' && value[zoneStart] != '-' && value[zoneStart] != 'Z' && value[zoneStart] != 'z') {
        zoneStart++;
      }

      int offsetSeconds = 0;
      if (zoneStart < (int)value.length() && (value[zoneStart] == '+' || value[zoneStart] == '-')) {
        int offsetHours = twoDigitsAt(value, zoneStart + 1);
        int offsetMinutes = twoDigitsAt(value, zoneStart + 4);

        if (offsetHours >= 0 && offsetMinutes >= 0) {
          offsetSeconds = offsetHours * 3600 + offsetMinutes * 60;
          if (value[zoneStart] == '-') offsetSeconds = -offsetSeconds;
        }
      }

      long days = daysFromCivil(year, (unsigned)month, (unsigned)day);
      time_t utc = (time_t)((long long)days * 86400LL + hour * 3600L + minute * 60L + second - offsetSeconds);
      struct tm* local = localtime(&utc);
      if (local == nullptr) return "";

      char buffer[16];
      snprintf(buffer, sizeof(buffer), "%02d:%02d", local->tm_hour, local->tm_min);
      return String(buffer);
    }
  }

  return value;
}

String filamentText() {
  if (data.filament.equalsIgnoreCase("empty") ||
      data.filament.isEmpty() ||
      data.filament.equalsIgnoreCase("unknown") ||
      data.filament.equalsIgnoreCase("unavailable") ||
      data.filament.equalsIgnoreCase("none")) {
    return "No filament";
  }

  float slot = stateToFloat(data.filament);
  if (isfinite(slot) && slot >= 1 && slot <= 4 && floorf(slot) == slot) {
    return "ACE slot " + String((int)slot);
  }

  return data.filament;
}

/**********************************************************
 * PREPARING PHASE TRANSLATIONS
 *
 * Internal printer phases translated into readable display text
 * pro displej.
 **********************************************************/
String preparingText() {
  if (isPrinting()) return "";
  if (isIdleOrOffline()) return "";
  if (isErrorState()) return "Printer\nError";
  if (isUnknownState()) return "State\nUnknown";
  if (data.phase.isEmpty() && data.status.isEmpty()) return "Waiting\nfor status";

  if (data.phase.equalsIgnoreCase("preheating") || data.status.equalsIgnoreCase("preheating")) return "Preheating";
  if (data.phase.equalsIgnoreCase("checking") || data.status.equalsIgnoreCase("checking")) return "Checking";
  if (data.phase.equalsIgnoreCase("downloading") || data.status.equalsIgnoreCase("downloading")) return "Starting\nPrint";
  if (data.phase.equalsIgnoreCase("moving") || data.status.equalsIgnoreCase("moving")) return "Moving";

  if (objectDetectionPhase()) {
    if (statusPaused()) return "Object\nDetected";
    return "Object\nDetection";
  }

  String phase = data.phase;

  if (phase == "preparing_hotend") return "Preparing\nHotend";
  if (phase == "heating_hotend") return "Heating\nHotend";
  if (phase == "heated_temperature") return "Heated\nTemp";
  if (phase == "heatbed_preheating") return "Bed\nPreheating";
  if (phase == "heating_chamber") return "Heating\nChamber";
  if (phase == "waiting_chamber_temperature_equalize") return "Chamber\nTemp\nEqualize";
  if (phase == "preparing_ams") return "Preparing\nAMS";
  if (phase == "changing_filament") return "Changing\nFilament";
  if (phase == "filament_loading") return "Filament\nLoading";
  if (phase == "filament_unloading") return "Filament\nUnloading";
  if (phase == "check_material") return "Check\nMaterial";
  if (phase == "check_material_position") return "Check\nMaterial\nPosition";
  if (phase == "identifying_build_plate_type") return "Scanning\nBuildplate\nType";
  if (phase == "check_platform") return "Check\nPlatform";
  if (phase == "check_plaform") return "Check\nPlatform";
  if (phase == "check_absolute_accuracy_before_calibration") return "Check\nAccuracy";
  if (phase == "check_absolute_accuracy_after_calibration") return "Check\nAccuracy";
  if (phase == "absolute_accuracy_calibration") return "Accuracy\nCalibration";
  if (phase == "calibrate_nozzle_offset") return "Nozzle\nOffset\nCalibration";
  if (phase == "calibrating_extrusion_flow") return "Flow\nCalibration";
  if (phase == "calibrating_extrusion") return "Extrusion\nCalibration";
  if (phase == "calibrating_live_view_camera") return "Live View\nCamera\nCalibration";
  if (phase == "calibrating_camera_offset") return "Camera\nOffset\nCalibration";
  if (phase == "laser_calibration") return "Laser\nCalibration";
  if (phase == "calibrating_micro_lidar") return "MicroLidar\nCalibration";
  if (phase == "calibrating_blade_holder_position") return "Blade\nHolder\nCalibration";
  if (phase == "calibrating_cutter_model_offset") return "Cutter\nModel\nCalibration";
  if (phase == "calibrating_detection_nozzle_clumping") return "Nozzle\nCheck";
  if (phase == "cleaning_nozzle_tip") return "Cleaning\nNozzle\nTip";
  if (phase == "cooling_nozzle") return "Cooling\nNozzle";
  if (phase == "purifying_chamber_air") return "Purifying\nChamber\nAir";
  if (phase == "homing_toolhead") return "Homing\nToolhead";
  if (phase == "moving_toolhead_to_center_of_heatbed") return "Toolhead\nPositioning";
  if (phase == "moving_toolhead_above_purge_chute") return "Toolhead\nPositioning";
  if (phase == "bed_level_phase_1") return "Automatic\nBed\nLeveling";
  if (phase == "bed_level_phase_2") return "Automatic\nBed\nLeveling";
  if (phase == "bed_level_high_temperature") return "Bed Level\nHigh\nTemp";
  if (phase == "calibrating_motor_noise") return "Motor\nNoise\nCalibration";
  if (phase == "active_arc_fitting") return "Active\nArc\nFitting";
  if (phase == "measuring_surface") return "Measuring\nSurface";
  if (phase == "measuring_rotary_attachment") return "Measuring\nRotary\nAttachment";
  if (phase == "build_plate_alignment_detection") return "Plate\nAlignment\nDetection";
  if (phase == "inspecting_first_layer") return "First\nLayer\nInspect";
  if (phase == "scanning_bed_surface") return "Bed\nSurface\nScanning";
  if (phase == "check_quick_release") return "Check\nQuick\nRelease";
  if (phase == "pre_extrusion_before_printing") return "Pre\nExtrusion";
  if (phase == "heated_bedcooling") return "Bed\nCooling";
  if (phase == "check_birdeye_camera_position") return "Check\nBirdEye\nCamera";
  if (phase == "homing_blade_holder") return "Blade\nHolder\nHoming";
  if (phase == "auto_bed_leveling") return "Automatic\nBed\nLeveling";
  if (phase == "check_door_and_cover") return "Check\nDoor";
  if (phase == "hotend_type_detection") return "Hotend\nType\nDetection";
  if (phase == "waiting_for_heatbed_temperature") return "Waiting\nfor\nBed Temp";
  if (phase == "print_calibration_lines") return "Print\nCalibration\nLine";
  if (phase == "hotend_pick_place_test") return "Hotend\nTest";
  if (phase == "motor_noise_showoff") return "Motor\nNoise\nShowoff";
  if (phase == "paused_skipped_step") return "Paused\nSkipped\nStep";
  if (phase == "checking_extruder_temperature") return "Extruder\nTemp\nCheck";
  if (phase == "paused_nozzle_filament_covered_detected") return "Nozzle\nError";
  if (phase == "calibrate_birdeye_camera") return "Calibration\nBirdEye\nCamera";
  if (phase == "paused_low_fan_speed_heat_break") return "Fan\nError";
  if (phase == "cooling_chamber") return "Cooling\nChamber";
  if (phase == "sweeping_xy_mech_mode") return "XY\nVibration\nSweeping";
  if (phase == "thermal_preconditioning") return "Thermal\nPrecondition.";

  return "Preparing";
}

/**********************************************************
 * SERVICE STATUS HELPERS
 **********************************************************/
bool haConfigured() {
  return !cfg.haUrl.isEmpty() && !cfg.haToken.isEmpty();
}

bool hasPrinterData() {
  return data.phase.length() > 0 ||
         data.status.length() > 0 ||
         !isnan(data.progress);
}

String portalAccessText() {
  String text = apSsid;
  text += " WiFi\nPASS: ";
  text += apPass;
  text += "\nIP: ";
  text += WiFi.softAPIP().toString();
  return text;
}

String serviceStatusTitle() {
  if (otaActive) return "OTA Update";
  if (portalMode) return "Connect to";
  if (WiFi.status() != WL_CONNECTED) return "WiFi Lost";
  if (!haConfigured()) return "Setup HA";
  if (haAuthInvalid) return "HA Auth";
  if (!hasPrinterData() && wsConnectFailed) return "WS Reconnect";
  return "";
}

String serviceStatusDetail() {
  if (otaActive) return String(otaProgress) + "%";
  if (portalMode) return portalAccessText();
  if (WiFi.status() != WL_CONNECTED) return "Reconnecting";
  if (!haConfigured()) return "Open config";
  if (haAuthInvalid) return "Check token";
  if (!hasPrinterData() && wsConnectFailed) return "Retrying";
  return "";
}

bool serviceStatusActive() {
  return serviceStatusTitle().length() > 0;
}

/**********************************************************
 * STATUS TEXT
 **********************************************************/
String statusText() {
  String serviceTitle = serviceStatusTitle();
  if (portalMode) return "Setup";
  if (serviceTitle.length() > 0) return otaActive ? "OTA Update" : "Service";

  if (finishDisplayActive()) return "Finish";
  if (isOfflineState()) return "Offline";
  if (isErrorState()) return "Error";
  if (statusPaused() && !objectDetection()) return "Paused";
  // A live print status takes precedence over generic busy/preparing phases.
  if (isPrinting()) return "Printing";
  if (isIdleOrOffline()) return "Ready";
  if (isUnknownState()) return "Unknown";
  if (data.phase.isEmpty() && data.status.isEmpty()) return "Waiting";
  if (isPreparingState()) return "Preparing";
  return "Preparing";
}

/**********************************************************
 * FINISH LOGIC
 *
 * Po dokončení zobrazí krátce obrazovku Finish.
 **********************************************************/
void updateFinishLogic() {
  if (!firstHaReadDone) return;

  bool printingNow = isPrinting();
  bool finishNow = isFinishRaw();

  if (printingNow) {
    printWasActive = true;
  }

  if (finishNow && printWasActive && !finishSeen) {
    finishDisplayUntilMs = millis() + 30000UL;
    finishSeen = true;
    printWasActive = false;
  }

  if (!finishNow) {
    finishSeen = false;
  }

  if (finishDisplayUntilMs > 0 && !finishDisplayActive()) {
    finishDisplayUntilMs = 0;
  }

}

/**********************************************************
 * DISPLAY LAYOUTS
 *
 * Samostatné pozice pro každou obrazovku.
 * Díky tomu lze ladit Ready / Printing / Preparing
 * bez rozbití ostatních obrazovek.
 **********************************************************/
void layoutClockScreen() {
  lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 50);
  lv_obj_align(center_label, LV_ALIGN_TOP_MID, 0, 82);
  lv_obj_align(bottom_label, LV_ALIGN_TOP_MID, 0, 145);
}

void layoutPrintingScreen() {
  lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 46);
  lv_obj_align(center_label, LV_ALIGN_TOP_MID, 0, 78);
  lv_obj_align(bottom_label, LV_ALIGN_TOP_MID, 0, 140);
  lv_obj_align(temp_row, LV_ALIGN_TOP_MID, 0, 164);
  lv_obj_align(detail_label, LV_ALIGN_TOP_MID, 0, 194);
}

void layoutPreparingScreen() {
  lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 46);
  lv_obj_align(preparing_label, LV_ALIGN_TOP_MID, 0, 82);
}

void layoutFinishScreen() {
  lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 50);
  lv_obj_align(center_label, LV_ALIGN_TOP_MID, 0, 82);
}

void layoutServiceScreen() {
  lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 46);
  lv_obj_align(preparing_label, LV_ALIGN_TOP_MID, 0, 86);
  lv_obj_align(bottom_label, LV_ALIGN_TOP_MID, 0, 156);
}

void layoutSetupScreen() {
  lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 42);
  lv_obj_align(preparing_label, LV_ALIGN_TOP_MID, 0, 78);
  lv_obj_align(bottom_label, LV_ALIGN_TOP_MID, 0, 128);
}

void setTempRowVisible(bool visible) {
  if (temp_row == nullptr) return;

  if (visible) {
    lv_obj_clear_flag(temp_row, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(temp_row, LV_OBJ_FLAG_HIDDEN);
  }
}

int animatedArcValue(int target, bool smooth) {
  if (!smooth) {
    displayedArcValue = target;
    arcSmoothWasActive = false;
    return target;
  }

  if (!arcSmoothWasActive) {
    displayedArcValue = target;
    arcSmoothWasActive = true;
    return target;
  }

  float diff = target - displayedArcValue;

  float diffAbs = diff < 0 ? -diff : diff;

  if (diffAbs < 0.35) {
    displayedArcValue = target;
  } else {
    float step = diff * 0.28;

    if (step > 0 && step < 0.6) step = 0.6;
    if (step < 0 && step > -0.6) step = -0.6;

    displayedArcValue += step;
  }

  if (displayedArcValue < 0) displayedArcValue = 0;
  if (displayedArcValue > 100) displayedArcValue = 100;

  return (int)round(displayedArcValue);
}

void serviceDisplayDuringSetup(uint16_t waitMs) {
  uint32_t now = millis();
  lv_tick_inc(now - lastTick);
  lastTick = now;
  lv_timer_handler();
  delay(waitMs);
}

void showBootMessage(String title, String detail) {
  if (status_label == nullptr) return;

  layoutServiceScreen();

  displayedArcValue = 0;
  arcSmoothWasActive = false;
  lv_arc_set_value(progress_arc, 0);
  lv_obj_set_style_arc_color(progress_arc, lv_color_hex(0x0072CE), LV_PART_INDICATOR);

  lv_label_set_text(status_label, title.c_str());
  lv_label_set_text(center_label, "");
  lv_label_set_text(preparing_label, detail.c_str());
  lv_label_set_text(bottom_label, "");
  lv_label_set_text(temps_label, "");
  lv_label_set_text(detail_label, "");
  setTempRowVisible(false);

  lv_obj_add_flag(center_label, LV_OBJ_FLAG_HIDDEN);
  lv_obj_clear_flag(preparing_label, LV_OBJ_FLAG_HIDDEN);

  serviceDisplayDuringSetup(5);
}

/**********************************************************
 * LVGL UI SETUP
 *
 * Vytvoření všech prvků na displeji.
 **********************************************************/
void setupLvglUi() {
  lv_obj_t *screen = lv_screen_active();

  lv_obj_set_style_bg_color(screen, lv_color_hex(0x000000), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);

  progress_arc = lv_arc_create(screen);
  lv_obj_set_size(progress_arc, 210, 210);
  lv_obj_align(progress_arc, LV_ALIGN_CENTER, 0, 0);

  lv_arc_set_range(progress_arc, 0, 100);
  lv_arc_set_value(progress_arc, 0);
  lv_arc_set_bg_angles(progress_arc, 135, 45);
  lv_obj_remove_style(progress_arc, NULL, LV_PART_KNOB);

  lv_obj_set_style_arc_width(progress_arc, 12, LV_PART_MAIN);
  lv_obj_set_style_arc_width(progress_arc, 12, LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(progress_arc, lv_color_hex(0x303030), LV_PART_MAIN);
  lv_obj_set_style_arc_color(progress_arc, lv_color_hex(0x0072CE), LV_PART_INDICATOR);

  status_label = lv_label_create(screen);
  lv_label_set_text(status_label, "Starting");
  lv_obj_set_width(status_label, 220);
  lv_obj_set_style_text_align(status_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_obj_set_style_text_color(status_label, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
  lv_obj_set_style_text_font(status_label, &lv_font_montserrat_16, LV_PART_MAIN);
  lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 50);

  center_label = lv_label_create(screen);
  lv_label_set_text(center_label, "--:--");
  lv_obj_set_width(center_label, 240);
  lv_obj_set_style_text_align(center_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_obj_set_style_text_color(center_label, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
  lv_obj_set_style_text_font(center_label, &lv_font_montserrat_48, LV_PART_MAIN);
  lv_obj_align(center_label, LV_ALIGN_TOP_MID, 0, 82);

  preparing_label = lv_label_create(screen);
  lv_label_set_text(preparing_label, "");
  lv_obj_set_width(preparing_label, 220);
  lv_obj_set_style_text_align(preparing_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_obj_set_style_text_color(preparing_label, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
  lv_obj_set_style_text_font(preparing_label, &lv_font_montserrat_28, LV_PART_MAIN);
  lv_obj_align(preparing_label, LV_ALIGN_TOP_MID, 0, 82);

  bottom_label = lv_label_create(screen);
  lv_label_set_text(bottom_label, "");
  lv_obj_set_width(bottom_label, 210);
  lv_obj_set_style_text_align(bottom_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_obj_set_style_text_color(bottom_label, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
  lv_obj_set_style_text_font(bottom_label, &lv_font_montserrat_16, LV_PART_MAIN);
  lv_obj_set_style_text_line_space(bottom_label, 2, LV_PART_MAIN);
  lv_obj_align(bottom_label, LV_ALIGN_TOP_MID, 0, 140);

  temps_label = lv_label_create(screen);
  lv_label_set_text(temps_label, "");
  lv_obj_set_width(temps_label, 220);
  lv_obj_set_style_text_align(temps_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_obj_set_style_text_color(temps_label, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
  lv_obj_set_style_text_font(temps_label, &lv_font_montserrat_20, LV_PART_MAIN);
  lv_obj_align(temps_label, LV_ALIGN_TOP_MID, 0, 164);
  lv_obj_add_flag(temps_label, LV_OBJ_FLAG_HIDDEN);

  temp_row = lv_obj_create(screen);
  lv_obj_remove_style_all(temp_row);
  lv_obj_set_size(temp_row, 160, 24);
  lv_obj_align(temp_row, LV_ALIGN_TOP_MID, 0, 164);
  lv_obj_add_flag(temp_row, LV_OBJ_FLAG_HIDDEN);

  nozzle_icon = lv_line_create(temp_row);
  lv_line_set_points(nozzle_icon, nozzleIconPoints, sizeof(nozzleIconPoints) / sizeof(nozzleIconPoints[0]));
  lv_obj_set_size(nozzle_icon, 16, 16);
  lv_obj_set_pos(nozzle_icon, 13, 4);
  lv_obj_set_style_line_width(nozzle_icon, 2, LV_PART_MAIN);
  lv_obj_set_style_line_color(nozzle_icon, lv_color_hex(0x00A3E0), LV_PART_MAIN);
  lv_obj_set_style_line_rounded(nozzle_icon, true, LV_PART_MAIN);

  nozzle_temp_label = lv_label_create(temp_row);
  lv_label_set_text(nozzle_temp_label, "--°");
  lv_obj_set_width(nozzle_temp_label, 48);
  lv_obj_set_pos(nozzle_temp_label, 33, 0);
  lv_obj_set_style_text_align(nozzle_temp_label, LV_TEXT_ALIGN_LEFT, LV_PART_MAIN);
  lv_obj_set_style_text_color(nozzle_temp_label, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
  lv_obj_set_style_text_font(nozzle_temp_label, &lv_font_montserrat_20, LV_PART_MAIN);

  bed_icon = lv_line_create(temp_row);
  lv_line_set_points(bed_icon, bedIconPoints, sizeof(bedIconPoints) / sizeof(bedIconPoints[0]));
  lv_obj_set_size(bed_icon, 18, 14);
  lv_obj_set_pos(bed_icon, 86, 5);
  lv_obj_set_style_line_width(bed_icon, 2, LV_PART_MAIN);
  lv_obj_set_style_line_color(bed_icon, lv_color_hex(0x00A3E0), LV_PART_MAIN);
  lv_obj_set_style_line_rounded(bed_icon, true, LV_PART_MAIN);

  bed_temp_label = lv_label_create(temp_row);
  lv_label_set_text(bed_temp_label, "--°");
  lv_obj_set_width(bed_temp_label, 48);
  lv_obj_set_pos(bed_temp_label, 108, 0);
  lv_obj_set_style_text_align(bed_temp_label, LV_TEXT_ALIGN_LEFT, LV_PART_MAIN);
  lv_obj_set_style_text_color(bed_temp_label, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
  lv_obj_set_style_text_font(bed_temp_label, &lv_font_montserrat_20, LV_PART_MAIN);

  detail_label = lv_label_create(screen);
  lv_label_set_text(detail_label, "");
  lv_obj_set_width(detail_label, 220);
  lv_obj_set_style_text_align(detail_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_obj_set_style_text_color(detail_label, lv_color_hex(0x00A3E0), LV_PART_MAIN);
  lv_obj_set_style_text_font(detail_label, &lv_font_montserrat_20, LV_PART_MAIN);
  lv_obj_align(detail_label, LV_ALIGN_TOP_MID, 0, 194);
}

/**********************************************************
 * DISPLAY UPDATE
 *
 * Přepočítá aktuální obrazovku podle dat tiskárny.
 *
 * ARC barvy:
 * - zelená  = Ready / Printing
 * - modrá   = Preparing
 * - oranžová = Paused
 * - červená = Object detection / error
 * - šedá    = Offline
 **********************************************************/
void updateUi() {
  updateFinishLogic();

  uint32_t nowSec = currentSeconds();
  bool finishActive = finishDisplayActive();
  bool printingActive = isPrinting();
  bool serviceActive = serviceStatusActive();
  String serviceTitle = serviceStatusTitle();

  int arcValue = 0;
  bool smoothArc = false;
  lv_color_t arcColor = lv_color_hex(0x0072CE);

  if (serviceActive) {
    if (otaActive) {
      arcValue = otaProgress;
      arcColor = lv_color_hex(0x00A3E0);
    } else if (serviceTitle == "WS Reconnect") {
      int s = nowSec % 20;
      arcValue = s <= 10 ? s * 10 : (20 - s) * 10;
      arcColor = lv_color_hex(0x0072CE);
    } else {
      arcValue = 100;
      arcColor = (nowSec % 2 == 0) ? lv_color_hex(0xF5272A) : lv_color_hex(0x303030);
    }

  } else if (finishActive) {
    arcValue = 100;
    arcColor = (nowSec % 2 == 0) ? lv_color_hex(0x00A3E0) : lv_color_hex(0x303030);

  } else if (isErrorState()) {
    arcValue = 100;
    arcColor = (nowSec % 2 == 0) ? lv_color_hex(0xF5272A) : lv_color_hex(0x303030);

  } else if (objectDetection()) {
    arcValue = 100;
    arcColor = (nowSec % 2 == 0) ? lv_color_hex(0xF5272A) : lv_color_hex(0x303030);

  } else if (statusPaused()) {
    arcValue = (int)realProgress();
    smoothArc = true;
    arcColor = (nowSec % 2 == 0) ? lv_color_hex(0xFF9500) : lv_color_hex(0x303030);

  } else if (printingActive) {
    arcValue = (int)realProgress();
    smoothArc = true;
    arcColor = lv_color_hex(0x00A3E0);

  } else if (isOfflineState()) {
    arcValue = ((nowSec % 60) * 100) / 59;
    arcColor = lv_color_hex(0x8E8E93);

  } else if (isIdleOrOffline()) {
    arcValue = ((nowSec % 60) * 100) / 59;
    arcColor = lv_color_hex(0x00A3E0);

  } else {
    int s = nowSec % 20;
    arcValue = s <= 10 ? s * 10 : (20 - s) * 10;
    arcColor = lv_color_hex(0x0072CE);
  }

  lv_arc_set_value(progress_arc, animatedArcValue(arcValue, smoothArc));
  lv_obj_set_style_arc_color(progress_arc, arcColor, LV_PART_INDICATOR);

  lv_label_set_text(status_label, statusText().c_str());
  setTempRowVisible(false);

  if (serviceActive) {
    if (portalMode) {
      layoutSetupScreen();
    } else {
      layoutServiceScreen();
    }

    lv_label_set_text(center_label, "");
    lv_label_set_text(preparing_label, serviceTitle.c_str());
    lv_label_set_text(bottom_label, serviceStatusDetail().c_str());
    lv_label_set_text(temps_label, "");
    lv_label_set_text(detail_label, "");

    lv_obj_add_flag(center_label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(preparing_label, LV_OBJ_FLAG_HIDDEN);

  } else if (finishActive) {
    layoutFinishScreen();

    lv_label_set_text(center_label, "100%");
    lv_label_set_text(preparing_label, "");
    lv_label_set_text(bottom_label, "");
    lv_label_set_text(temps_label, "");
    lv_label_set_text(detail_label, "");

    lv_obj_clear_flag(center_label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(preparing_label, LV_OBJ_FLAG_HIDDEN);

  } else if (printingActive) {
    layoutPrintingScreen();

    String p = String((int)round(realProgress())) + "%";
    lv_label_set_text(center_label, p.c_str());

    lv_label_set_text(preparing_label, "");
    lv_label_set_text(bottom_label, filamentText().c_str());

    String nozzle = isnan(data.nozzleTemp) ? "--°" : String((int)round(data.nozzleTemp)) + "°";
    String bed = isnan(data.bedTemp) ? "--°" : String((int)round(data.bedTemp)) + "°";
    lv_label_set_text(nozzle_temp_label, nozzle.c_str());
    lv_label_set_text(bed_temp_label, bed.c_str());
    setTempRowVisible(true);

    int screen = nowSec % 9;

    String finish = finishTimeText();

    if (screen < 3 && finish.length() > 0) {
      lv_label_set_text(detail_label, finish.c_str());
    } else if (screen < 6 &&
               ((isfinite(data.currentLayer) && data.currentLayer > 0) ||
                (isfinite(data.totalLayers) && data.totalLayers > 0))) {
      String layer = String((int)data.currentLayer) + " / " + String((int)data.totalLayers);
      lv_label_set_text(detail_label, layer.c_str());
    } else if (!isnan(data.filamentUsedMm)) {
      String used = String(data.filamentUsedMm, 0) + " mm";
      lv_label_set_text(detail_label, used.c_str());
    } else {
      lv_label_set_text(detail_label, "");
    }

    lv_obj_clear_flag(center_label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(preparing_label, LV_OBJ_FLAG_HIDDEN);

  } else if (isIdleOrOffline()) {
    layoutClockScreen();

    lv_label_set_text(center_label, currentTimeText().c_str());
    lv_label_set_text(preparing_label, "");
    lv_label_set_text(bottom_label, currentDateText().c_str());
    lv_label_set_text(temps_label, "");
    lv_label_set_text(detail_label, "");

    lv_obj_clear_flag(center_label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(preparing_label, LV_OBJ_FLAG_HIDDEN);

  } else {
    layoutPreparingScreen();

    lv_label_set_text(center_label, "");
    lv_label_set_text(preparing_label, preparingText().c_str());
    lv_label_set_text(bottom_label, "");
    lv_label_set_text(temps_label, "");
    lv_label_set_text(detail_label, "");

    lv_obj_add_flag(center_label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(preparing_label, LV_OBJ_FLAG_HIDDEN);
  }
}

/**********************************************************
 * TIME SETUP
 **********************************************************/
void setupTime() {
  normalizeTimeZoneConfig();
  configTzTime(cfg.tzPosix.c_str(), "pool.ntp.org", "time.nist.gov");
}

/**********************************************************
 * OTA UPDATE SETUP
 **********************************************************/
void setupOta() {
  if (portalMode || WiFi.status() != WL_CONNECTED) return;

  ArduinoOTA.setHostname("circle-anycubic-monitor");

  if (!cfg.otaPass.isEmpty()) {
    ArduinoOTA.setPassword(cfg.otaPass.c_str());
  }

  ArduinoOTA.onStart([]() {
    otaActive = true;
    otaProgress = 0;
    uiDirty = true;
    Serial.println("OTA start");
  });

  ArduinoOTA.onEnd([]() {
    otaProgress = 100;
    uiDirty = true;
    Serial.println("OTA end");
  });

  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    if (total > 0) {
      otaProgress = (progress * 100) / total;
      uiDirty = true;
    }
  });

  ArduinoOTA.onError([](ota_error_t error) {
    otaActive = false;
    uiDirty = true;

    Serial.print("OTA error: ");
    Serial.println((int)error);
  });

  ArduinoOTA.begin();
  otaReady = true;

  Serial.println("OTA ready");
}

/**********************************************************
 * DISPLAY SETUP
 **********************************************************/
void setupDisplay() {
  spi.begin(TFT_SCLK, -1, TFT_MOSI, TFT_CS);

  tft.begin();
  tft.setRotation(0);
  tft.fillScreen(GC9A01A_BLACK);

  lv_init();

  disp = lv_display_create(240, 240);
  lv_display_set_flush_cb(disp, flush_cb);
  lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
  lv_display_set_buffers(
    disp,
    draw_buf,
    NULL,
    sizeof(draw_buf),
    LV_DISPLAY_RENDER_MODE_PARTIAL
  );

  setupLvglUi();

  lastTick = millis();
  serviceDisplayDuringSetup(5);
}

/**********************************************************
 * SETUP
 **********************************************************/
void setup() {
  Serial.begin(115200);
  delay(800);
  WiFi.onEvent(handleWiFiEvent);

  setupDisplay();
  showBootMessage("Starting", "Loading config");
  loadConfig();

  bool wifiOk = connectWifi();

  if (!wifiOk) {
    startPortal();
    updateUi();
    serviceDisplayDuringSetup(5);
  }

  if (wifiOk) {
    showBootMessage("Time", "Syncing clock");
    setupTime();
    showBootMessage("OTA", "Starting");
    setupOta();

    if (haConfigured()) {
      showBootMessage("HA", "Reading data");
      readInitialStates();
      showBootMessage("HA", "WebSocket");
      connectWebSocket();
    } else {
      showBootMessage("Setup HA", "Open config");
    }
  }

  updateUi();
  serviceDisplayDuringSetup(5);
  // Ignore station connect/disconnect events collected during startup; the
  // setup path has already completed its initial WiFi/WebSocket connection.
  wifiDisconnectedEvent = false;
  wifiGotIpEvent = false;
}

/**********************************************************
 * MAIN LOOP
 *
 * Důležité:
 * wsClient.poll() se volá vždy, pokud je WiFi připojená.
 * Tím se WebSocket nepřestane obsluhovat.
 *
 * WiFi e WebSocket si riprovano separatamente con intervalli limitati.
 * La riconnessione WebSocket non blocca il loop con una raffica di REST.
 **********************************************************/
void loop() {
  uint32_t now = millis();
  lv_tick_inc(now - lastTick);
  lastTick = now;

  server.handleClient();
  if (portalMode) {
    dnsServer.processNextRequest();
  }

  if (wifiDisconnectedEvent) {
    wifiDisconnectedEvent = false;
    if (WiFi.status() != WL_CONNECTED) {
      wsAuthenticated = false;
      wsSubscribed = false;
      wsConnectFailed = true;
      wsNeedsReconnect = true;
      uiDirty = true;
    }
  }

  if (wifiGotIpEvent) {
    wifiGotIpEvent = false;
    lastWifiReconnectAttempt = 0;
    lastWsReconnectAttempt = 0;
    wsNeedsReconnect = true;
    uiDirty = true;
  }

  if (WiFi.status() != WL_CONNECTED) {
    if (!portalMode && !cfg.wifiSsid.isEmpty()) {
      wsAuthenticated = false;
      wsSubscribed = false;
      wsConnectFailed = true;
      wsNeedsReconnect = true;

      if (millis() - lastWifiReconnectAttempt >= wifiReconnectInterval) {
        lastWifiReconnectAttempt = millis();
        Serial.println("WiFi disconnected; scheduling reconnect");
        WiFi.reconnect();
      }
    }
  } else {
    lastWifiReconnectAttempt = 0;

    if (otaReady) {
      ArduinoOTA.handle();
    }

    // Keep TinyWebsockets polling on every fast loop pass. In particular,
    // GotPing is only dispatched by poll(), where onWsEvent sends the PONG.
    wsClient.poll();

    if (otaActive) {
      if (uiDirty || millis() - lastUiUpdate > uiUpdateInterval) {
        uiDirty = false;
        lastUiUpdate = millis();
        updateUi();
      }

      lv_timer_handler();
      delay(5);
      return;
    }

    if (wsClient.available() && !wsSubscribed && wsConnectionStartedMs > 0 &&
        millis() - wsConnectionStartedMs >= wsAuthTimeout) {
      Serial.println("WS auth/subscription handshake timeout; closing socket");
      wsNeedsReconnect = true;
      wsConnectFailed = true;
      recordWsFailure("HA auth/subscription timeout");
      wsClient.close();
      uiDirty = true;
    }

    if (wsAuthenticated && wsSubscribed && lastWsHaPongMs > 0 &&
        millis() - lastWsHaPongMs >= wsRxTimeout) {
      Serial.println("HA WS pong watchdog expired; closing stale connection");
      wsRefreshPending = true;
      wsAuthenticated = false;
      wsSubscribed = false;
      wsNeedsReconnect = true;
      wsConnectFailed = true;
      recordWsFailure("HA application PONG timeout");
      wsClient.close();
      uiDirty = true;
    }

    if (wsAuthenticated && wsSubscribed &&
        millis() - lastWsPingMs >= wsPingInterval) {
      lastWsPingMs = millis();
      wsHeartbeatId = wsNextId++;
      String ping = "{\"id\":";
      ping += String(wsHeartbeatId);
      ping += ",\"type\":\"ping\"}";
      if (!wsClient.available() || !wsClient.send(ping)) {
        Serial.println("HA WS heartbeat send failed");
        wsNeedsReconnect = true;
        recordWsFailure("HA heartbeat send failure");
      }
    }

    if ((wsNeedsReconnect || !wsClient.available()) &&
        millis() - lastWsReconnectAttempt >= wsReconnectDelayMs) {
      lastWsReconnectAttempt = millis();

      wsAuthenticated = false;
      wsSubscribed = false;
      connectWebSocket();

      uiDirty = true;
    }

    if (wsRefreshPending && wsAuthenticated && wsSubscribed) {
      wsRefreshPending = false;
      Serial.println("Scheduling HA state refresh after WS watchdog reconnect");
      scheduleRuntimeStateRefresh();
    }

    if (!wsAuthenticated && !wsClient.available() &&
        !cfg.haUrl.isEmpty() && !cfg.haToken.isEmpty() &&
        !runtimeStateRefreshActive &&
        millis() - lastWsRestFallbackMs >= wsRestFallbackInterval) {
      lastWsRestFallbackMs = millis();
      Serial.println("WS unauthenticated; scheduling periodic REST fallback refresh");
      scheduleRuntimeStateRefresh();
    }

    if (runtimeStateRefreshActive &&
        millis() - lastRuntimeRestRequestMs >= runtimeRestRequestInterval) {
      if (runtimeStateRefreshIndex >= 10) {
        runtimeStateRefreshActive = false;
        Serial.println("Runtime HA REST refresh complete");
      } else {
        String entityId = configuredEntityAt(runtimeStateRefreshIndex++);
        lastRuntimeRestRequestMs = millis();
        readOneInitialState(entityId);
      }
    }
  }

  if (uiDirty || millis() - lastUiUpdate > uiUpdateInterval) {
    uiDirty = false;
    lastUiUpdate = millis();
    updateUi();
  }

  lv_timer_handler();
  delay(5);
}
