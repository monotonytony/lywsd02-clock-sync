/*
 * LYWSD02 clock sync gateway - M5StickC Plus
 *
 * Syncs Xiaomi LYWSD02 clocks over BLE (NimBLE central) using the
 * protocol documented at https://saso5.github.io/LYWSD02-clock-sync/ :
 *   service  ebe0ccb0-7a0a-4b0c-8a1a-6ff2997da3a6
 *   time     ebe0ccb7-7a0a-4b0c-8a1a-6ff2997da3a6  write 5 bytes:
 *            uint32 LE epoch UTC (+1800 s if offset30) + int8 timezone hours
 *   unit     ebe0ccbe-7a0a-4b0c-8a1a-6ff2997da3a6  write 1 byte: 0=C, 1=F
 *
 * Standalone: Wi-Fi + SNTP (Europe/Paris), weekday-aware auto sync times
 * (default 03:00), optional deep sleep between scheduled syncs, button A manual.
 * MQTT (optional): publish status on lywsd02/<zone>/status,
 *                  subscribe sync commands on lywsd02/<zone>/sync.
 * Config: hold button A at boot, or hold button B >=3 s, or first boot ->
 *         captive portal (AP LYWSD02-XXXX, http://192.168.4.1).
 */

#include <M5Unified.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <NimBLEDevice.h>
#include <time.h>
#include <vector>
#include <esp_sleep.h>
#include <Update.h>

// ---------------- constants ----------------
static const char* FW_VERSION = "1.11.3";
static const char* TZ_DEFAULT = "CET-1CEST,M3.5.0,M10.5.0/3";  // Europe/Paris
static const time_t MIN_VALID_EPOCH = 1700000000;

static const char* SVC_UUID  = "ebe0ccb0-7a0a-4b0c-8a1a-6ff2997da3a6";
static const char* TIME_UUID = "ebe0ccb7-7a0a-4b0c-8a1a-6ff2997da3a6";
static const char* UNIT_UUID = "ebe0ccbe-7a0a-4b0c-8a1a-6ff2997da3a6";

#define MAX_CLOCKS 10
#define SCREEN_BRIGHTNESS 80
#define SCREEN_IDLE_MS 15000UL  // ecran eteint apres 15 s sans activite
#define BLE_SCAN_MS 30000UL  // fenetre de scan max ; arret anticipe si l'horloge repond
#define AP_TIMEOUT_MS 5UL * 60UL * 1000UL

// ---------------- config ----------------
struct ClockCfg {
  String label;
  String mac;
  bool offset30 = false;
  int8_t unit = -1;  // -1 keep, 0 C, 1 F
};

struct Config {
  String wifiSsid;
  String wifiPass;
  String zone = "zone";
  String tz = TZ_DEFAULT;  // POSIX TZ (reglable dans le portail)
  String syncTimes = "03:00";  // heures de synchro auto, HH:MM separees par des virgules
  uint8_t syncDays = 0x7F;  // bits tm_wday : 0=dimanche ... 6=samedi
  bool sleepEnabled = false;  // deep sleep entre deux synchros planifiees
  bool autoDiscover = false;  // scan global LYWSD02 + ajout incremental avant chaque synchro complete
  String otaPass;  // mot de passe HTTP OTA optionnel (vide = OTA ouverte sur le LAN)
  String mqttBase = "lywsd02";  // prefixe des topics : <base>/<zone>/sync|status
  String mqttHost;
  uint16_t mqttPort = 1883;
  String mqttUser;
  String mqttPass;
  ClockCfg clocks[MAX_CLOCKS];
  uint8_t clockCount = 0;

  bool mqttEnabled() const { return mqttHost.length() > 0; }
};

struct ClockState {
  bool hasResult = false;
  bool ok = false;
  int rssi = 0;
  time_t lastEpoch = 0;
  String error;
};

static Config cfg;
static ClockState clockStates[MAX_CLOCKS];

static Preferences prefs;
static WebServer webServer(80);
static DNSServer dnsServer;
static WiFiClient wifiClient;
static PubSubClient mqttClient(wifiClient);

static bool bleInited = false;
static bool syncBusy = false;
static bool normalMode = false;
static bool mqttWasConnected = false;
static uint32_t lastMqttAttempt = 0;
static uint16_t pendingSyncMask = 0;
enum SyncSource : uint8_t { SRC_NONE = 0, SRC_BOOT, SRC_DAILY, SRC_MANUAL, SRC_MQTT, SRC_WEB };
static SyncSource pendingSource = SRC_NONE;
static bool screenAwake = true;
static uint32_t lastActivityMs = 0;
static bool bootSynced = false;
static uint32_t lastSchedKey = 0xFFFFFFFF;
static uint32_t lastDrawMs = 0;
static String lastEvent = "Booting";
static String apSsid;
static bool wokeFromTimer = false;
static bool silentWake = false;  // reveil timer : pas d'ecran, pas de jingle
static uint32_t stayAwakeUntilMs = 0;  // apres un reveil bouton / reset : fenetre de 10 min

// ---------------- helpers ----------------
static String normalizeMac(String s) {
  s.trim();
  s.toLowerCase();
  s.replace("-", ":");
  return s;
}

static bool looksLikeMac(const String& s) {
  if (s.length() != 17) return false;
  for (int i = 0; i < 17; i++) {
    char c = s[i];
    if (i % 3 == 2) {
      if (c != ':') return false;
    } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      return false;
    }
  }
  return true;
}

static String slugify(String s) {
  s.trim();
  s.toLowerCase();
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out += c;
    else if (c == ' ' || c == '_' || c == '-' || c == '.') out += '-';
  }
  while (out.length() && out[out.length() - 1] == '-') out.remove(out.length() - 1);
  if (!out.length()) out = "zone";
  return out;
}

static bool validHHMM(const String& s) {
  if (s.length() != 5 || s.charAt(2) != ':') return false;
  for (int i = 0; i < 5; i++) {
    if (i == 2) continue;
    if (!isDigit(s.charAt(i))) return false;
  }
  int h = s.substring(0, 2).toInt();
  int m = s.substring(3, 5).toInt();
  return h >= 0 && h < 24 && m >= 0 && m < 60;
}

static String sanitizeSyncTimes(const String& in) {
  String out;
  int start = 0;
  String s = in;
  while (start < (int)s.length()) {
    int comma = s.indexOf(',', start);
    if (comma < 0) comma = s.length();
    String tok = s.substring(start, comma);
    tok.trim();
    if (validHHMM(tok)) {
      if (out.length()) out += ",";
      out += tok;
    }
    start = comma + 1;
  }
  if (out.length() == 0) out = "03:00";
  return out;
}

static bool matchesSyncTime(int h, int m) {
  char want[6];
  snprintf(want, sizeof(want), "%02d:%02d", h, m);
  String s = cfg.syncTimes;
  int start = 0;
  while (start < (int)s.length()) {
    int comma = s.indexOf(',', start);
    if (comma < 0) comma = s.length();
    String tok = s.substring(start, comma);
    tok.trim();
    if (tok == want) return true;
    start = comma + 1;
  }
  return false;
}

static bool matchesSyncDay(int wday) {
  if (wday < 0 || wday > 6) return false;
  return (cfg.syncDays & (1u << wday)) != 0;
}

// Days since 1970-01-01 for a civil date (Howard Hinnant's algorithm).
// Avoids mktime(), which is unavailable here (IRAM budget after the M5Unified patch).
static int64_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153u * (m + (m > 2 ? -3 : 9)) + 2u) / 5u + d - 1u;
  const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
  return era * 146097LL + (int64_t)doe - 719468LL;
}

// UTC offset (seconds east of UTC) in effect at epoch t, from the POSIX TZ.
static int32_t tzOffsetAt(time_t t) {
  struct tm lt, gt;
  localtime_r(&t, &lt);
  gmtime_r(&t, &gt);
  int64_t ls = daysFromCivil(lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday) * 86400LL +
               lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec;
  int64_t gs = daysFromCivil(gt.tm_year + 1900, gt.tm_mon + 1, gt.tm_mday) * 86400LL +
               gt.tm_hour * 3600 + gt.tm_min * 60 + gt.tm_sec;
  return (int32_t)(ls - gs);
}

