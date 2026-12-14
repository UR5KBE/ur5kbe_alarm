/***********************************************************
 * ESP8266 NodeMCU V3 — Проста сигналізація
 * ==================================================
 * 7 зон digital-датчиків (PIR / геркони / кнопки)
 * Buzzer/LED індикація на D0 (GPIO16)
 * Telegram сповіщення
 * Веб-інтерфейс: назви зон, токени, керування станом
 * LittleFS збереження конфігурації (JSON)
 * Режими: Знято / Під охороною / Тривога
 * 
 * Зони: INPUT_PULLUP — норма HIGH, тривога LOW
 * (датчик замикає на GND при спрацюванні)
 ***********************************************************/

#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <LittleFS.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266WebServer.h>
#include <ArduinoJson.h>

// ===================== GPIO =====================
#define ZONE_COUNT 7
// NodeMCU V3 GPIO: D1=5, D2=4, D3=0, D4=2, D5=14, D6=12, D7=13
const int ZONE_PINS[ZONE_COUNT] = {5, 4, 0, 2, 14, 12, 13};
#define BUZZER_PIN 16   // D0 — buzzer / LED індикація

// ===================== СТАНИ =====================
enum AlarmState { DISARMED, ARMED, ALARM };
AlarmState alarmState = ARMED;
String authToken = "";

// ===================== КОНФІГ =====================
struct Config {
  String  ssid;
  String  password;
  String  botToken;
  String  chatId;
  String  zoneNames[ZONE_COUNT];
  int     alarmDelayMs;
  int     sirenMs;
  int     cooldownMs;
};
Config cfg;

// Стани зон
bool zoneTriggered[ZONE_COUNT]    = {false};
bool zoneAlarmSent[ZONE_COUNT]   = {false};
unsigned long zoneTriggerTime[ZONE_COUNT] = {0};
unsigned long alarmCooldown[ZONE_COUNT]  = {0};

// Черга TG повідомлень
#define TG_QUEUE_MAX 5
String tgQueue[TG_QUEUE_MAX];
int tgQueueCount = 0;
bool tgSending = false;
unsigned long tgLastSend = 0;
#define TG_SEND_INTERVAL 2000  // мс між відправками

// Сирена
unsigned long sirenStartTime = 0;
bool sirenActive = false;
bool sirenBlink   = false;
unsigned long sirenBlinkTime = 0;

// Лог
#define LOG_MAX 50
String logLines[LOG_MAX];
int logCount = 0;

// HTTP сервер
ESP8266WebServer server(80);
bool wifiConnected = false;

// Forward declarations
void addLog(const String& msg);
void loadConfig();
void saveConfig();
bool sendTelegram(const String& message);
void sendAlarmNotification(int zone);
void sendStateChange(const String& newState);
void sirenOn();
void sirenOff();
void updateSiren();
void checkZones();
bool checkAuth();
void apiStatus();
void apiGetConfig();
void apiPostConfig();
void apiSetState();
void apiTestTg();
void apiGetLog();
void apiRestart();
void handleIndex();
extern const char INDEX_HTML[];

// ===================== LittleFS =====================
#define CONFIG_FILE "/config.json"

void addLog(const String& msg) {
  unsigned long t = millis();
  long s = t / 1000;
  int mm = (s / 60) % 60;
  int hh = (s / 3600) % 24;
  int ss = s % 60;
  char ts[10];
  sprintf(ts, "%02d:%02d:%02d", hh, mm, ss);
  String line = String(ts) + " " + msg;
  if (logCount < LOG_MAX) {
    logLines[logCount++] = line;
  } else {
    for (int i = 1; i < LOG_MAX; i++) logLines[i - 1] = logLines[i];
    logLines[LOG_MAX - 1] = line;
  }
  Serial.println(line);
}