// Local wall-clock date (from `date`) at h:m -> epoch, DST handled by re-reading the offset.
static time_t localDateTimeToEpoch(const struct tm& date, int h, int m) {
  int64_t localSecs = daysFromCivil(date.tm_year + 1900, date.tm_mon + 1, date.tm_mday) * 86400LL +
                      h * 3600 + m * 60;
  int32_t off = tzOffsetAt(time(nullptr));
  time_t cand = (time_t)(localSecs - off);
  off = tzOffsetAt(cand);
  return (time_t)(localSecs - off);
}

// Next scheduled sync strictly after now+60 s, over the enabled weekdays.
static bool nextSyncEpoch(time_t now, time_t& out) {
  if (cfg.syncDays == 0) return false;
  struct tm today;
  localtime_r(&now, &today);
  time_t noonToday = localDateTimeToEpoch(today, 12, 0);
  time_t best = 0;
  for (int add = 0; add <= 7; add++) {
    time_t de = (time_t)((int64_t)noonToday + (int64_t)add * 86400LL);
    struct tm d;
    localtime_r(&de, &d);
    if (!matchesSyncDay(d.tm_wday)) continue;
    String s = cfg.syncTimes;
    int start = 0;
    while (start < (int)s.length()) {
      int comma = s.indexOf(',', start);
      if (comma < 0) comma = s.length();
      String tok = s.substring(start, comma);
      tok.trim();
      if (tok.length() == 5 && tok.charAt(2) == ':') {
        int h = tok.substring(0, 2).toInt();
        int mi = tok.substring(3, 5).toInt();
        time_t cand = localDateTimeToEpoch(d, h, mi);
        if (cand >= now + 60 && (best == 0 || cand < best)) best = cand;
      }
      start = comma + 1;
    }
  }
  if (best == 0) return false;
  out = best;
  return true;
}

static uint16_t clocksMaskAll() {
  return cfg.clockCount >= 16 ? 0xFFFF : (uint16_t)((1u << cfg.clockCount) - 1u);
}

static String topicBase() {
  String b = slugify(cfg.mqttBase);
  if (b == "zone" && cfg.mqttBase != "zone") b = "lywsd02";
  return b + "/" + slugify(cfg.zone);
}

static int localTzHours(time_t t) {
  struct tm lt, gt;
  localtime_r(&t, &lt);
  gmtime_r(&t, &gt);
  int diff = lt.tm_hour - gt.tm_hour;
  if (diff > 12) diff -= 24;
  if (diff < -12) diff += 24;
  return diff;
}

static String fmtLocalTime(time_t t, const char* fmt) {
  if (t < MIN_VALID_EPOCH) return String("--");
  struct tm lt;
  localtime_r(&t, &lt);
  char buf[32];
  // Hand-rolled formats: strftime costs ~2.8 KB of IRAM on this firmware.
  if (!strcmp(fmt, "%Y-%m-%d %H:%M:%S")) {
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d", lt.tm_year + 1900, lt.tm_mon + 1,
             lt.tm_mday, lt.tm_hour, lt.tm_min, lt.tm_sec);
  } else if (!strcmp(fmt, "%H:%M:%S")) {
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d", lt.tm_hour, lt.tm_min, lt.tm_sec);
  } else {
    snprintf(buf, sizeof(buf), "%02d:%02d", lt.tm_hour, lt.tm_min);
  }
  return String(buf);
}

static String chipIdSuffix() {
  uint64_t mac = ESP.getEfuseMac();
  char buf[8];
  snprintf(buf, sizeof(buf), "%04X", (unsigned)(mac & 0xFFFF));
  return String(buf);
}

static void screenActivity() { lastActivityMs = millis(); }

static void setEvent(const String& s) {
  lastEvent = s;
  screenActivity();
  Serial.println(String("[EVT] ") + s);
}

// ---------------- NVS config ----------------
static void loadConfig() {
  prefs.begin("lywsd02", true);
  String raw = prefs.getString("cfg", "");
  prefs.end();
  if (!raw.length()) return;

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, raw);
  if (err) {
    Serial.println(String("[CFG] JSON error: ") + err.c_str());
    return;
  }
  cfg.wifiSsid = doc["wifiSsid"] | "";
  cfg.wifiPass = doc["wifiPass"] | "";
  cfg.zone = doc["zone"] | "zone";
  cfg.tz = doc["tz"] | TZ_DEFAULT;
  if (cfg.tz.length() == 0) cfg.tz = TZ_DEFAULT;
  cfg.syncTimes = doc["syncTimes"] | "03:00";
  if (cfg.syncTimes.length() == 0) cfg.syncTimes = "03:00";
  cfg.syncDays = (uint8_t)(doc["syncDays"] | 0x7F);
  if (cfg.syncDays == 0 || cfg.syncDays > 0x7F) cfg.syncDays = 0x7F;
  cfg.sleepEnabled = doc["sleep"] | false;
  cfg.autoDiscover = doc["autodisc"] | false;
  cfg.otaPass = doc["otaPass"] | "";
  cfg.mqttBase = doc["mqttBase"] | "lywsd02";
  if (cfg.mqttBase.length() == 0) cfg.mqttBase = "lywsd02";
  cfg.mqttBase = slugify(cfg.mqttBase);
  cfg.mqttHost = doc["mqttHost"] | "";
  cfg.mqttPort = doc["mqttPort"] | 1883;
  cfg.mqttUser = doc["mqttUser"] | "";
  cfg.mqttPass = doc["mqttPass"] | "";
  cfg.clockCount = 0;
  JsonArray arr = doc["clocks"].as<JsonArray>();
  for (JsonObject o : arr) {
    if (cfg.clockCount >= MAX_CLOCKS) break;
    String mac = normalizeMac(o["mac"] | "");
    if (!looksLikeMac(mac)) continue;
    ClockCfg& c = cfg.clocks[cfg.clockCount];
    c.label = o["label"] | "Clock";
    c.mac = mac;
    c.offset30 = o["o30"] | false;
    c.unit = (int8_t)(o["unit"] | -1);
    cfg.clockCount++;
  }
  cfg.zone.trim();
  cfg.mqttHost.trim();
  cfg.mqttUser.trim();
  if (cfg.zone.length() == 0) cfg.zone = "zone";
  Serial.println(String("[CFG] loaded zone=") + cfg.zone + " clocks=" + String(cfg.clockCount));
}

static void saveConfig() {
  JsonDocument doc;
  doc["wifiSsid"] = cfg.wifiSsid;
  doc["wifiPass"] = cfg.wifiPass;
  doc["zone"] = cfg.zone;
  doc["tz"] = cfg.tz;
  doc["syncTimes"] = cfg.syncTimes;
  doc["syncDays"] = cfg.syncDays;
  doc["sleep"] = cfg.sleepEnabled;
  doc["autodisc"] = cfg.autoDiscover;
  doc["otaPass"] = cfg.otaPass;
  doc["mqttBase"] = cfg.mqttBase;
  doc["mqttHost"] = cfg.mqttHost;
  doc["mqttPort"] = cfg.mqttPort;
  doc["mqttUser"] = cfg.mqttUser;
  doc["mqttPass"] = cfg.mqttPass;
  JsonArray arr = doc["clocks"].to<JsonArray>();
  for (uint8_t i = 0; i < cfg.clockCount; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["label"] = cfg.clocks[i].label;
    o["mac"] = cfg.clocks[i].mac;
    o["o30"] = cfg.clocks[i].offset30;
    o["unit"] = cfg.clocks[i].unit;
  }
  String out;
  serializeJson(doc, out);
  prefs.begin("lywsd02", false);
  prefs.putString("cfg", out);
  prefs.end();
  Serial.println("[CFG] saved");
}

static bool takePortalFlag() {
  prefs.begin("lywsd02", false);
  bool flag = prefs.getBool("portal", false);
  if (flag) prefs.putBool("portal", false);
  prefs.end();
  return flag;
}

static void requestPortalAndRestart() {
  prefs.begin("lywsd02", false);
  prefs.putBool("portal", true);
  prefs.end();
  Serial.println("[CFG] portal requested, restarting");
  delay(200);
  ESP.restart();
}

// ---------------- BLE ----------------
static void initBle() {
  if (bleInited) return;
  NimBLEDevice::init("lywsd02-sync");
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setActiveScan(true);
  scan->setInterval(100);
  scan->setWindow(80);
  scan->setDuplicateFilter(false);
  bleInited = true;
  Serial.println("[BLE] NimBLE initialised");
}

struct ScanHit {
  String mac;
  String name;
  int rssi = 0;
  bool connectable = false;
  NimBLEAddress addr;
  ScanHit() : addr() {}
};

class TargetScanCallbacks : public NimBLEScanCallbacks {
 public:
  String target;
  bool found = false;
  ScanHit hit;
  void onResult(const NimBLEAdvertisedDevice* d) override {
    if (found || !d) return;
    String m = normalizeMac(String(d->getAddress().toString().c_str()));
    if (m != target) return;
    hit.mac = m;
    hit.name = d->haveName() ? String(d->getName().c_str()) : String("");
    hit.rssi = d->getRSSI();
    hit.connectable = d->isConnectable();
    hit.addr = d->getAddress();
    found = true;
  }
};

// Scan up to scanMs for the given MAC; stops as soon as it is seen.
// Returns true and fills hit when found.
static bool scanForMac(const String& mac, uint32_t scanMs, ScanHit& hit) {
  initBle();
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->clearResults();
  TargetScanCallbacks cb;
  cb.target = mac;
  scan->setScanCallbacks(&cb, false);
  scan->start(scanMs, false, true);
  uint32_t t0 = millis();
  while (scan->isScanning() && !cb.found && millis() - t0 < scanMs + 1000) {
    delay(10);
    M5.update();
  }
  if (scan->isScanning()) scan->stop();
  scan->setScanCallbacks(nullptr, false);
  if (!cb.found) return false;
  hit = cb.hit;
  return true;
}

class DiscoverScanCallbacks : public NimBLEScanCallbacks {
 public:
  std::vector<ScanHit>* hits = nullptr;
  void onResult(const NimBLEAdvertisedDevice* d) override {
    if (!d || !hits) return;
    String name = d->haveName() ? String(d->getName().c_str()) : String("");
    String low = name;
    low.toLowerCase();
    if (low.indexOf("lywsd02") < 0) return;
    String m = normalizeMac(String(d->getAddress().toString().c_str()));
    for (size_t i = 0; i < hits->size(); i++) {
      if ((*hits)[i].mac == m) return;
    }
    ScanHit h;
    h.mac = m;
    h.name = name;
    h.rssi = d->getRSSI();
    h.connectable = d->isConnectable();
    h.addr = d->getAddress();
    hits->push_back(h);
  }
};

// One global scan collecting every LYWSD02 advertising nearby.
static bool scanForAllClocks(uint32_t scanMs, std::vector<ScanHit>& hits) {
  initBle();
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->clearResults();
  DiscoverScanCallbacks cb;
  cb.hits = &hits;
  scan->setScanCallbacks(&cb, false);
  scan->start(scanMs, false, true);
  uint32_t t0 = millis();
  while (scan->isScanning() && millis() - t0 < scanMs + 1000) {
    delay(10);
    M5.update();
  }
  if (scan->isScanning()) scan->stop();
  scan->setScanCallbacks(nullptr, false);
  return !hits.empty();
}

// One sync attempt using an already-discovered device (connect + write).
static bool syncClockWithHit(uint8_t index, const ScanHit& hit, time_t now, int tzHours, String& errOut, int& rssiOut) {
  ClockCfg& c = cfg.clocks[index];
  rssiOut = hit.rssi;
  Serial.printf("[BLE] %s found rssi=%d connectable=%d\n", c.mac.c_str(), hit.rssi, hit.connectable);

  NimBLEClient* client = nullptr;
  uint32_t tWait = millis();
  while (!client && millis() - tWait < 3000) {
    client = NimBLEDevice::createClient();
    if (!client) {
      delay(20);
      M5.update();
    }
  }
  if (!client) {
    errOut = "ble client busy";
    Serial.printf("[BLE] %s no free client\n", c.mac.c_str());
    return false;
  }
  client->setConnectTimeout(10000);
  bool ok = false;
  if (!client->connect(hit.addr)) {
    errOut = "connect failed";
    Serial.printf("[BLE] %s connect failed\n", c.mac.c_str());
  } else {
    NimBLERemoteService* svc = client->getService(NimBLEUUID(SVC_UUID));
    if (!svc) {
      errOut = "service missing";
    } else {
      NimBLERemoteCharacteristic* timeCh = svc->getCharacteristic(NimBLEUUID(TIME_UUID));
      if (!timeCh) {
        errOut = "time characteristic missing";
      } else {
        uint32_t ts = (uint32_t)now + (c.offset30 ? 1800u : 0u);
        uint8_t payload[5];
        payload[0] = (uint8_t)(ts & 0xFF);
        payload[1] = (uint8_t)((ts >> 8) & 0xFF);
        payload[2] = (uint8_t)((ts >> 16) & 0xFF);
        payload[3] = (uint8_t)((ts >> 24) & 0xFF);
        payload[4] = (uint8_t)((int8_t)tzHours);
        if (!timeCh->writeValue(payload, 5, true)) {
          errOut = "time write failed";
        } else {
          ok = true;
          if (c.unit >= 0) {
            NimBLERemoteCharacteristic* unitCh = svc->getCharacteristic(NimBLEUUID(UNIT_UUID));
            if (unitCh) {
              uint8_t u = (uint8_t)(c.unit ? 1 : 0);
              unitCh->writeValue(&u, 1, true);
            }
          }
        }
      }
    }
    client->disconnect();
  }
  NimBLEDevice::deleteClient(client);
  return ok;
}

// One sync attempt for a clock (scan + connect + write).
// Now is UTC epoch.
static bool syncClockOnce(uint8_t index, time_t now, int tzHours, String& errOut, int& rssiOut) {
  ClockCfg& c = cfg.clocks[index];
  ScanHit hit;
  if (!scanForMac(c.mac, BLE_SCAN_MS, hit)) {
    errOut = "not found (scan)";
    rssiOut = 0;
    return false;
  }
  return syncClockWithHit(index, hit, now, tzHours, errOut, rssiOut);
}

static void publishStatus();
static void drawStatusScreen();
static void wakeScreen();
static void playCompletionJingle();
static void playFailureJingle();

static const char* sourceLabel(SyncSource s) {
  switch (s) {
    case SRC_BOOT:   return "Startup synchronization";
    case SRC_DAILY:  return "Scheduled synchronization";
    case SRC_WEB:    return "Web synchronization";
    case SRC_MANUAL: return "Manual synchronization";
    case SRC_MQTT:   return "Synchronization via MQTT";
    default:         return "Synchronization";
  }
}