void loadConfig() {
  cfg.ssid = "Mikrotik";
  cfg.password = "";
  cfg.botToken = "8556590396:AAHG5qvI-4QNrljTT7c4cKeyRP7vG6B-61I";
  cfg.chatId = "356973162";
  cfg.alarmDelayMs = 0;
  cfg.sirenMs = 30000;
  cfg.cooldownMs = 10000;
  String defNames[] = {"D1 Вхідна двері", "D2 Кімната 1", "D3 Кімната 2", "D4 Вікно", "D5 Гараж", "D6 Сарай", "D7 Балкон"};
  for (int i = 0; i < ZONE_COUNT; i++) cfg.zoneNames[i] = defNames[i];

  File f = LittleFS.open(CONFIG_FILE, "r");
  if (!f) { saveConfig(); return; }

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) return;

  if (doc["ssid"].is<const char*>())        cfg.ssid        = doc["ssid"].as<String>();
  if (doc["password"].is<const char*>())    cfg.password    = doc["password"].as<String>();
  if (doc["bot_token"].is<const char*>())   cfg.botToken    = doc["bot_token"].as<String>();
  if (doc["chat_id"].is<const char*>())     cfg.chatId      = doc["chat_id"].as<String>();
  if (doc["alarm_delay"].is<int>())         cfg.alarmDelayMs = doc["alarm_delay"].as<int>();
  if (doc["siren_ms"].is<int>())            cfg.sirenMs     = doc["siren_ms"].as<int>();
  if (doc["cooldown_ms"].is<int>())          cfg.cooldownMs  = doc["cooldown_ms"].as<int>();
  JsonArray zn = doc["zone_names"];
  for (int i = 0; i < ZONE_COUNT && i < zn.size(); i++)
    cfg.zoneNames[i] = zn[i].as<String>();

  addLog("Конфіг завантажено");
}

void saveConfig() {
  JsonDocument doc;
  doc["ssid"]        = cfg.ssid;
  doc["password"]    = cfg.password;
  doc["bot_token"]   = cfg.botToken;
  doc["chat_id"]     = cfg.chatId;
  doc["alarm_delay"] = cfg.alarmDelayMs;
  doc["siren_ms"]    = cfg.sirenMs;
  doc["cooldown_ms"] = cfg.cooldownMs;
  JsonArray zn = doc["zone_names"].to<JsonArray>();
  for (int i = 0; i < ZONE_COUNT; i++) zn.add(cfg.zoneNames[i]);

  File f = LittleFS.open(CONFIG_FILE, "w");
  if (f) { serializeJsonPretty(doc, f); f.close(); }
  addLog("Конфіг збережено");
}

// ===================== TELEGRAM =====================

bool tgSendOnce(const String& message) {
  // Одноразова спроба відправки — без повторів
  if (WiFi.status() != WL_CONNECTED) {
    addLog("TG: немає WiFi");
    return false;
  }
  if (cfg.botToken.length() < 10 || cfg.chatId.length() < 3) {
    addLog("TG: токен/Chat ID не налаштовано");
    return false;
  }

  uint32_t freeHeap = ESP.getFreeHeap();
  addLog("TG: heap=" + String(freeHeap) + " з'єднання...");
  yield();

  if (freeHeap < 12000) {
    addLog("TG: мало пам'яті (" + String(freeHeap) + ")");
    return false;
  }

  WiFiClientSecure client;
  client.setInsecure();
  client.setBufferSizes(512, 512);
  client.setTimeout(8000);

  if (!client.connect("api.telegram.org", 443)) {
    addLog("TG: не вдалося з'єднатися");
    client.stop();
    return false;
  }
  yield();

  // JSON з parse_mode=HTML
  JsonDocument doc;
  doc["chat_id"] = cfg.chatId;
  doc["text"] = message;
  doc["parse_mode"] = "HTML";
  String jsonBody;
  serializeJson(doc, jsonBody);

  String req = "POST /bot" + cfg.botToken + "/sendMessage HTTP/1.1\r\n";
  req += "Host: api.telegram.org\r\n";
  req += "Content-Type: application/json\r\n";
  req += "Content-Length: " + String(jsonBody.length()) + "\r\n";
  req += "Connection: close\r\n\r\n";
  req += jsonBody;

  client.print(req);
  yield();

  // Читаємо рядок статусу HTTP
  String statusLine = client.readStringUntil('\n');
  int code = 0;
  if (statusLine.length() >= 12) {
    code = statusLine.substring(9, 12).toInt();
  }

  // Чекаємо залишок відповіді (обмежено)
  unsigned long t = millis();
  while (client.connected() && millis() - t < 3000) {
    while (client.available()) { client.read(); yield(); }
    delay(10);
  }
  client.stop();
  delay(200);  // Дати BearSSL час звільнити пам'ять
  yield();

  freeHeap = ESP.getFreeHeap();
  if (code == 200) {
    addLog("TG: відправлено (heap=" + String(freeHeap) + ")");
    return true;
  }
  addLog("TG: помилка " + String(code) + " heap=" + String(freeHeap));
  return false;
}