static void runSyncMask(uint16_t mask, SyncSource src) {
  if (!cfg.clockCount || mask == 0) return;
  wakeScreen();
  time_t now = time(nullptr);
  if (now < MIN_VALID_EPOCH) {
    setEvent("Time not synced (SNTP)");
    return;
  }
  int tzHours = localTzHours(now);
  syncBusy = true;
  setEvent(String(sourceLabel(src)) + " in progress");
  Serial.printf("[SYNC] mask=0x%04X now=%ld tz=%d\n", mask, (long)now, tzHours);
  drawStatusScreen();

  bool discover = cfg.autoDiscover && mask == clocksMaskAll();
  std::vector<ScanHit> hits;
  if (discover) {
    setEvent("Scanning clocks");
    scanForAllClocks(BLE_SCAN_MS, hits);
    uint8_t before = cfg.clockCount;
    for (size_t h = 0; h < hits.size(); h++) {
      bool known = false;
      for (uint8_t k = 0; k < cfg.clockCount; k++) {
        if (cfg.clocks[k].mac == hits[h].mac) { known = true; break; }
      }
      if (known) continue;
      if (cfg.clockCount >= MAX_CLOCKS) {
        Serial.println("[DISCOVER] max clocks reached, ignoring extra device");
        continue;
      }
      ClockCfg& c = cfg.clocks[cfg.clockCount];
      String nm = hits[h].name;
      nm.trim();
      if (!nm.length()) {
        String tag = hits[h].mac.substring(15);
        tag.toUpperCase();
        nm = String("LYWSD02 ") + tag;
      }
      c.label = nm;
      c.mac = hits[h].mac;
      c.offset30 = false;
      c.unit = -1;
      Serial.printf("[DISCOVER] new clock %s (%s) rssi=%d\n", c.label.c_str(), c.mac.c_str(), hits[h].rssi);
      cfg.clockCount++;
      setEvent(String("New clock: ") + c.label);
    }
    if (cfg.clockCount != before) saveConfig();
    mask = clocksMaskAll();
    Serial.printf("[DISCOVER] %u LYWSD02 seen, %u configured\n", (unsigned)hits.size(), cfg.clockCount);
    setEvent(String(sourceLabel(src)) + " in progress");
  }

  int okCount = 0, failCount = 0;
  for (uint8_t i = 0; i < cfg.clockCount; i++) {
    if (!(mask & (1u << i))) continue;
    ClockState& st = clockStates[i];
    bool ok = false;
    String err;
    int rssi = 0;
    if (discover) {
      const ScanHit* ph = nullptr;
      for (size_t h = 0; h < hits.size(); h++) {
        if (hits[h].mac == cfg.clocks[i].mac) { ph = &hits[h]; break; }
      }
      if (!ph) {
        err = "not found (scan)";
        rssi = 0;
      } else {
        for (int attempt = 1; attempt <= 3 && !ok; attempt++) {
          err = "";
          ok = syncClockWithHit(i, *ph, now, tzHours, err, rssi);
          if (!ok) {
            Serial.printf("[SYNC] %s attempt %d failed: %s\n", cfg.clocks[i].label.c_str(), attempt, err.c_str());
            delay(800);
          }
        }
      }
    } else {
      for (int attempt = 1; attempt <= 3 && !ok; attempt++) {
        err = "";
        ok = syncClockOnce(i, now, tzHours, err, rssi);
        if (!ok) {
          Serial.printf("[SYNC] %s attempt %d failed: %s\n", cfg.clocks[i].label.c_str(), attempt, err.c_str());
          delay(800);
        }
      }
    }
    st.hasResult = true;
    st.ok = ok;
    st.rssi = rssi;
    st.lastEpoch = now;
    st.error = ok ? "" : err;
    if (ok) okCount++; else failCount++;
    setEvent(String(cfg.clocks[i].label) + (ok ? " OK" : " KO"));
    drawStatusScreen();
  }

  publishStatus();
  if (failCount == 0) {
    setEvent("Synchronization complete");
    drawStatusScreen();
    if (!silentWake) playCompletionJingle();
  } else if (okCount == 0) {
    setEvent("Synchronization failed");
    drawStatusScreen();
    if (!silentWake) playFailureJingle();
  } else {
    setEvent(String("Synchronization partial ") + okCount + "/" + (okCount + failCount));
    drawStatusScreen();
    if (!silentWake) playFailureJingle();
  }
  syncBusy = false;
}

// ---------------- Wi-Fi / time ----------------
static bool connectWifi(uint32_t timeoutMs) {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(cfg.wifiSsid.c_str(), cfg.wifiPass.c_str());
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
    delay(200);
    M5.update();
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("[WIFI] IP ");
    Serial.println(WiFi.localIP());
    return true;
  }
  Serial.println("[WIFI] connect failed");
  return false;
}

static void waitForTime(uint32_t timeoutMs) {
  uint32_t start = millis();
  while (millis() - start < timeoutMs) {
    if (time(nullptr) >= MIN_VALID_EPOCH) {
      Serial.println(String("[TIME] synced: ") + fmtLocalTime(time(nullptr), "%Y-%m-%d %H:%M:%S"));
      return;
    }
    delay(250);
    M5.update();
  }
  Serial.println("[TIME] SNTP not synced yet");
}

// ---------------- MQTT ----------------
static void mqttCallback(char* topic, byte* payload, unsigned int len) {
  String p;
  for (unsigned int i = 0; i < len; i++) p += (char)payload[i];
  p.trim();
  String t(topic ? topic : "");
  Serial.printf("[MQTT] rx %s : %s\n", t.c_str(), p.c_str());
  if (!t.endsWith("/sync")) return;

  String low = p;
  low.toLowerCase();
  uint16_t mask = 0;
  if (low.length() == 0 || low == "all" || low == "1" || low == "sync") {
    mask = clocksMaskAll();
  } else {
    for (uint8_t i = 0; i < cfg.clockCount; i++) {
      String lbl = cfg.clocks[i].label;
      lbl.toLowerCase();
      if (low == lbl || low == cfg.clocks[i].mac) {
        mask |= (1u << i);
      }
    }
  }
  if (mask) {
    pendingSyncMask |= mask;
    pendingSource = SRC_MQTT;
  }
}

static bool ensureMqtt(bool publishIfNew = true) {
  if (!cfg.mqttEnabled() || WiFi.status() != WL_CONNECTED) return false;
  if (mqttClient.connected()) return true;
  uint32_t nowMs = millis();
  if (nowMs - lastMqttAttempt < 5000) return false;
  lastMqttAttempt = nowMs;

  String clientId = String("lywsd02-") + slugify(cfg.zone) + "-" + chipIdSuffix();
  bool ok;
  if (cfg.mqttUser.length()) {
    ok = mqttClient.connect(clientId.c_str(), cfg.mqttUser.c_str(), cfg.mqttPass.c_str());
  } else {
    ok = mqttClient.connect(clientId.c_str());
  }
  if (ok) {
    Serial.println("[MQTT] connected");
    mqttClient.subscribe((topicBase() + "/sync").c_str());
    if (publishIfNew) publishStatus();
    mqttWasConnected = true;
  } else {
    Serial.printf("[MQTT] connect failed rc=%d\n", mqttClient.state());
  }
  return ok;
}

static void setupMqtt() {
  if (!cfg.mqttEnabled()) {
    Serial.println("[MQTT] disabled");
    return;
  }
  mqttClient.setServer(cfg.mqttHost.c_str(), cfg.mqttPort);
  mqttClient.setCallback(mqttCallback);
  mqttClient.setKeepAlive(60);
  mqttClient.setBufferSize(1024);
  ensureMqtt(true);
}

static void publishStatus() {
  if (!cfg.mqttEnabled()) return;
  if (!ensureMqtt(false)) return;
  JsonDocument doc;
  doc["zone"] = cfg.zone;
  doc["fw"] = FW_VERSION;
  doc["ip"] = WiFi.localIP().toString();
  doc["uptime_s"] = (uint32_t)(millis() / 1000);
  doc["now"] = (long)time(nullptr);
  JsonArray arr = doc["clocks"].to<JsonArray>();
  for (uint8_t i = 0; i < cfg.clockCount; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["label"] = cfg.clocks[i].label;
    o["mac"] = cfg.clocks[i].mac;
    o["ok"] = clockStates[i].ok;
    o["rssi"] = clockStates[i].rssi;
    o["last"] = (long)clockStates[i].lastEpoch;
    if (clockStates[i].error.length()) o["error"] = clockStates[i].error;
  }
  String out;
  serializeJson(doc, out);
  String topic = topicBase() + "/status";
  bool sent = mqttClient.publish(topic.c_str(), out.c_str(), true);
  Serial.printf("[MQTT] status published=%d %s\n", sent, topic.c_str());
}

static void mqttLoop() {
  if (!cfg.mqttEnabled()) return;
  if (WiFi.status() != WL_CONNECTED) return;
  if (!mqttClient.connected()) {
    ensureMqtt(true);
  }
  mqttClient.loop();
}

// Optional battery mode: sleep until the next scheduled (day + time) slot.
// Not called while the portal is active, during a sync, or during the awake grace window.
static void maybeEnterDeepSleep() {
  if (!cfg.sleepEnabled || !normalMode || cfg.clockCount == 0) return;
  if (syncBusy || pendingSyncMask) return;

  time_t now = time(nullptr);
  uint64_t sleepUs = 0;
  if (now < MIN_VALID_EPOCH) {
    // SNTP failed: retry soon instead of sleeping for a whole week.
    sleepUs = 900ULL * 1000000ULL;
  } else {
    if (!bootSynced) return;
    if (millis() < stayAwakeUntilMs) return;
    time_t next = 0;
    if (!nextSyncEpoch(now, next)) return;
    int64_t delta = (int64_t)next - (int64_t)now;
    if (delta < 5) delta = 5;
    sleepUs = (uint64_t)delta * 1000000ULL;
  }

  Serial.printf("[SLEEP] deep sleep for %llu s\n", (unsigned long long)(sleepUs / 1000000ULL));
  if (mqttClient.connected()) mqttClient.disconnect();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  screenAwake = false;
  M5.Display.setBrightness(0);
  stayAwakeUntilMs = millis() + 60000UL;
  M5.Power.deepSleep(sleepUs, true);
  Serial.println("[SLEEP] deep sleep returned");
}

// ---------------- display ----------------
static void drawStatusScreen() {
  auto& d = M5.Display;
  d.startWrite();
  d.fillScreen(TFT_BLACK);
  d.setTextSize(1);
  d.setTextColor(TFT_WHITE, TFT_BLACK);
  int y = 2;
  // 10 horloges max : 5 par page, bascule toutes les 4 s
  static const int PER_PAGE = 5;
  int pages = 1, page = 0;
  if (cfg.clockCount > PER_PAGE) {
    pages = (cfg.clockCount + PER_PAGE - 1) / PER_PAGE;
    page = (int)((millis() / 4000) % (uint32_t)pages);
  }
  int first = page * PER_PAGE;
  int last = first + PER_PAGE;
  if (last > cfg.clockCount) last = cfg.clockCount;

  d.setCursor(4, y); y += 11;
  if (pages > 1) {
    d.printf("LYWSD02 %s v%s %d/%d", slugify(cfg.zone).c_str(), FW_VERSION, page + 1, pages);
  } else {
    d.printf("LYWSD02 %s v%s", slugify(cfg.zone).c_str(), FW_VERSION);
  }

  d.setCursor(4, y); y += 11;
  time_t now = time(nullptr);
  if (now >= MIN_VALID_EPOCH) {
    d.printf("%s %s", WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "WiFi KO",
             fmtLocalTime(now, "%H:%M:%S").c_str());
  } else {
    d.setCursor(4, y); y += 11;
    d.printf("%s  time not synced", WiFi.status() == WL_CONNECTED ? "WiFi OK" : "WiFi KO");
  }

  for (int i = first; i < last; i++) {
    const ClockState& st = clockStates[i];
    d.setCursor(4, y); y += 11;
    // Green row when the clock synced, red when it failed, white before any result.
    if (st.hasResult) {
      d.setTextColor(st.ok ? TFT_GREEN : TFT_RED, TFT_BLACK);
    } else {
      d.setTextColor(TFT_WHITE, TFT_BLACK);
    }
    String lbl = cfg.clocks[i].label;
    if (lbl.length() > 10) lbl = lbl.substring(0, 10);
    const char* res = st.hasResult ? (st.ok ? "OK" : "KO") : "..";
    if (st.hasResult && st.rssi != 0) {
      d.printf("%-10.10s %s %4ddB %s", lbl.c_str(), res, st.rssi,
               fmtLocalTime(st.lastEpoch, "%H:%M").c_str());
    } else {
      d.printf("%-10.10s %s      %s", lbl.c_str(), res,
               st.hasResult ? fmtLocalTime(st.lastEpoch, "%H:%M").c_str() : "");
    }
  }

  y = 94;
  String ev = lastEvent;
  if (ev.length() > 38) ev = ev.substring(0, 38);
  d.setCursor(4, y); y += 12;
  d.setTextColor(TFT_YELLOW, TFT_BLACK);
  d.printf("%s", ev.c_str());
  d.setCursor(4, 122);
  d.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  d.printf("A:sync B:cfg  MQTT:%s",
           cfg.mqttEnabled() ? (mqttClient.connected() ? "OK" : "KO") : "off");
  d.endWrite();
}

static void wakeScreen() {
  lastActivityMs = millis();
  if (silentWake) return;
  if (!screenAwake) {
    screenAwake = true;
    M5.Display.setBrightness(SCREEN_BRIGHTNESS);
    drawStatusScreen();
  }
}

static void screenSleepTick() {
  if (!screenAwake) return;
  if (millis() - lastActivityMs < SCREEN_IDLE_MS) return;
  screenAwake = false;
  M5.Display.setBrightness(0);
}

#if defined(ARDUINO_M5STICK_C_PLUS2)
// Buzzer on the Plus2 (GPIO2, LEDC) - note tables adjustable
static void playNotes(const uint16_t* notes, const uint16_t* durs, size_t n) {
  if (!ledcAttach(2, 2000, 8)) return;
  for (size_t i = 0; i < n; i++) {
    ledcWriteTone(2, notes[i]);
    delay(durs[i]);
    ledcWriteTone(2, 0);
    delay(20);
  }
  ledcDetach(2);
}
// Item-get fanfare (Zelda)
static void playCompletionJingle() {
  static const uint16_t notes[] = {494, 740, 880, 988, 880, 740, 880, 988};
  static const uint16_t durs[]  = {120, 120, 120, 260, 120, 120, 120, 420};
  playNotes(notes, durs, sizeof(notes) / sizeof(notes[0]));
}
// Failure: descending sad tones
static void playFailureJingle() {
  static const uint16_t notes[] = {330, 262, 196, 147};
  static const uint16_t durs[]  = {160, 160, 160, 420};
  playNotes(notes, durs, sizeof(notes) / sizeof(notes[0]));
}
#else
static void playCompletionJingle() {}
static void playFailureJingle() {}
#endif

static void drawFrameUpdater() {
  if (!screenAwake) return;
  if (millis() - lastDrawMs < 1000) return;
  lastDrawMs = millis();
  drawStatusScreen();
}

// ---------------- config portal ----------------
static String htmlEscape(const String& s) {
  String o;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&') o += "&amp;";
    else if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;";
    else o += c;
  }
  return o;
}