bool sendTelegram(const String& message) {
  // Спроба 1
  if (tgSendOnce(message)) return true;
  addLog("TG: повторна спроба через 1с...");
  delay(1000); yield();
  // Спроба 2
  if (tgSendOnce(message)) return true;
  addLog("TG: повторна спроба через 3с...");
  delay(3000); yield();
  // Спроба 3
  return tgSendOnce(message);
}

void tgEnqueue(const String& msg) {
  if (tgQueueCount < TG_QUEUE_MAX) {
    tgQueue[tgQueueCount++] = msg;
  } else {
    addLog("TG: черга переповнена!");
  }
}

void sendAlarmNotification(int zone) {
  // Перевіряємо кулдаун ТІЛЬКИ для TG, сирена і стан завжди спрацьовують
  bool canSendTG = !(alarmCooldown[zone] > 0 && millis() - alarmCooldown[zone] < (unsigned long)cfg.cooldownMs);
  if (canSendTG) {
    String msg = "\xF0\x9F\x9A\xA8 <b>ТРИВОГА!</b>\n";
    msg += "\xF0\x9F\x93\x8D Зона: <b>" + cfg.zoneNames[zone] + "</b>\n";
    msg += "\xF0\x9F\x94\xB5 GPIO: " + String(ZONE_PINS[zone]) + " (D" + String(zone+1) + ")\n";
    unsigned long t = millis() / 1000;
    msg += "\xF0\x9F\x95\x90 Up: " + String(t / 3600) + "h" + String((t % 3600) / 60) + "m\n";
    msg += "\xF0\x9F\x92\xBE Heap: " + String(ESP.getFreeHeap()) + "b";
    tgEnqueue(msg);
    alarmCooldown[zone] = millis();
  } else {
    addLog("Зона " + String(zone+1) + " TG кулдаун");
  }
}

void sendStateChange(const String& newState) {
  String msg = "\xF0\x9F\x94\x94 Сигналізація: <b>" + newState + "</b>\n";
  sendTelegram(msg);
}

// ===================== СИРЕНА =====================

void sirenOn() {
  sirenActive = true;
  sirenStartTime = millis();
  addLog("Сирена УВІМКНЕНА");
}

void sirenOff() {
  if (!sirenActive) return;
  sirenActive = false;
  sirenBlink = false;
  digitalWrite(BUZZER_PIN, LOW);
  addLog("Сирена ВИМКНЕНА");
}

void updateSiren() {
  if (!sirenActive) return;
  if (millis() - sirenStartTime > (unsigned long)cfg.sirenMs) {
    sirenOff();
    bool allClear = true;
    for (int i = 0; i < ZONE_COUNT; i++)
      if (digitalRead(ZONE_PINS[i]) == LOW) { allClear = false; break; }
    if (allClear && alarmState == ALARM) {
      alarmState = ARMED;
      addLog("Всі зони нормальні -> ARMED");
      for (int i = 0; i < ZONE_COUNT; i++) {
        zoneTriggered[i] = false;
      }
    }
    return;
  }
  if (millis() - sirenBlinkTime > 250) {
    sirenBlinkTime = millis();
    sirenBlink = !sirenBlink;
    digitalWrite(BUZZER_PIN, sirenBlink ? HIGH : LOW);
  }
}

// ===================== ЗОНИ =====================
// INPUT_PULLUP: норма = HIGH, тривога = LOW (датчик замикає на GND)

void checkZones() {
  if (alarmState == DISARMED) return;  // Перевіряємо і в ARMED, і в ALARM
  for (int i = 0; i < ZONE_COUNT; i++) {
    bool st = digitalRead(ZONE_PINS[i]);
    // Зона щойно спрацювала (перехід HIGH -> LOW)
    if (st == LOW && !zoneTriggered[i]) {
      zoneTriggered[i] = true;
      zoneTriggerTime[i] = millis();
      // Перша тривога — перехід в стан ALARM
      if (alarmState != ALARM) {
        alarmState = ALARM;
        addLog("!!! ТРИВОГА Зона " + String(i + 1) + " (" + cfg.zoneNames[i] + ") !!!");
      } else {
        addLog("!!! +ТРИВОГА Зона " + String(i + 1) + " (" + cfg.zoneNames[i] + ") !!!");
      }
      sirenOn();  // Перезапуск таймера сирени при кожному спрацьовуванні
      sendAlarmNotification(i);  // TG з кулдауном всередині
    }
    // Зона повернулась в норму (LOW -> HIGH) — дозволяємо повторне спрацьовування
    if (st == HIGH && zoneTriggered[i]) {
      zoneTriggered[i] = false;
    }
  }
}

// ===================== WEB API =====================