static String buildPortalPage() {
  String clocksHtml;
  for (uint8_t i = 0; i < cfg.clockCount; i++) {
    const ClockCfg& c = cfg.clocks[i];
    clocksHtml += String("<fieldset class=\"clk\" data-mac=\"") + htmlEscape(c.mac) + "\"><legend>Clock " + (i + 1) + "</legend>";
    clocksHtml += "<label>Nom <input name=\"l" + String(i) + "\" value=\"" + htmlEscape(c.label) + "\" placeholder=\"Salon\"></label>";
    clocksHtml += "<label>MAC <input name=\"m" + String(i) + "\" value=\"" + htmlEscape(c.mac) + "\" placeholder=\"AA:BB:CC:DD:EE:FF\"></label>";
    clocksHtml += "<label class=\"cb\"><input type=\"checkbox\" name=\"o" + String(i) + "\"";
    clocksHtml += c.offset30 ? " checked" : "";
    clocksHtml += "> +30 min</label>";
    clocksHtml += "<label>Unit <select name=\"u" + String(i) + "\">";
    clocksHtml += String("<option value=\"-1\"") + (c.unit == -1 ? " selected" : "") + ">Do not change</option>";
    clocksHtml += String("<option value=\"0\"") + (c.unit == 0 ? " selected" : "") + ">&deg;C</option>";
    clocksHtml += String("<option value=\"1\"") + (c.unit == 1 ? " selected" : "") + ">&deg;F</option>";
    clocksHtml += "</select></label>";
    clocksHtml += "<button type=\"button\" class=\"del\" onclick=\"removeClock(this)\">Remove</button></fieldset>";
  }

  static const struct { const char* name; const char* posix; } tzs[] = {
    {"Europe/Paris (UTC+1/+2)", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/London (UTC+0/+1)", "GMT0BST,M3.5.0/1,M10.5.0"},
    {"Europe/Lisbon (UTC+0/+1)", "WET0WEST,M3.5.0/1,M10.5.0"},
    {"Europe/Athens (UTC+2/+3)", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"America/New_York (UTC-5/-4)", "EST5EDT,M3.2.0,M11.1.0"},
    {"America/Los_Angeles (UTC-8/-7)", "PST8PDT,M3.2.0,M11.1.0"},
    {"Asia/Shanghai (UTC+8)", "CST-8"},
    {"Asia/Tokyo (UTC+9)", "JST-9"},
    {"Australia/Sydney (UTC+10/+11)", "AEST-10AEDT,M10.1.0/2,M4.1.0/3"},
    {"UTC", "UTC0"},
  };
  String tzOptions;
  bool tzFound = false;
  for (size_t i = 0; i < sizeof(tzs) / sizeof(tzs[0]); i++) {
    bool sel = cfg.tz == tzs[i].posix;
    tzFound |= sel;
    tzOptions += String("<option value=\"") + tzs[i].posix + "\"" + (sel ? " selected" : "") + ">" + tzs[i].name + "</option>";
  }
  if (!tzFound) {
    tzOptions += String("<option value=\"") + htmlEscape(cfg.tz) + "\" selected>Custom: " + htmlEscape(cfg.tz) + "</option>";
  }

  static const struct { int wday; const char* name; } dayList[] = {
    {1, "Monday"}, {2, "Tuesday"}, {3, "Wednesday"}, {4, "Thursday"},
    {5, "Friday"}, {6, "Saturday"}, {0, "Sunday"},
  };
  String daysHtml;
  for (size_t i = 0; i < sizeof(dayList) / sizeof(dayList[0]); i++) {
    bool on = (cfg.syncDays & (1u << dayList[i].wday)) != 0;
    daysHtml += String("<label class=\"cb\"><input type=\"checkbox\" name=\"d") + dayList[i].wday + "\"" +
                 (on ? " checked" : "") + "> " + dayList[i].name + "</label>";
  }

  String page = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>LYWSD02 setup</title>
<style>body{font-family:sans-serif;margin:16px;max-width:560px}label{display:block;margin:8px 0}input[type=text],input[type=password],input:not([type]){width:100%;padding:8px;box-sizing:border-box}fieldset{margin:14px 0;border:1px solid #999}button{padding:10px 18px;margin-top:10px}.cb{display:flex;gap:8px;align-items:center}pre{white-space:pre-wrap;font-size:13px}details{margin:12px 0}summary{cursor:pointer}.hint{color:#555;font-size:14px}.del{background:#eee}.days{display:flex;flex-wrap:wrap;gap:6px 14px}.days .cb{margin:0}</style>
</head><body>
<h2>LYWSD02 &ndash; setup</h2>
<p class="hint">Firmware v%%FW%%</p>
<p><button type="button" id="syncBtn" onclick="syncNow()">Sync now</button><span id="syncInfo"></span></p>
<form method="POST" action="/save">
<label>Wi-Fi SSID <input name="ssid" value="%%SSID%%"></label>
<label>Wi-Fi password (empty = unchanged) <input type="password" name="pass" placeholder="unchanged"></label>
<label>Zone (name) <input name="zone" value="%%ZONE%%"></label>
<label>Time zone <select name="tz">%%TZ%%</select></label>
<label>Auto sync times (HH:MM, comma separated) <input name="syncTimes" value="%%SYNC_TIMES%%" placeholder="03:00, 15:00"></label>
<fieldset><legend>Auto sync days</legend><input type="hidden" name="daysSet" value="1"><div class="days">%%DAYS%%</div></fieldset>
<label class="cb"><input type="checkbox" name="sleep" %%SLEEP%%> Deep sleep between scheduled syncs (battery mode; web/MQTT only during wake windows)</label>
<label class="cb"><input type="checkbox" name="autodisc" %%AUTODISC%%> Auto-discover all LYWSD02 before each sync (adds new clocks automatically)</label>
<label>MQTT base topic (default lywsd02; topics = base/zone/sync and base/zone/status) <input name="mbase" value="%%MBASE%%" placeholder="lywsd02"></label>
<label>MQTT host (empty = disabled) <input name="mh" value="%%MH%%"></label>
<label>MQTT port <input name="mp" value="%%MP%%"></label>
<label>MQTT user <input name="mu" value="%%MU%%"></label>
<label>MQTT password (empty = unchanged) <input type="password" name="mpw" placeholder="unchanged"></label>
<label class="cb"><input type="checkbox" name="otaprotect" %%OTAPROTECT%%> Protect HTTP OTA with a password</label>
<label>OTA password (optional; empty = unchanged) <input type="password" name="otapw" placeholder="unchanged"></label>
<h3>Clocks</h3>
<p id="hint" class="hint">No clocks configured yet: run the 30 s BLE scan and detected LYWSD02 clocks are added automatically. You can also add one manually.</p>
<div id="clocks">%%CLOCKS%%</div>
<button type="button" id="scanBtn" onclick="doScan()">Scan for clocks (30 s)</button><span id="scanInfo"></span>
<details><summary>Add a clock manually</summary>
<label>Name <input id="ml" placeholder="Living room"></label>
<label>MAC <input id="mm" placeholder="AA:BB:CC:DD:EE:FF"></label>
<button type="button" onclick="addManual()">Add</button>
</details>
<details id="seen" style="display:none"><summary>BLE devices seen</summary><pre id="out">-</pre></details>
<button type="submit">Save and restart</button>
</form>
<h3>Firmware update (HTTP OTA)</h3>
<p class="hint">Upload a firmware.bin built for the OTA partition table. The OTA password must match the saved one.</p>
<form method="POST" action="/update" enctype="multipart/form-data">
<label>OTA password <input type="password" name="otapass" autocomplete="off" required></label>
<label>Firmware (.bin) <input type="file" name="fw" accept=".bin" required></label>
<button type="submit">Upload and reboot</button>
</form>
<script>
var MAXC=10;
function renumber(){
 var boxes=document.getElementById('clocks').querySelectorAll('fieldset.clk');
 for(var i=0;i<boxes.length;i++){
  boxes[i].querySelector('legend').textContent='Clock '+(i+1);
  var els=boxes[i].querySelectorAll('input,select');
  for(var j=0;j<els.length;j++){
   var nm=els[j].name; if(!nm) continue;
   els[j].name=nm.charAt(0)+i;
  }
 }
 document.getElementById('hint').style.display=boxes.length?'none':'block';
}
function mkClock(label,mac){
 var fs=document.createElement('fieldset'); fs.className='clk'; fs.setAttribute('data-mac',mac);
 fs.innerHTML='<legend></legend>'+
  '<label>Nom <input name="l" value=""></label>'+
  '<label>MAC <input name="m" value=""></label>'+
  '<label class="cb"><input type="checkbox" name="o"> +30 min</label>'+
  '<label>Unit <select name="u"><option value="-1">Do not change</option><option value="0">&deg;C</option><option value="1">&deg;F</option></select></label>'+
  '<button type="button" class="del" onclick="removeClock(this)">Remove</button>';
 fs.querySelector('input[name="l"]').value=label;
 fs.querySelector('input[name="m"]').value=mac;
 return fs;
}
function hasMac(mac){
 var boxes=document.getElementById('clocks').querySelectorAll('fieldset.clk');
 for(var i=0;i<boxes.length;i++){ if((boxes[i].getAttribute('data-mac')||'').toLowerCase()===mac) return true; }
 return false;
}
function removeClock(btn){ btn.closest('fieldset').remove(); renumber(); }
function addManual(){
 var mm=document.getElementById('mm'), ml=document.getElementById('ml');
 var mac=mm.value.trim().toLowerCase(), lbl=ml.value.trim();
 if(!/^([0-9a-f]{2}:){5}[0-9a-f]{2}$/.test(mac)){ alert('Invalid MAC (format AA:BB:CC:DD:EE:FF)'); return; }
 if(hasMac(mac)){ alert('This MAC is already in the list'); return; }
 var c=document.getElementById('clocks');
 if(c.querySelectorAll('fieldset.clk').length>=MAXC){ alert('Maximum '+MAXC+' clocks'); return; }
 c.appendChild(mkClock(lbl||('LYWSD02 '+mac.split(':').slice(4).join('').toUpperCase()), mac));
 mm.value=''; ml.value=''; renumber();
}
async function syncNow(){
 var b=document.getElementById('syncBtn'), i=document.getElementById('syncInfo');
 b.disabled=true; i.textContent=' ...';
 try{ var r=await fetch('/sync',{method:'POST'}); var t=await r.text(); i.textContent=' '+t; }catch(e){ i.textContent=' error '+e; }
 setTimeout(function(){ b.disabled=false; i.textContent=''; }, 4000);
}
async function doScan(){
 var btn=document.getElementById('scanBtn'), info=document.getElementById('scanInfo');
 btn.disabled=true; btn.textContent='Scanning BLE...'; info.textContent='';
 try{
  var r=await fetch('/scan'); var a=await r.json();
  if(!Array.isArray(a)) throw new Error('invalid response');
  var c=document.getElementById('clocks'), added=0, known=0;
  for(var i=0;i<a.length;i++){
   var d=a[i], nm=(d.name||''), mac=(d.mac||'').toLowerCase();
   if(nm.toLowerCase().indexOf('lywsd02')<0) continue;
   if(hasMac(mac)){ known++; continue; }
   if(c.querySelectorAll('fieldset.clk').length>=MAXC) break;
   var tag=mac.split(':').slice(4).join('').toUpperCase();
   c.appendChild(mkClock((nm.trim()||'LYWSD02')+' '+tag, mac));
   added++;
  }
  renumber();
  document.getElementById('out').textContent=a.map(function(x){return x.mac+'  '+(x.name||'?')+'  '+x.rssi+' dBm';}).join('\n')||'rien';
  document.getElementById('seen').style.display='block';
  info.textContent=': '+added+' added, '+known+' already present';
 }catch(e){ info.textContent=' erreur '+e; }
 btn.disabled=false; btn.textContent='Scan for clocks (30 s)';
}
renumber();
</script>
</body></html>)HTML";
  page.replace("%%SSID%%", htmlEscape(cfg.wifiSsid));
  page.replace("%%FW%%", FW_VERSION);
  page.replace("%%ZONE%%", htmlEscape(cfg.zone));
  page.replace("%%TZ%%", tzOptions);
  page.replace("%%SYNC_TIMES%%", htmlEscape(cfg.syncTimes));
  page.replace("%%DAYS%%", daysHtml);
  page.replace("%%SLEEP%%", cfg.sleepEnabled ? " checked" : "");
  page.replace("%%AUTODISC%%", cfg.autoDiscover ? " checked" : "");
  page.replace("%%OTAPROTECT%%", cfg.otaPass.length() ? " checked" : "");
  page.replace("%%MBASE%%", htmlEscape(cfg.mqttBase));
  page.replace("%%MH%%", htmlEscape(cfg.mqttHost));
  page.replace("%%MP%%", String(cfg.mqttPort));
  page.replace("%%MU%%", htmlEscape(cfg.mqttUser));
  page.replace("%%CLOCKS%%", clocksHtml);
  return page;
}

static void handlePortalRoot() {
  webServer.send(200, "text/html; charset=utf-8", buildPortalPage());
}

static void handleStatus() {
  JsonDocument doc;
  doc["fw"] = FW_VERSION;
  doc["zone"] = cfg.zone;
  doc["now"] = (long)time(nullptr);
  doc["sleep"] = cfg.sleepEnabled;
  doc["autodisc"] = cfg.autoDiscover;
  doc["mqtt"] = mqttClient.connected();
  doc["sync_busy"] = syncBusy;
  JsonArray arr = doc["clocks"].to<JsonArray>();
  for (uint8_t i = 0; i < cfg.clockCount; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["label"] = cfg.clocks[i].label;
    o["mac"] = cfg.clocks[i].mac;
    o["ok"] = clockStates[i].ok;
    o["rssi"] = clockStates[i].rssi;
    o["last"] = (long)clockStates[i].lastEpoch;
    if (clockStates[i].error.length()) o["error"] = clockStates[i].error;
  }
  String out;
  serializeJson(doc, out);
  webServer.send(200, "application/json", out);
}

// ---------------- HTTP OTA ----------------
static bool otaDenied = false;
static bool otaAccepted = false;
static bool otaBegun = false;

static void handleOtaUpload() {
  HTTPUpload& up = webServer.upload();
  if (up.status == UPLOAD_FILE_START) {
    otaDenied = false;
    otaAccepted = false;
    otaBegun = false;
    if (cfg.otaPass.length() > 0 && (!webServer.hasArg("otapass") || webServer.arg("otapass") != cfg.otaPass)) {
      otaDenied = true;
      Serial.println("[OTA] refused: bad password");
      return;
    }
    if (syncBusy) {
      Serial.println("[OTA] refused: sync busy");
      return;
    }
    Serial.printf("[OTA] start %s (%lu bytes)\n", up.filename.c_str(), (unsigned long)up.totalSize);
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
      Update.printError(Serial);
      return;
    }
    otaBegun = true;
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (!otaBegun) return;
    if (Update.write(up.buf, up.currentSize) != up.currentSize) {
      Update.printError(Serial);
      otaBegun = false;
      Update.abort();
      return;
    }
  } else if (up.status == UPLOAD_FILE_END) {
    if (!otaBegun) return;
    if (Update.end(true)) {
      otaAccepted = true;
      Serial.printf("[OTA] written %lu bytes, OK\n", (unsigned long)up.totalSize);
    } else {
      Update.printError(Serial);
    }
    otaBegun = false;
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    if (otaBegun) Update.abort();
    otaBegun = false;
    Serial.println("[OTA] aborted");
  }
}

static void handleOtaComplete() {
  if (otaAccepted) {
    lastEvent = "OTA OK, rebooting";
    webServer.send(200, "text/html", "<html><body><h3>Firmware updated. Rebooting...</h3></body></html>");
    delay(800);
    ESP.restart();
  } else if (otaDenied) {
    webServer.send(403, "text/plain", "Bad OTA password");
  } else {
    webServer.send(400, "text/plain", "OTA failed");
  }
}

static void handlePortalSave() {
  String ssid = webServer.arg("ssid");
  String pass = webServer.arg("pass");
  String zone = webServer.arg("zone");
  String tz = webServer.arg("tz");
  tz.trim();
  String stimes = webServer.arg("syncTimes");
  String mbase = webServer.arg("mbase");
  mbase.trim();
  String mh = webServer.arg("mh");
  String mp = webServer.arg("mp");
  String mu = webServer.arg("mu");
  String mpw = webServer.arg("mpw");
  String otapw = webServer.arg("otapw");

  ssid.trim();
  zone.trim();
  mh.trim();
  mu.trim();
  if (ssid.length()) cfg.wifiSsid = ssid;
  if (pass.length()) cfg.wifiPass = pass;
  if (zone.length()) cfg.zone = zone;
  if (tz.length()) cfg.tz = tz;
  cfg.syncTimes = sanitizeSyncTimes(stimes);
  if (webServer.hasArg("daysSet")) {
    uint8_t daysMask = 0;
    for (int d = 0; d < 7; d++) {
      if (webServer.hasArg("d" + String(d))) daysMask |= (uint8_t)(1u << d);
    }
    if (daysMask == 0) {
      webServer.send(400, "text/plain", "Select at least one weekday.");
      return;
    }
    cfg.syncDays = daysMask;
  }
  cfg.sleepEnabled = webServer.hasArg("sleep");
  cfg.autoDiscover = webServer.hasArg("autodisc");
  if (mbase.length()) {
    String b = slugify(mbase);
    cfg.mqttBase = (b == "zone" && mbase != "zone") ? String("lywsd02") : b;
  }
  cfg.mqttHost = mh;
  int port = mp.toInt();
  if (port > 0 && port < 65536) cfg.mqttPort = (uint16_t)port;
  cfg.mqttUser = mu;
  if (mpw.length()) cfg.mqttPass = mpw;
  if (!webServer.hasArg("otaprotect")) {
    cfg.otaPass = "";
  } else if (otapw.length()) {
    cfg.otaPass = otapw;
  } else if (cfg.otaPass.length() == 0) {
    webServer.send(400, "text/plain", "Enter an OTA password or uncheck OTA protection.");
    return;
  }

  cfg.clockCount = 0;
  for (int i = 0; i < MAX_CLOCKS; i++) {
    String mac = normalizeMac(webServer.arg("m" + String(i)));
    if (!looksLikeMac(mac)) continue;
    ClockCfg& c = cfg.clocks[cfg.clockCount];
    String lbl = webServer.arg("l" + String(i));
    lbl.trim();
    c.label = lbl.length() ? lbl : String("Clock ") + (cfg.clockCount + 1);
    c.mac = mac;
    c.offset30 = webServer.hasArg("o" + String(i));
    c.unit = (int8_t)webServer.arg("u" + String(i)).toInt();
    cfg.clockCount++;
  }
  saveConfig();

  webServer.send(200, "text/html; charset=utf-8",
                 "<html><body><h3>Configuration saved. Restarting...</h3></body></html>");
  delay(800);
  ESP.restart();
}