bool checkAuth() {
  if (server.hasArg("token") && server.arg("token") == authToken) return true;
  server.send(403, "application/json", "{\"error\":\"Невірний токен\"}");
  return false;
}

void apiStatus() {
  JsonDocument doc;
  doc["state"]  = alarmState == DISARMED ? "disarmed" : (alarmState == ARMED ? "armed" : "alarm");
  doc["token"]  = authToken;
  doc["ip"]     = WiFi.localIP().toString();
  doc["rssi"]   = WiFi.RSSI();
  doc["tg_ok"]  = (cfg.botToken.length() > 10 && cfg.chatId.length() > 3);
  unsigned long t = millis() / 1000;
  doc["uptime"] = String(t / 3600) + "h " + String((t % 3600) / 60) + "m " + String(t % 60) + "s";
  JsonArray zones = doc["zones"].to<JsonArray>();
  for (int i = 0; i < ZONE_COUNT; i++) {
    JsonObject z = zones.add<JsonObject>();
    z["name"]      = cfg.zoneNames[i];
    z["pin"]       = ZONE_PINS[i];
    z["triggered"] = digitalRead(ZONE_PINS[i]) == LOW;  // LOW = triggered
  }
  String out;
  serializeJson(doc, out);
  server.send(200, "application/json", out);
}

void apiGetConfig() {
  if (!checkAuth()) return;
  JsonDocument doc;
  doc["ssid"]         = cfg.ssid;
  doc["password"]     = cfg.password;
  doc["bot_token"]    = cfg.botToken;
  doc["chat_id"]      = cfg.chatId;
  doc["alarm_delay"]  = cfg.alarmDelayMs;
  doc["siren_ms"]     = cfg.sirenMs;
  doc["cooldown_ms"]  = cfg.cooldownMs;
  JsonArray zn = doc["zone_names"].to<JsonArray>();
  for (int i = 0; i < ZONE_COUNT; i++) zn.add(cfg.zoneNames[i]);
  JsonArray zp = doc["zone_pins"].to<JsonArray>();
  for (int i = 0; i < ZONE_COUNT; i++) zp.add(ZONE_PINS[i]);
  String out;
  serializeJson(doc, out);
  server.send(200, "application/json", out);
}

void apiPostConfig() {
  if (!checkAuth()) return;
  // Все приходить як JSON у тілі запиту
  JsonDocument req;
  DeserializationError err = deserializeJson(req, server.arg("plain"));
  if (!err) {
    // Не перезаписувати ssid порожнім значенням
    if (req["ssid"].is<const char*>()) {
      String s = req["ssid"].as<String>();
      if (s.length() > 0) cfg.ssid = s;
    }
    if (req["password"].is<const char*>())     cfg.password     = req["password"].as<String>();
    // Не перезаписувати токен/chat_id порожніми значеннями
    if (req["bot_token"].is<const char*>()) {
      String bt = req["bot_token"].as<String>();
      if (bt.length() > 10) cfg.botToken = bt;
    }
    if (req["chat_id"].is<const char*>()) {
      String ci = req["chat_id"].as<String>();
      if (ci.length() > 2) cfg.chatId = ci;
    }
    if (req["alarm_delay"].is<int>())           cfg.alarmDelayMs = req["alarm_delay"].as<int>();
    if (req["siren_ms"].is<int>())              cfg.sirenMs      = req["siren_ms"].as<int>();
    if (req["cooldown_ms"].is<int>())            cfg.cooldownMs   = req["cooldown_ms"].as<int>();
    // Зберегти назви зон (навіть якщо деякі порожні — юзер так вирішив)
    if (req["zone_names"].is<JsonArray>()) {
      JsonArray zn = req["zone_names"].as<JsonArray>();
      for (int i = 0; i < ZONE_COUNT && i < zn.size(); i++) {
        String v = zn[i].as<String>();
        if (v.length() > 0) cfg.zoneNames[i] = v;  // не затирати порожнім
      }
    }
  }
  saveConfig();
  server.send(200, "application/json", "{\"ok\":true,\"saved\":true}");
}

void apiSetState() {
  if (!checkAuth()) return;
  String ns = server.arg("state");
  if (ns == "armed" && alarmState == DISARMED) {
    alarmState = ARMED;
    for (int i = 0; i < ZONE_COUNT; i++) {
      zoneTriggered[i] = false;
    }
    addLog("Охорона ВКЛЮЧЕНА");
    sendStateChange("\xF0\x9F\x9F\xA2 ПІД ОХОРОНОЮ");
  } else if (ns == "disarmed" && alarmState != DISARMED) {
    sirenOff();
    alarmState = DISARMED;
    for (int i = 0; i < ZONE_COUNT; i++) {
      zoneTriggered[i] = false;
    }
    addLog("Охорона ЗНЯТА");
    sendStateChange("\xE2\x9D\x8C ЗНЯТО З ОХОРОНИ");
  }
  server.send(200, "application/json", "{\"ok\":true}");
}

void apiTestTg() {
  if (!checkAuth()) return;
  String bt = server.arg("bot_token");
  String ci = server.arg("chat_id");
  String oldT = cfg.botToken, oldC = cfg.chatId;
  if (bt.length() > 5) cfg.botToken = bt;
  if (ci.length() > 2) cfg.chatId = ci;
  bool ok = sendTelegram("\xE2\x9C\x85 <b>Тест сигналізації ESP8266</b>\nПовідомлення доставлено!");
  cfg.botToken = oldT;
  cfg.chatId = oldC;
  server.send(200, "application/json", ok ? "{\"ok\":true}" : "{\"error\":\"Помилка відправки\"}");
}

void apiGetLog() {
  String html = "";
  for (int i = 0; i < logCount; i++) {
    html += "<div class=\"log-line\">" + logLines[i] + "</div>";
  }
  server.send(200, "text/html", html);
}

void apiRestart() {
  if (!checkAuth()) return;
  server.send(200, "application/json", "{\"ok\":true}");
  delay(500);
  ESP.restart();
}

void handleIndex() {
  server.send_P(200, "text/html", INDEX_HTML);
}

// ===================== HTML =====================

const char INDEX_HTML[] PROGMEM = R"rawliteral(<!DOCTYPE html><html lang="uk"><head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Сигналізація ESP8266</title>
<style>
*{margin:0;padding:0;box-sizing:border-box}
body{font-family:Segoe UI,system-ui,sans-serif;background:#0d1117;color:#c9d1d9;min-height:100vh}
.hdr{background:#161b22;padding:14px 20px;display:flex;align-items:center;justify-content:space-between;border-bottom:1px solid #30363d;position:sticky;top:0;z-index:10}
.hdr h1{font-size:18px;color:#f0883e}
.badge{padding:7px 16px;border-radius:20px;font-weight:700;font-size:13px;cursor:pointer;border:none;color:#fff;transition:.3s}
.badge.disarmed{background:#238636}.badge.armed{background:#d29922}.badge.alarm{background:#da363f;animation:blink .5s infinite}
@keyframes blink{50%{opacity:.3}}
.wrap{max-width:860px;margin:16px auto;padding:0 12px}
.card{background:#161b22;border:1px solid #30363d;border-radius:10px;padding:18px;margin-bottom:14px}
.card h2{font-size:14px;margin-bottom:12px;color:#58a6ff;border-bottom:1px solid #30363d;padding-bottom:8px;text-transform:uppercase;letter-spacing:.5px}
.grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(150px,1fr));gap:8px}
.z{background:#0d1117;border:2px solid #30363d;border-radius:8px;padding:12px 8px;text-align:center;transition:.3s}
.z.ok{border-color:#238636}.z.trig{border-color:#da363f;background:#1c0a0a}
.z b{display:block;font-size:13px;margin-bottom:4px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.z .ico{font-size:24px}.z .pin{font-size:10px;color:#484f58;margin-top:2px}
.fg{margin-bottom:10px}.fg label{display:block;font-size:12px;color:#8b949e;margin-bottom:3px}
.fg input{width:100%;padding:9px 11px;border-radius:6px;border:1px solid #30363d;background:#0d1117;color:#c9d1d9;font-size:13px}
.fg input:focus{outline:none;border-color:#f0883e}
.btn{padding:9px 20px;border:none;border-radius:6px;font-size:13px;font-weight:600;cursor:pointer;color:#fff;transition:.15s}
.btn-r{background:#da363f}.btn-r:hover{background:#b62324}
.btn-g{background:#238636}.btn-g:hover{background:#196c2e}
.btn-o{background:#d29922}.btn-o:hover{background:#b07d1a}
.btn-b{background:#1f6feb}.btn-b:hover{background:#1158c7}
.brow{display:flex;gap:8px;margin-top:12px;flex-wrap:wrap}
.tabs{display:flex;gap:6px;margin-bottom:14px}
.tab{padding:7px 14px;border-radius:6px;background:#0d1117;cursor:pointer;font-size:12px;font-weight:600;border:1px solid #30363d;color:#8b949e;transition:.2s}
.tab.on{background:#f0883e;color:#fff;border-color:#f0883e}
.tc{display:none}.tc.on{display:block}
.toast{position:fixed;top:16px;right:16px;padding:11px 18px;border-radius:8px;color:#fff;font-weight:600;font-size:13px;z-index:999;transform:translateX(420px);transition:.35s}
.toast.show{transform:translateX(0)}.toast.ok{background:#238636}.toast.err{background:#da363f}
.log{max-height:140px;overflow-y:auto;background:#0d1117;border-radius:6px;padding:8px;font-family:monospace;font-size:11px;line-height:1.6}
.log div{border-bottom:1px solid #161b22;padding:1px 0}
.ir{display:flex;justify-content:space-between;padding:5px 0;font-size:12px;border-bottom:1px solid #161b22}
.ir:last-child{border:none}.il{color:#8b949e}.iv{color:#c9d1d9;font-weight:500}
</style></head><body>
<div class="hdr">
  <h1>&#x1F6A8; Сигналізація ESP8266</h1>
  <div id="badge" class="badge disarmed" onclick="toggle()">&#x274C; Знято</div>
</div>
<div class="wrap">
  <div class="card"><h2>&#x1F4CD; Зони</h2><div class="grid" id="zones"></div></div>
  <div class="card"><h2>&#x1F4CA; Статус</h2><div id="info"></div></div>
  <div class="card"><h2>&#x1F4DD; Лог</h2><div class="log" id="log">...</div></div>
  <div class="card">
    <h2>&#x2699;&#xFE0F; Налаштування</h2>
    <div class="tabs">
      <button class="tab on" onclick="stab(this,'t-wifi')">WiFi</button>
      <button class="tab" onclick="stab(this,'t-tg')">Telegram</button>
      <button class="tab" onclick="stab(this,'t-zones')">Зони</button>
      <button class="tab" onclick="stab(this,'t-time')">Таймінги</button>
    </div>
    <div id="t-wifi" class="tc on">
      <div class="fg"><label>SSID</label><input id="cSSID"></div>
      <div class="fg"><label>Пароль</label><input type="password" id="cPass"></div>
    </div>
    <div id="t-tg" class="tc">
      <div class="fg"><label>Bot Token</label><input id="cBT"></div>
      <div class="fg"><label>Chat ID</label><input id="cCI"></div>
      <div class="brow"><button class="btn btn-o" onclick="testTG()">&#x1F514; Тест</button></div>
    </div>
    <div id="t-zones" class="tc"><div id="zInputs"></div></div>
    <div id="t-time" class="tc">
      <div class="fg"><label>Затримка тривоги (мс)</label><input type="number" id="cDelay"></div>
      <div class="fg"><label>Час сирени (мс)</label><input type="number" id="cSiren"></div>
      <div class="fg"><label>Кулдаун TG (мс)</label><input type="number" id="cCool"></div>
    </div>
    <div class="brow">
      <button class="btn btn-r" onclick="save()">&#x1F4BE; Зберегти</button>
      <button class="btn btn-g" onclick="restart()">&#x1F504; Рестарт</button>
    </div>
  </div>
</div>
<div id="toast" class="toast"></div>
<script>
var tk='',st='',cfgLoaded=false;
function $(id){return document.getElementById(id)}
function load(){
  fetch('/api/status').then(function(r){return r.json()}).then(function(d){
    st=d.state;tk=d.token;ub();rz(d.zones);ri(d);
    if(!cfgLoaded){cfgLoaded=true;loadCfg();}
    loadLog();
  }).catch(function(){setTimeout(load,2000)});
}
function loadCfg(){
  if(!tk){setTimeout(loadCfg,500);return;}
  fetch('/api/config?token='+tk).then(function(r){return r.json()}).then(function(d){
    if(d.error){toast(d.error,'err');return}
    $('cSSID').value=d.ssid||'';$('cPass').value=d.password||'';
    $('cBT').value=d.bot_token||'';$('cCI').value=d.chat_id||'';
    $('cDelay').value=d.alarm_delay||5000;
    $('cSiren').value=d.siren_ms||30000;
    $('cCool').value=d.cooldown_ms||60000;
    var h='';
    for(var i=0;i<d.zone_names.length;i++)
      h+='<div class="fg"><label>Зона '+(i+1)+' (D'+(i+1)+' / GPIO '+d.zone_pins[i]+')</label><input id="zn'+i+'" value="'+d.zone_names[i]+'"></div>';
    $('zInputs').innerHTML=h;
  });
}
function loadLog(){fetch('/api/log').then(function(r){return r.text()}).then(function(t){
  var el=$('log');el.innerHTML=t||'Порожньо';el.scrollTop=el.scrollHeight;
});}
function rz(z){
  var h='';
  for(var i=0;i<z.length;i++){
    var c=z[i].triggered?'z trig':'z ok';
    h+='<div class="'+c+'"><b>'+z[i].name+'</b><div class="ico">'+(z[i].triggered?'&#x1F534;':'&#x2705;')+'</div><div class="pin">D'+(i+1)+' / GPIO '+z[i].pin+'</div></div>';
  }
  $('zones').innerHTML=h;
}
function ri(d){
  var sn={disarmed:'&#x274C; Знято',armed:'&#x1F7E2; Під охороною',alarm:'&#x1F6A8; ТРИВОГА!'};
  var h='';
  h+='<div class="ir"><span class="il">Стан</span><span class="iv">'+sn[d.state]+'</span></div>';
  h+='<div class="ir"><span class="il">IP</span><span class="iv">'+d.ip+'</span></div>';
  h+='<div class="ir"><span class="il">WiFi RSSI</span><span class="iv">'+d.rssi+' dBm</span></div>';
  h+='<div class="ir"><span class="il">Uptime</span><span class="iv">'+d.uptime+'</span></div>';
  h+='<div class="ir"><span class="il">Telegram</span><span class="iv">'+(d.tg_ok?'&#x2705;':'&#x274C;')+'</span></div>';
  $('info').innerHTML=h;
}
function ub(){
  var b=$('badge');b.className='badge '+st;
  var n={disarmed:'&#x274C; Знято',armed:'&#x1F7E2; Охорона',alarm:'&#x1F6A8; ТРИВОГА!'};
  b.innerHTML=n[st]||st;
}
function toggle(){
  var ns=st==='disarmed'?'armed':'disarmed';
  fetch('/api/state?token='+tk+'&state='+ns).then(function(r){return r.json()}).then(function(d){
    if(d.ok){st=ns;ub();toast('Стан: '+ns,'ok');loadLog()}
    else toast(d.error||'Помилка','err');
  });
}
function save(){
  var d={token:tk,
    ssid:$('cSSID').value,password:$('cPass').value,
    bot_token:$('cBT').value,chat_id:$('cCI').value,
    alarm_delay:parseInt($('cDelay').value)||5000,
    siren_ms:parseInt($('cSiren').value)||30000,
    cooldown_ms:parseInt($('cCool').value)||60000,
    zone_names:[]};
  for(var i=0;i<7;i++){var e=$('zn'+i);d.zone_names.push(e?e.value:'')}
  fetch('/api/config?token='+tk,{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(d)})
  .then(function(r){return r.json()}).then(function(r){
    toast(r.ok?'&#x2705; Збережено!':(r.error||'Помилка'),r.ok?'ok':'err');
  });
}
function testTG(){
  var bt=$('cBT').value,ci=$('cCI').value;
  if(!bt||!ci){toast('Вкажіть токен та Chat ID','err');return}
  fetch('/api/test_tg?token='+tk+'&bot_token='+encodeURIComponent(bt)+'&chat_id='+encodeURIComponent(ci))
  .then(function(r){return r.json()}).then(function(r){
    toast(r.ok?'&#x2705; Повідомлення доставлено!':(r.error||'Помилка'),r.ok?'ok':'err');
  });
}
function restart(){if(confirm('Перезавантажити ESP8266?'))fetch('/api/restart?token='+tk).then(function(){toast('Перезавантаження...','ok')})}
function stab(el,id){
  var tabs=document.querySelectorAll('.tab'),tcs=document.querySelectorAll('.tc');
  for(var i=0;i<tabs.length;i++)tabs[i].classList.remove('on');
  for(var i=0;i<tcs.length;i++)tcs[i].classList.remove('on');
  el.classList.add('on');$(id).classList.add('on');
}
function toast(m,t){
  var e=$('toast');e.textContent=m;e.className='toast '+t+' show';
  setTimeout(function(){e.classList.remove('show')},3000);
}
load();
setInterval(load,3000);
</script></body></html>
)rawliteral";

// ===================== SETUP =====================

void setup() {
  Serial.begin(115200);
  delay(500);

  authToken = "esp_" + String(ESP.getChipId(), HEX);

  // GPIO — INPUT_PULLUP для всіх зон
  for (int i = 0; i < ZONE_COUNT; i++) {
    pinMode(ZONE_PINS[i], INPUT_PULLUP);
  }
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);

  // LittleFS — форматуємо при проблемах щоб очистити старий конфіг
  LittleFS.begin();
  File test = LittleFS.open(CONFIG_FILE, "r");
  if (test) {
    test.close();
  } else {
    LittleFS.format();
    LittleFS.begin();
  }
  loadConfig();
  // Якщо ssid пустий — відновити дефолти (стара прошивка могла затерти)
  // Примусово форматувати LittleFS якщо конфіг зіпсований (пустий ssid або токен)
  bool needDefaults = (cfg.ssid.length() == 0 || cfg.botToken.length() < 10 || cfg.chatId.length() < 3);
  if (needDefaults) {
    cfg.ssid = "Mikrotik";
    cfg.password = "";
    cfg.botToken = "8556590396:AAHG5qvI-4QNrljTT7c4cKeyRP7vG6B-61I";
    cfg.chatId = "356973162";
    cfg.alarmDelayMs = 0;
    cfg.sirenMs = 30000;
    cfg.cooldownMs = 10000;
    String defNames[] = {"D1 Вхідна двері", "D2 Кімната 1", "D3 Кімната 2", "D4 Вікно", "D5 Гараж", "D6 Сарай", "D7 Балкон"};
    for (int i = 0; i < ZONE_COUNT; i++) cfg.zoneNames[i] = defNames[i];
    saveConfig();
    addLog("Конфіг відновлено (дефолти)");
  }

  // Міграція: оновити кулдаун зі старого 60с на новий 10с
  if (cfg.cooldownMs >= 60000) {
    cfg.cooldownMs = 10000;
    saveConfig();
    addLog("Кулдаун оновлено: 10с");
  }

  // WiFi
  WiFi.mode(WIFI_AP_STA);
  if (cfg.ssid.length() > 0) {
    if (cfg.password.length() > 0)
      WiFi.begin(cfg.ssid.c_str(), cfg.password.c_str());
    else
      WiFi.begin(cfg.ssid.c_str());  // відкрита мережа без паролю
    int tries = 0;
    while (WiFi.status() != WL_CONNECTED && tries < 40) {
      delay(500); Serial.print("."); tries++;
    }
    if (WiFi.status() == WL_CONNECTED) {
      wifiConnected = true;
      Serial.println("");
      Serial.print("IP: ");
      Serial.println(WiFi.localIP());
      addLog("WiFi підключено: " + WiFi.localIP().toString());
    } else {
      addLog("WiFi НЕ підключено");
    }
  }

  // AP fallback
  String apName = "Alarm_" + String(ESP.getChipId(), HEX);
  apName.toUpperCase();
  WiFi.softAP(apName.c_str(), "12345678");
  addLog("AP: " + apName);

  // Web
  server.on("/", handleIndex);
  server.on("/api/status", apiStatus);
  server.on("/api/config", HTTP_GET, apiGetConfig);
  server.on("/api/config", HTTP_POST, apiPostConfig);
  server.on("/api/state", apiSetState);
  server.on("/api/test_tg", apiTestTg);
  server.on("/api/log", apiGetLog);
  server.on("/api/restart", apiRestart);
  server.begin();
  addLog("Web сервер запущено");
  addLog("Токен: " + authToken);

  sendTelegram("\xF0\x9F\x94\x94 <b>Сигналізація ESP8266 запущена</b>\nIP: " + WiFi.localIP().toString() + "\nAP: " + apName);
}

// ===================== LOOP =====================

void loop() {
  server.handleClient();
  checkZones();
  updateSiren();

  // Неблокуюча відправка TG з черги
  if (tgQueueCount > 0 && !tgSending && millis() - tgLastSend > TG_SEND_INTERVAL) {
    tgSending = true;
    String msg = tgQueue[0];
    // Зсунути чергу
    for (int i = 1; i < tgQueueCount; i++) tgQueue[i-1] = tgQueue[i];
    tgQueueCount--;
    // Пропустити порожні маркери
    if (msg.length() == 0) {
      tgSending = false;
    } else {
      sendTelegram(msg);
      tgLastSend = millis();
      tgSending = false;
    }
  }

  if (!sirenActive) {
    if (alarmState == ARMED) {
      if (millis() % 2000 < 1000) digitalWrite(BUZZER_PIN, HIGH);
      else digitalWrite(BUZZER_PIN, LOW);
    } else {
      digitalWrite(BUZZER_PIN, LOW);
    }
  }
}