static void handlePortalSync() {
  if (!normalMode) {
    webServer.send(409, "text/plain", "portal mode: save and restart first");
    return;
  }
  if (syncBusy) {
    webServer.send(409, "text/plain", "sync already running");
    return;
  }
  if (!cfg.clockCount) {
    webServer.send(409, "text/plain", "no clocks configured");
    return;
  }
  pendingSyncMask |= clocksMaskAll();
  pendingSource = SRC_WEB;
  webServer.send(200, "text/plain", "sync started");
}

static void handlePortalScan() {
  if (syncBusy) {
    webServer.send(503, "application/json", "{\"error\":\"busy\"}");
    return;
  }
  initBle();
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->clearResults();
  NimBLEScanResults res = scan->getResults(BLE_SCAN_MS, false);
  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();
  int count = 0;
  for (int i = 0; i < res.getCount() && count < 60; i++) {
    const NimBLEAdvertisedDevice* d = res.getDevice(i);
    if (!d) continue;
    JsonObject o = arr.add<JsonObject>();
    o["mac"] = d->getAddress().toString();
    o["name"] = d->haveName() ? String(d->getName().c_str()) : String("");
    o["rssi"] = d->getRSSI();
    count++;
  }
  String out;
  serializeJson(doc, out);
  webServer.send(200, "application/json", out);
}

static void drawPortalScreen() {
  auto& d = M5.Display;
  d.startWrite();
  d.fillScreen(TFT_BLACK);
  d.setTextSize(1);
  d.setTextColor(TFT_WHITE, TFT_BLACK);
  d.setCursor(4, 4);  d.println("MODE CONFIG");
  d.setCursor(4, 22); d.printf("AP: %s", apSsid.c_str());
  d.setCursor(4, 38); d.println("http://192.168.4.1");
  d.setCursor(4, 60); d.println("Wi-Fi / MQTT / clocks");
  d.setCursor(4, 82); d.println("BLE scan in the web page");
  d.setCursor(4, 114); d.setTextColor(TFT_YELLOW, TFT_BLACK);
  d.println("Button B 3s = restart");
  d.endWrite();
}

static void runPortal() {
  Serial.println("[PORTAL] starting");
  WiFi.disconnect(true);
  WiFi.mode(WIFI_AP);
  apSsid = String("LYWSD02-") + chipIdSuffix();
  WiFi.softAP(apSsid.c_str());
  delay(300);
  Serial.print("[PORTAL] AP ");
  Serial.println(apSsid);

  dnsServer.start(53, "*", WiFi.softAPIP());
  webServer.on("/", HTTP_GET, handlePortalRoot);
  webServer.on("/save", HTTP_POST, handlePortalSave);
  webServer.on("/scan", HTTP_GET, handlePortalScan);
  webServer.on("/sync", HTTP_POST, handlePortalSync);
  webServer.on("/update", HTTP_POST, handleOtaComplete, handleOtaUpload);
  webServer.on("/status", HTTP_GET, handleStatus);
  webServer.onNotFound([]() {
    String url = String("http://") + WiFi.softAPIP().toString() + "/";
    webServer.sendHeader("Location", url, true);
    webServer.send(302, "text/plain", "");
  });
  webServer.begin();
  drawPortalScreen();

  uint32_t start = millis();
  while (true) {
    dnsServer.processNextRequest();
    webServer.handleClient();
    M5.update();
    if (M5.BtnB.pressedFor(3000)) {
      Serial.println("[PORTAL] manual restart");
      delay(100);
      ESP.restart();
    }
    if (millis() - start > AP_TIMEOUT_MS) {
      Serial.println("[PORTAL] timeout restart");
      ESP.restart();
    }
    delay(2);
  }
}

// ---------------- setup / loop ----------------
void setup() {
  auto m5cfg = M5.config();
#ifdef ARDUINO_M5STICK_C_PLUS2
  // Plus2 : pas d'AXP192, circuit d'alim different -> forcer la carte
  m5cfg.fallback_board = m5gfx::board_t::board_M5StickCPlus2;
#endif
  M5.begin(m5cfg);
  wokeFromTimer = (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER);
  silentWake = wokeFromTimer;  // scheduled wake: stay dark and quiet
  if (!wokeFromTimer) stayAwakeUntilMs = millis() + 600000UL;  // button/reset: 10 min awake
  M5.Display.setRotation(1);
  M5.Display.setBrightness(SCREEN_BRIGHTNESS);
  if (silentWake) {
    screenAwake = false;
    M5.Display.setBrightness(0);
  }
  M5.Display.setTextSize(1);
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setCursor(4, 20);
  M5.Display.println("LYWSD02 boot...");
  Serial.begin(115200);
  delay(150);
  M5.update();

  loadConfig();
  bool portalFlag = takePortalFlag();
  bool holdA = M5.BtnA.isPressed();

  initBle();

  if (portalFlag || holdA || cfg.wifiSsid.length() == 0) {
    runPortal();
    return;
  }

  if (!connectWifi(20000)) {
    setEvent("WiFi failed -> portal");
    delay(1000);
    runPortal();
    return;
  }

  configTzTime(cfg.tz.c_str(), "pool.ntp.org", "time.nist.gov", "fr.pool.ntp.org");
  waitForTime(15000);

  setupMqtt();

  // Web config page also available on the LAN address in normal mode
  normalMode = true;
  webServer.on("/", HTTP_GET, handlePortalRoot);
  webServer.on("/save", HTTP_POST, handlePortalSave);
  webServer.on("/scan", HTTP_GET, handlePortalScan);
  webServer.on("/sync", HTTP_POST, handlePortalSync);
  webServer.on("/update", HTTP_POST, handleOtaComplete, handleOtaUpload);
  webServer.on("/status", HTTP_GET, handleStatus);
  webServer.onNotFound([]() {
    webServer.send(404, "text/plain", "not found");
  });
  webServer.begin();

  setEvent("Ready");
  drawStatusScreen();
  lastActivityMs = millis();
}

void loop() {
  M5.update();

  if (M5.BtnB.pressedFor(3000)) {
    requestPortalAndRestart();
  }
  if (M5.BtnB.wasPressed()) {
    silentWake = false;
    stayAwakeUntilMs = millis() + 600000UL;
    wakeScreen();
  }
  if (M5.BtnA.wasPressed()) {
    silentWake = false;
    stayAwakeUntilMs = millis() + 600000UL;
    wakeScreen();
    pendingSyncMask |= clocksMaskAll();
    pendingSource = SRC_MANUAL;
    setEvent("Manual sync requested");
  }

  time_t now = time(nullptr);
  if (now >= MIN_VALID_EPOCH) {
    if (!bootSynced) {
      bootSynced = true;
      pendingSyncMask |= clocksMaskAll();
      pendingSource = SRC_BOOT;
    }
    struct tm lt;
    localtime_r(&now, &lt);
    uint32_t schedKey = (uint32_t)lt.tm_yday * 1440UL + (uint32_t)lt.tm_hour * 60UL + (uint32_t)lt.tm_min;
    if (matchesSyncDay(lt.tm_wday) && matchesSyncTime(lt.tm_hour, lt.tm_min) && schedKey != lastSchedKey) {
      lastSchedKey = schedKey;
      pendingSyncMask |= clocksMaskAll();
      pendingSource = SRC_DAILY;
      setEvent("Scheduled sync");
    }
  }

  if (WiFi.status() != WL_CONNECTED) {
    static uint32_t lastWifiTry = 0;
    if (millis() - lastWifiTry > 15000) {
      lastWifiTry = millis();
      Serial.println("[WIFI] reconnect...");
      WiFi.reconnect();
    }
  }

  mqttLoop();
  webServer.handleClient();

  if (pendingSyncMask && cfg.clockCount) {
    uint16_t mask = pendingSyncMask;
    pendingSyncMask = 0;
    SyncSource src = pendingSource;
    pendingSource = SRC_NONE;
    runSyncMask(mask, src);
  } else if (pendingSyncMask) {
    pendingSyncMask = 0;
    pendingSource = SRC_NONE;
    wakeScreen();
    setEvent("No clocks configured");
    drawStatusScreen();
    playFailureJingle();
  }

  screenSleepTick();
  drawFrameUpdater();
  maybeEnterDeepSleep();
  delay(10);
}
