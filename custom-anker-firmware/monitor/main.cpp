
// Anker 757 PowerHouse (1229Wh) monitoring firmware for ESP32-S3-Zero
//
// Station 5-pin header: station TX -> GPIO1 (115200 8N1 plain-text BMS log),
// station RX -> GPIO2 (input unless TX is explicitly enabled; disabled at every boot),
// WIFI CTR1/CTR2 -> GPIO4/5 (always high-impedance inputs).
// Publishes to Home Assistant via MQTT discovery and serves a local dashboard.
// Wi-Fi / MQTT settings are entered through the "Anker757-Setup" captive portal.

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <Update.h>
#include <DNSServer.h>
#include <errno.h>
#include <esp_wifi.h>
#include <esp_arduino_version.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <driver/gpio.h>

static const char *FW_VERSION = "1.4.1";

// ---------------- pins ----------------
static const int PIN_STATION_TX = 1;   // ESP32 RX <- station TX
static const int PIN_STATION_RX = 2;   // station RX <- ESP32 TX, only when enabled
static const int PIN_CTR1 = 4;
static const int PIN_CTR2 = 5;
static const int PIN_BOOT = 0;
static const int PIN_LED = 21;         // WS2812

static const uint32_t STALE_MS = 10000;
static const int CURR_MEANINGFUL_MA = 50;
static const char *AP_NAME = "Anker757-Setup";
static const char *MDNS_NAME = "anker757";
// Reduced TX power helps small ESP32-S3 boards with weak chip antennas.
// Override with a PlatformIO build flag, e.g. -DANKER_WIFI_TX_POWER=WIFI_POWER_11dBm
#ifndef ANKER_WIFI_TX_POWER
#define ANKER_WIFI_TX_POWER WIFI_POWER_8_5dBm
#endif
static const char *WIFI_DIAG_SSID = "HANOSSID";

// ---------------- config ----------------
Preferences prefs;
char cfgMqttHost[65] = "";
char cfgMqttPort[7] = "1883";
char cfgMqttUser[65] = "";
char cfgMqttPass[65] = "";
char cfgDevName[33] = "anker757";
bool forcePortal = false;
bool portalRequested = false;
bool portalParamsSaved = false;
bool portalWifiAttempted = false;

WiFiManager wm;
WiFiManagerParameter pHead("<h3>MQTT (Home Assistant)</h3>");
WiFiManagerParameter pHost("mqtt_host", "MQTT broker host / IP", "", 64);
WiFiManagerParameter pPort("mqtt_port", "MQTT port", "1883", 6);
WiFiManagerParameter pUser("mqtt_user", "MQTT user (optional)", "", 64);
WiFiManagerParameter pPass("mqtt_pass", "MQTT password (optional)", "", 64, "type='password'");
WiFiManagerParameter pName("dev_name", "Device / topic name", "anker757", 32);

String topicBase, topicState, topicAvail, topicCmd;
String chipId;
const char *mqttStateText();

// ---------------- station state ----------------
struct ErrorEntry {
  long code = 0, detail = 0;
  uint32_t uptime = 0;
};
static const int ERR_N = 10;

struct ExtraState {
  bool haveInvTemp = false, haveInvStatus = false, haveEvent = false, haveCar = false;
  long invTemp[3] = {0, 0, 0};
  char invStatus[64] = "";
  uint32_t invCode[4] = {0, 0, 0, 0};
  long eventNum = 0;          // legacy: printed digits read as decimal (unchanged since v1.x)
  uint32_t eventSysSta = 0;   // v1.3.0: SysEvent=%0x is hex and is a SysSta snapshot
  char eventTag[97] = "";
  uint32_t eventUptime = 0, eventCount = 0;
  long carVout = 0;
  bool haveInvOtp = false;
  int invOtp = 0;             // "inv OTP:%d" (0/1) = invStatusCode word0 & 0x80 = SysSta bit 26
  uint32_t errorCount = 0;
  ErrorEntry errors[ERR_N];
  int errHead = 0, errCount = 0;
};
ExtraState ex;

struct Station {
  bool haveFull = false, haveRemain = false, haveSoc = false, haveSoc2 = false;
  bool haveVolt = false, haveCurr = false, haveSys = false, haveSysNum = false;
  bool haveChg = false, haveDis = false, haveBatt = false;
  bool haveMinT = false, haveMaxT = false, haveMos = false;
  bool haveCellMax = false, haveCellMin = false;
  long cellMax = 0, cellMin = 0;
  long fullCap = 0, remainCap = 0;
  int soc = 0, soc2 = 0;
  long packMv = 0, currMa = 0;
  uint32_t sysSta = 0;
  long sysNum = 0;
  int bmsChg = 0, bmsDis = 0;
  char battery[24] = "";
  int minT = 0, maxT = 0, mos = 0;
  bool haveT[5] = {false, false, false, false, false};
  int t[5] = {0, 0, 0, 0, 0};
  bool haveNtc[9] = {false};
  int ntc[9] = {0};
  int ntcFlag[9] = {0};
};
Station st;

uint32_t lastValidMs = 0;
uint32_t lastAnyMs = 0;
uint32_t validLines = 0, unknownLines = 0, totalLines = 0, cycles = 0;
bool cycleDirty = false;
uint32_t lastCycleKey = 0;  // unused placeholder

static const int RAW_N = 50;
String rawLog[RAW_N];
int rawHead = 0, rawCount = 0;
static const int UNK_N = 20;
String unkLog[UNK_N];
int unkHead = 0, unkCount = 0;

String lineBuf;
bool lineOverflow = false;

bool dataStale() {
  return lastValidMs == 0 || (millis() - lastValidMs) > STALE_MS;
}

void pushRing(String *ring, int n, int &head, int &count, const String &s) {
  ring[head] = s;
  head = (head + 1) % n;
  if (count < n) count++;
}

// ---------------- helpers ----------------
String jsonEscape(const String &in) {
  String o;
  o.reserve(in.length() + 8);
  for (size_t i = 0; i < in.length(); i++) {
    unsigned char c = (unsigned char)in[i];
    if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
    else if (c == '\n') o += "\\n";
    else if (c == '\r') o += "\\r";
    else if (c == '\t') o += "\\t";
    else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
    else if (c >= 0x80) o += '?';   // GB2312 remnants etc.
    else o += (char)c;
  }
  return o;
}

// strip CR and non-printable / non-ascii, trim
String cleanLine(const String &in) {
  String o;
  for (size_t i = 0; i < in.length(); i++) {
    unsigned char c = (unsigned char)in[i];
    if (c == '\r') continue;
    if (c >= 0x80) continue;          // drop GB2312 "℃" (A1 E6) and noise
    if (c < 0x20 && c != '\t') continue;
    o += (char)c;
  }
  o.trim();
  return o;
}

String stamp() {
  char b[16];
  uint32_t s = millis() / 1000;
  snprintf(b, sizeof b, "%lu:%02lu:%02lu", (unsigned long)(s / 3600), (unsigned long)((s / 60) % 60), (unsigned long)(s % 60));
  return String(b);
}

// parse leading signed integer at s, return false if none; advances idx
bool parseInt(const char *s, long &out) {
  while (*s == ' ' || *s == '\t' || *s == '=' || *s == ':') s++;
  bool neg = false;
  if (*s == '-') { neg = true; s++; }
  else if (*s == '+') s++;
  if (!isdigit((unsigned char)*s)) return false;
  long v = 0;
  while (isdigit((unsigned char)*s)) { v = v * 10 + (*s - '0'); s++; }
  out = neg ? -v : v;
  return true;
}

const char *afterKey(const String &l, const char *key) {
  if (!l.startsWith(key)) return nullptr;
  return l.c_str() + strlen(key);
}

void skipSpace(const char *&p) {
  while (*p == ' ' || *p == '\t') p++;
}
bool strictDec(const char *&p, long &out) {
  skipSpace(p);
  const char *q = p;
  if (*q == '-' || *q == '+') q++;
  if (!isdigit((unsigned char)*q)) return false;
  errno = 0;
  char *end = nullptr;
  long v = strtol(p, &end, 10);
  if (errno == ERANGE || v < -1000000000L || v > 1000000000L) return false;
  p = end;
  out = v;
  return true;
}
bool takeChar(const char *&p, char c) {
  skipSpace(p);
  if (*p != c) return false;
  p++;
  return true;
}
bool restEmpty(const char *p) {
  skipSpace(p);
  return *p == '\0';
}
String hexCode(uint32_t v) {
  char b[12];
  snprintf(b, sizeof b, "0x%lX", (unsigned long)v);
  return String(b);
}
String errorText(const ErrorEntry &e) {
  return String(e.code) + " " + String(e.detail);
}
const ErrorEntry *recentError(int i) {  // i = 0 is newest
  return &ex.errors[(ex.errHead - 1 - i + ERR_N * 2) % ERR_N];
}
String lastEventText() {
  String e = String(ex.eventNum);
  if (ex.eventTag[0]) { e += " "; e += ex.eventTag; }
  return e;
}

// returns: 1 = parsed, 0 = malformed (goes to unknown lines), -1 = not one of these lines
int parseExtraLine(const String &l) {
  const char *p;
  if ((p = afterKey(l, "invTemp:"))) {
    long v[3];
    if (!takeChar(p, '[')) return 0;
    for (int i = 0; i < 3; i++) if (!strictDec(p, v[i])) return 0;
    if (!takeChar(p, ']') || !restEmpty(p)) return 0;
    for (int i = 0; i < 3; i++) ex.invTemp[i] = v[i];
    ex.haveInvTemp = true;
    return 1;
  }
  if ((p = afterKey(l, "invStatusCode:"))) {
    skipSpace(p);
    const char *start = p;
    uint32_t v[4];
    if (!takeChar(p, '[')) return 0;
    for (int i = 0; i < 4; i++) {
      skipSpace(p);
      if (*p == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
      if (!isxdigit((unsigned char)*p)) return 0;
      uint32_t n = 0;
      int digits = 0;
      while (isxdigit((unsigned char)*p)) {
        if (++digits > 8) return 0;
        char c = *p++;
        int d = isdigit((unsigned char)c) ? c - '0' : (tolower((unsigned char)c) - 'a' + 10);
        n = (n << 4) | (uint32_t)d;
      }
      v[i] = n;
      if (i < 3 && !takeChar(p, '|')) return 0;
    }
    if (!takeChar(p, ']')) return 0;
    const char *end = p;
    if (!restEmpty(p)) return 0;
    size_t len = (size_t)(end - start);
    if (len >= sizeof ex.invStatus) return 0;
    memcpy(ex.invStatus, start, len);
    ex.invStatus[len] = '\0';
    for (int i = 0; i < 4; i++) ex.invCode[i] = v[i];
    ex.haveInvStatus = true;
    return 1;
  }
  if ((p = afterKey(l, "SysEvent="))) {
    // Printed with %0x: the number is hexadecimal, and it is the full SysSta snapshot
    // at the moment the event fired (not an event code). v1.2.1 read it as decimal,
    // which happened to look right only while no A-F digits appeared.
    if (!isxdigit((unsigned char)*p)) return 0;
    const char *tokStart = p;
    while (isxdigit((unsigned char)*p)) p++;
    if (*p && *p != ' ' && *p != '\t') return 0;
    String tok = String(tokStart).substring(0, (unsigned int)(p - tokStart));
    if (tok.length() > 8) return 0;
    uint32_t snap = (uint32_t)strtoul(tok.c_str(), nullptr, 16);
    // legacy last_event_num: decimal reading of the digits (same as before for 0-9 digits)
    long n = strtol(tok.c_str(), nullptr, 10);
    bool allDec = true;
    for (size_t i = 0; i < tok.length(); i++) if (!isdigit((unsigned char)tok[i])) allDec = false;
    if (!allDec) n = (long)snap;
    String tag = String(p);
    tag.trim();
    if (tag.length() >= sizeof ex.eventTag) return 0;
    ex.eventNum = n;
    ex.eventSysSta = snap;
    strlcpy(ex.eventTag, tag.c_str(), sizeof ex.eventTag);
    ex.eventUptime = millis() / 1000;
    ex.eventCount++;
    ex.haveEvent = true;
    return 1;
  }
  if ((p = afterKey(l, "inv OTP:"))) {
    long n;
    if (!strictDec(p, n) || !restEmpty(p)) return 0;
    ex.invOtp = n ? 1 : 0;
    ex.haveInvOtp = true;
    return 1;
  }
  if ((p = afterKey(l, "carVout:"))) {
    long n;
    if (!strictDec(p, n) || !restEmpty(p)) return 0;
    ex.carVout = n;
    ex.haveCar = true;
    return 1;
  }
  if ((p = afterKey(l, "ERROR:"))) {
    long a, b;
    if (!strictDec(p, a)) return 0;
    if (*p != ' ' && *p != '\t') return 0;
    if (!strictDec(p, b) || !restEmpty(p)) return 0;
    ErrorEntry &e = ex.errors[ex.errHead];
    e.code = a;
    e.detail = b;
    e.uptime = millis() / 1000;
    ex.errHead = (ex.errHead + 1) % ERR_N;
    if (ex.errCount < ERR_N) ex.errCount++;
    ex.errorCount++;
    return 1;
  }
  return -1;
}

bool parseStationLine(const String &l) {
  int extra = parseExtraLine(l);
  if (extra >= 0) return extra == 1;
  const char *p;
  long v;
  if ((p = afterKey(l, "FullCap"))) { if (parseInt(p, v)) { st.fullCap = v; st.haveFull = true; return true; } }
  else if ((p = afterKey(l, "RemainCap"))) { if (parseInt(p, v)) { st.remainCap = v; st.haveRemain = true; return true; } }
  else if ((p = afterKey(l, "SOC"))) {
    if (parseInt(p, v)) {
      st.soc = (int)v; st.haveSoc = true;
      // second number
      const char *q = p;
      while (*q == ' ' || *q == '=' || *q == ':') q++;
      while (isdigit((unsigned char)*q)) q++;
      long v2;
      while (*q == ' ') q++;
      if (isdigit((unsigned char)*q) && parseInt(q, v2)) { st.soc2 = (int)v2; st.haveSoc2 = true; }
      else st.haveSoc2 = false;
      return true;
    }
  }
  else if ((p = afterKey(l, "bmsChg"))) { if (parseInt(p, v)) { st.bmsChg = (int)v; st.haveChg = true; return true; } }
  else if ((p = afterKey(l, "bmsDis"))) { if (parseInt(p, v)) { st.bmsDis = (int)v; st.haveDis = true; return true; } }
  else if ((p = afterKey(l, "SysSta"))) {
    while (*p == ' ' || *p == ':' || *p == '=') p++;
    char *end = nullptr;
    uint32_t hv = strtoul(p, &end, 16);
    if (end != p) {
      st.sysSta = hv; st.haveSys = true;
      const char *b = strchr(end, '[');
      long n;
      if (b && parseInt(b + 1, n)) { st.sysNum = n; st.haveSysNum = true; }
      return true;
    }
  }
  else if ((p = afterKey(l, "NTC"))) {
    const char *q = p;
    bool any = false;
    while ((q = strchr(q, '['))) {
      q++;
      long idx, temp, flag = 0;
      if (!parseInt(q, idx)) continue;
      const char *c = strchr(q, ':');
      if (!c) break;
      if (!parseInt(c + 1, temp)) continue;
      const char *r = c + 1;
      while (*r == ' ') r++;
      if (*r == '-') r++;
      while (isdigit((unsigned char)*r)) r++;
      parseInt(r, flag);
      if (idx >= 0 && idx < 9) { st.ntc[idx] = (int)temp; st.ntcFlag[idx] = (int)flag; st.haveNtc[idx] = true; any = true; }
    }
    return any;
  }
  else if (l.length() > 2 && l[0] == 'T' && isdigit((unsigned char)l[1]) && (l[2] == '=' || l[2] == ' ')) {
    int idx = l[1] - '0';
    if (idx < 5 && parseInt(l.c_str() + 2, v)) { st.t[idx] = (int)v; st.haveT[idx] = true; return true; }
  }
  else if ((p = afterKey(l, "MinT"))) { if (parseInt(p, v)) { st.minT = (int)v; st.haveMinT = true; return true; } }
  else if ((p = afterKey(l, "MaxT"))) { if (parseInt(p, v)) { st.maxT = (int)v; st.haveMaxT = true; return true; } }
  else if ((p = afterKey(l, "Mos"))) { if (parseInt(p, v)) { st.mos = (int)v; st.haveMos = true; return true; } }
  else if ((p = afterKey(l, "Battery"))) {
    while (*p == ' ' || *p == '=' || *p == ':') p++;
    String b = String(p); b.trim();
    if (b.length()) { strlcpy(st.battery, b.c_str(), sizeof st.battery); st.haveBatt = true; return true; }
  }
  else if ((p = afterKey(l, "CellMax"))) {
    // "CellMax=3315; CellMin=3307" (mV)
    bool any = false;
    if (parseInt(p, v)) { st.cellMax = v; st.haveCellMax = true; any = true; }
    const char *c = strstr(p, "CellMin");
    if (c && parseInt(c + 7, v)) { st.cellMin = v; st.haveCellMin = true; any = true; }
    return any;
  }
  else if ((p = afterKey(l, "packVolt"))) { if (parseInt(p, v)) { st.packMv = v; st.haveVolt = true; return true; } }
  else if ((p = afterKey(l, "curr"))) { if (parseInt(p, v)) { st.currMa = v; st.haveCurr = true; return true; } }
  return false;
}

// ---------------- v1.3.0: decodes recovered from the controller firmware (Jul 13 2022) ----------------
// SysSta:0x%X [%d]  hex = 32-bit status bitfield; [%d] = auto-standby countdown in seconds (reset to 120 while active).
//   b0 0x1 bms_comm_fault | b1 0x2 dc_solar_input | b2 0x4 car_12v_output | b3 0x8 usbc_output
//   b4 0x10 usba_output (on by default) | b5 0x20 ac_output | b6 0x40 ac_charging | b7 0x80 car_requested
//   b8 0x100 ac_requested | b9 0x200 lcd_on | b10-11 0xC00 led_bar_mode (0..3) | b12 0x1000 always-set flag (NOT AC frequency; this unit's Hz is region-fixed, long-press is a no-op)
//   b13 0x2000 eco_mode | b15 0x8000 ntc_otp_car_dc | b16 0x10000 ntc_otp_usbc0 | b17 0x20000 ntc_otp_usbc1
//   b18 0x40000 ntc_otp_dc_mppt | b19 0x80000 ntc_otp_system_fan | b22 0x400000 ntc_otp_ch7 | b23 0x800000 battery_full
//   b25 0x2000000 fw_version_display | b26 0x4000000 inverter_otp
//   Idle 0x1010 = b4 + b12 only.
// SysEvent=%0x <tag>: the hex value is a SysSta snapshot at the event, not an event code.
// ERROR:%d %d: first = current error code, second = previous error code.
// SOC = %d %d: first = displayed (LCD) SOC %, second = raw BMS SOC % (SMBus reg 0x64).
// invTemp:[%d %d %d]: tenths of degC (already divided by 10 below).
// invStatusCode: only word0 & 0x80 (inverter OTP) is interpreted by the controller; "inv OTP:%d" reports it.
// NTC=[ch:temp flag]: trailing flag = over-temperature tripped on that channel (0/1).
// T0/T1/T2/T4 = BMS SMBus regs 0x50-0x53 in degC (no T3: reg 0x53's label is literally "T4"). Mos = MOSFET temp, degC.
// bmsChg(0x71)/bmsDis(0x72) stay raw hex: their bits are only decoded inside the BMS MCU.
struct SysBit { uint32_t mask; const char *key; };
static const SysBit SYS_BITS[] = {
  {0x0000001, "bms_comm_fault"},
  {0x0000002, "dc_solar_input"},
  {0x0000004, "car_12v_output"},
  {0x0000008, "usbc_output"},
  {0x0000010, "usba_output"},
  {0x0000020, "ac_output_b5"},
  {0x0000040, "ac_charging"},
  {0x0000080, "car_requested"},
  {0x0000100, "ac_requested"},
  {0x0000200, "lcd_on"},
  {0x0001000, "ac_freq_60hz"},   // always set; NOT a live 50/60Hz indicator (region-fixed unit)
  {0x0002000, "eco_mode"},
  {0x0008000, "ntc_otp_car_dc"},
  {0x0010000, "ntc_otp_usbc0"},
  {0x0020000, "ntc_otp_usbc1"},
  {0x0040000, "ntc_otp_dc_mppt"},
  {0x0080000, "ntc_otp_system_fan"},
  {0x0400000, "ntc_otp_ch7"},
  {0x0800000, "battery_full"},
  {0x2000000, "fw_version_display"},
  {0x4000000, "inverter_otp"},
};
static const int SYS_BITS_N = sizeof SYS_BITS / sizeof SYS_BITS[0];

String sysHexOf(uint32_t v) {
  char b[12];
  snprintf(b, sizeof b, "0x%lX", (unsigned long)v);
  return String(b);
}

void addBool(String &j, const char *k, bool have, bool v);
void addInt(String &j, const char *k, bool have, long v);
// adds "prefix<key>":bool for each named bit, plus led_bar_mode, of a SysSta value
void addSysBits(String &j, const char *prefix, bool have, uint32_t v) {
  for (int i = 0; i < SYS_BITS_N; i++) {
    const char *bk = !strcmp(SYS_BITS[i].key, "ac_output_b5") ? "ac_output" : SYS_BITS[i].key;
    String k = String(prefix) + bk;
    addBool(j, k.c_str(), have, (v & SYS_BITS[i].mask) != 0); j += ",";
  }
  String k = String(prefix) + "led_bar_mode";
  addInt(j, k.c_str(), have, (long)((v >> 10) & 0x3)); j += ",";
}

const char *errorMeaning(long code) {
  switch (code) {
    case 0: return "none";
    case 1: return "DC Vin OV/UV";
    case 2: return "DC Iin OC";
    case 3: return "USB-A Vout";
    case 4: return "USB-A Iout OC";
    case 5: return "PD0 Vout";
    case 6: return "PD1 Vout";
    case 7: return "PD0 Iout";
    case 8: return "PD1 Iout";
    case 9: return "12V Car Vout fault";
    case 10: return "12V Car Iout OC";
    case 22: return "I2C dev4";
    case 23: return "I2C dev0/1 (PD)";
    case 24: return "I2C dev5 (BMS)";
    case 28: return "HAL init";
    case 29: return "NMI";
    case 30: return "HardFault";
    case 31: return "MemManage";
    case 32: return "BusFault";
    case 33: return "UsageFault";
    case 34: return "DC/MPPT sustained fault";
    default: return nullptr;
  }
}
String errorMeaningText(long code) {
  const char *m = errorMeaning(code);
  if (m) return String(m);
  return "unknown (" + String(code) + ")";
}

// derived
bool ecoOn() { return st.haveSys && (st.sysSta & 0x2000); }
float packV() { return st.packMv / 1000.0f; }
float currA() { return st.currMa / 1000.0f; }
float powerW() { return packV() * currA(); }
float remainWh() { return st.remainCap * packV() / 1000.0f; }
float fullWh() { return st.fullCap * packV() / 1000.0f; }
// hours; <0 means not applicable
float timeToEmptyH() {
  if (!st.haveCurr || !st.haveRemain) return -1;
  if (st.currMa > -CURR_MEANINGFUL_MA) return -1;
  return (float)st.remainCap / (float)(-st.currMa);
}
float timeToFullH() {
  if (!st.haveCurr || !st.haveRemain || !st.haveFull) return -1;
  if (st.currMa < CURR_MEANINGFUL_MA) return -1;
  long need = st.fullCap - st.remainCap;
  if (need < 0) need = 0;
  return (float)need / (float)st.currMa;
}

// ---------------- station transmit (volatile; always disabled at boot) ----------------
bool stationTxEnabled = false;
String stationEol = "crlf";
bool replyWindow = false;
uint32_t lastStationTxMs = 0;
bool linePossibleReply = false;
uint32_t lineReplyMs = 0;
uint32_t lineLastByteMs = 0;
static const size_t TX_MAX_BYTES = 256;

String preciseStamp() {
  char ms[8];
  snprintf(ms, sizeof ms, ".%03lu", (unsigned long)(millis() % 1000));
  return stamp() + ms;
}

int hexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

String bytesHex(const String &data) {
  String o;
  o.reserve(data.length() * 3);
  for (size_t i = 0; i < data.length(); i++) {
    char b[4];
    snprintf(b, sizeof b, i ? " %02X" : "%02X", (unsigned)(unsigned char)data[i]);
    o += b;
  }
  return o;
}

String escapedBytes(const String &data) {
  String o;
  for (size_t i = 0; i < data.length(); i++) {
    unsigned char c = (unsigned char)data[i];
    if (c == '\r') o += "\\r";
    else if (c == '\n') o += "\\n";
    else if (c == '\t') o += "\\t";
    else if (c == '\\') o += "\\\\";
    else if (c >= 0x20 && c < 0x7f) o += (char)c;
    else {
      char b[5];
      snprintf(b, sizeof b, "\\x%02X", (unsigned)c);
      o += b;
    }
  }
  return o;
}

const char *eolBytes(const String &eol) {
  if (eol == "crlf") return "\r\n";
  if (eol == "lf") return "\n";
  if (eol == "cr") return "\r";
  if (eol == "none") return "";
  return nullptr;
}

void releaseStationTx() {
  // Disable the output driver first so detaching the UART cannot glitch the line low.
  gpio_output_disable((gpio_num_t)PIN_STATION_RX);
  pinMode(PIN_STATION_RX, INPUT);  // detaches only Serial1 TX; Serial1 RX remains active
  stationTxEnabled = false;
}

bool setStationTx(bool on) {
  if (on == stationTxEnabled) return true;
  if (on) {
    if (!Serial1 || !Serial1.setPins(-1, PIN_STATION_RX, -1, -1)) {
      releaseStationTx();
      Serial.println("TX error: could not enable GPIO2");
      return false;
    }
    stationTxEnabled = true;
  } else {
    Serial1.flush();
    releaseStationTx();
  }
  Serial.println(stationTxEnabled ? "TX enabled: GPIO2, 115200 8N1, idle high"
                                  : "TX disabled: GPIO2 is a high-impedance input");
  return true;
}

bool inReplyWindow(uint32_t now) {
  if (replyWindow && (uint32_t)(now - lastStationTxMs) > 2000) replyWindow = false;
  return replyWindow;
}

void readStation();

struct TxResult {
  int code = 200;
  String sentHex;
  String error;
};

TxResult txError(int code, const char *message) {
  TxResult r;
  r.code = code;
  r.error = message;
  return r;
}

TxResult sendStationBytes(const String &data, const String *displayText = nullptr) {
  if (!stationTxEnabled) return txError(409, "TX is disabled; enable TX first");
  if (!data.length()) return txError(400, "Nothing to send");
  // Process bytes already received before this send so they are not tagged as replies.
  readStation();
  lastStationTxMs = millis();
  replyWindow = true;
  Serial1.write((const uint8_t *)data.c_str(), data.length());
  Serial1.flush();
  TxResult r;
  r.sentHex = bytesHex(data);
  Serial.print("TX> ");
  Serial.print(escapedBytes(data));
  Serial.print(" | ");
  Serial.println(r.sentHex);
  String shown = displayText ? escapedBytes(*displayText) : escapedBytes(data);
  if (!shown.length()) shown = escapedBytes(data);
  pushRing(rawLog, RAW_N, rawHead, rawCount, preciseStamp() + "  >> " + shown);
  return r;
}

TxResult sendStationText(const String &text, const String &eol) {
  if (!stationTxEnabled) return txError(409, "TX is disabled; enable TX first");
  if (text.length() > TX_MAX_BYTES) return txError(400, "Text is too long (maximum 256 bytes)");
  const char *ending = eolBytes(eol);
  if (!ending) return txError(400, "Invalid eol; use crlf, lf, cr or none");
  String data = text;
  data += ending;
  return sendStationBytes(data, &text);
}

TxResult sendStationHex(const String &hex) {
  if (!stationTxEnabled) return txError(409, "TX is disabled; enable TX first");
  String data;
  size_t i = 0;
  while (i < hex.length()) {
    char c = hex[i];
    if (isspace((unsigned char)c) || c == ',') { i++; continue; }
    size_t end = i;
    while (end < hex.length() && !isspace((unsigned char)hex[end]) && hex[end] != ',') end++;
    if (end - i >= 2 && hex[i] == '0' && (hex[i + 1] == 'x' || hex[i + 1] == 'X')) i += 2;
    if (i == end || ((end - i) % 2) != 0) return txError(400, "Invalid hex; use byte pairs such as 68 65 6C 70");
    for (; i < end; i += 2) {
      int hi = hexNibble(hex[i]), lo = hexNibble(hex[i + 1]);
      if (hi < 0 || lo < 0) return txError(400, "Invalid hex; use byte pairs such as 68 65 6C 70");
      if (data.length() >= TX_MAX_BYTES) return txError(400, "Hex data is too long (maximum 256 bytes)");
      data += (char)((hi << 4) | lo);
    }
  }
  if (!data.length()) return txError(400, "No hex bytes supplied");
  return sendStationBytes(data);
}

// ---------------- station control commands ----------------
// 4-byte frame [0xAA,0x55,CMD,CMD^0xFF]. Auto-enables TX if it is disabled.
// NOTE: command 0x01 (12V car output) is intentionally omitted (hardware fault ERROR:9).
struct ControlCmd { uint8_t code; const char *id; const char *name; };
static const ControlCmd CONTROL_CMDS[] = {
  {0x00, "ping",    "Ping station"},
  {0x02, "ac",      "AC output toggle"},
  {0x03, "lcd",     "LCD toggle"},
  {0x04, "eco_on",  "Eco on"},
  {0x05, "eco_off", "Eco off"},
  {0x06, "led",     "LED bar cycle"},
  {0x07, "sos",     "LED SOS"},
};
static const size_t CONTROL_CMD_N = sizeof(CONTROL_CMDS) / sizeof(CONTROL_CMDS[0]);

TxResult sendControlCmd(uint8_t code) {
  if (!stationTxEnabled && !setStationTx(true)) return txError(500, "Could not enable TX");
  char frame[4] = { (char)0xAA, (char)0x55, (char)code, (char)(code ^ 0xFF) };
  String data;
  data.reserve(4);
  for (int i = 0; i < 4; i++) data += frame[i];
  return sendStationBytes(data);
}

void handleLine(const String &raw) {
  String l = cleanLine(raw);
  bool binary = false;
  if (linePossibleReply) {
    for (size_t i = 0; i < raw.length(); i++) {
      unsigned char c = (unsigned char)raw[i];
      if (c == '\r' && i + 1 == raw.length()) continue;
      if (c == 0 || (c < 0x20 && c != '\t' && c != '\r') || c >= 0x80) { binary = true; break; }
    }
  }
  // Keep otherwise invisible binary replies, but still ignore ordinary empty lines.
  bool binaryOnly = !l.length() && binary;
  if (!l.length() && !binaryOnly) return;
  totalLines++;
  lastAnyMs = millis();
  String tag;
  if (linePossibleReply) {
    if (binary) tag += " [hex " + bytesHex(raw) + "]";
    tag += " [possible reply +" + String((unsigned long)lineReplyMs) + " ms]";
  }
  String shown = binaryOnly ? escapedBytes(raw) : l;
  pushRing(rawLog, RAW_N, rawHead, rawCount, preciseStamp() + "  " + shown + tag);
  Serial.print("RX  ");
  Serial.print(shown);
  Serial.println(tag);
  if (l.length() && parseStationLine(l)) {
    validLines++;
    lastValidMs = millis();
    cycleDirty = true;
    // a cycle boundary: FullCap repeats once per cycle; count when we see it
    if (l.startsWith("FullCap")) cycles++;
  } else {
    unknownLines++;
    pushRing(unkLog, UNK_N, unkHead, unkCount, preciseStamp() + "  " + shown + tag);
    Serial.print("??  unknown line: ");
    Serial.print(shown);
    Serial.println(tag);
  }
}

void clearStationLine() {
  lineBuf = "";
  lineOverflow = false;
  linePossibleReply = false;
  lineReplyMs = 0;
}

void readStation() {
  while (Serial1.available()) {
    char c = (char)Serial1.read();
    uint32_t now = millis();
    if (inReplyWindow(now)) {
      if (!linePossibleReply) lineReplyMs = now - lastStationTxMs;
      linePossibleReply = true;
    }
    lineLastByteMs = now;
    if (c == '\n') {
      if (!lineOverflow) handleLine(lineBuf);
      clearStationLine();
    } else {
      if (lineBuf.length() < 240) lineBuf += c;
      else lineOverflow = true;
    }
  }
  // Debug consoles may return a prompt without a newline, or binary data.
  // Only flush unterminated data when it was received as a possible reply.
  if (linePossibleReply && (lineBuf.length() || lineOverflow) &&
      (uint32_t)(millis() - lineLastByteMs) >= 300) {
    if (!lineOverflow) handleLine(lineBuf);
    clearStationLine();
  }
  inReplyWindow(millis());
}

// ---------------- JSON ----------------
void addNum(String &j, const char *k, bool have, double v, int dp) {
  j += "\""; j += k; j += "\":";
  if (!have) { j += "null"; return; }
  char b[32];
  snprintf(b, sizeof b, "%.*f", dp, v);
  j += b;
}
void addInt(String &j, const char *k, bool have, long v) {
  j += "\""; j += k; j += "\":";
  if (!have) { j += "null"; return; }
  j += String(v);
}
void addBool(String &j, const char *k, bool have, bool v) {
  j += "\""; j += k; j += "\":";
  if (!have) { j += "null"; return; }
  j += v ? "true" : "false";
}
void addStr(String &j, const char *k, bool have, const String &v) {
  j += "\""; j += k; j += "\":";
  if (!have) { j += "null"; return; }
  j += "\""; j += jsonEscape(v); j += "\"";
}

String sysHex() {
  char b[12];
  snprintf(b, sizeof b, "0x%04lX", (unsigned long)st.sysSta);
  return String(b);
}

String hexToDec(uint32_t v) {
  char b[12];
  snprintf(b, sizeof b, "%lu", (unsigned long)v);
  return String(b);
}

String buildStateJson(bool withLogs) {
  String j;
  j.reserve(withLogs ? 14000 : 6400);
  j += "{";
  addInt(j, "soc", st.haveSoc, st.soc); j += ",";
  addInt(j, "soc_raw2", st.haveSoc2, st.soc2); j += ",";
  addInt(j, "soc_bms_raw", st.haveSoc2, st.soc2); j += ",";   // alias: raw BMS SOC % (SMBus 0x64)
  addInt(j, "full_cap_mah", st.haveFull, st.fullCap); j += ",";
  addInt(j, "remain_cap_mah", st.haveRemain, st.remainCap); j += ",";
  addInt(j, "pack_mv", st.haveVolt, st.packMv); j += ",";
  addNum(j, "pack_v", st.haveVolt, packV(), 3); j += ",";
  addInt(j, "curr_ma", st.haveCurr, st.currMa); j += ",";
  addNum(j, "curr_a", st.haveCurr, currA(), 3); j += ",";
  addNum(j, "power_w", st.haveVolt && st.haveCurr, powerW(), 2); j += ",";
  addNum(j, "remain_wh", st.haveRemain && st.haveVolt, remainWh(), 1); j += ",";
  addNum(j, "full_wh", st.haveFull && st.haveVolt, fullWh(), 1); j += ",";
  float tte = timeToEmptyH(), ttf = timeToFullH();
  addNum(j, "time_to_empty_h", tte >= 0, tte, 2); j += ",";
  addNum(j, "time_to_full_h", ttf >= 0, ttf, 2); j += ",";
  addStr(j, "battery", st.haveBatt, String(st.battery)); j += ",";
  // bmsChg / bmsDis: raw BMS SMBus regs 0x71 / 0x72, bits decoded only in the BMS MCU
  addInt(j, "bms_chg", st.haveChg, st.bmsChg); j += ",";
  addInt(j, "bms_dis", st.haveDis, st.bmsDis); j += ",";
  addBool(j, "bms_chg_on", st.haveChg, st.bmsChg != 0); j += ",";
  addBool(j, "bms_dis_on", st.haveDis, st.bmsDis != 0); j += ",";
  addStr(j, "syssta", st.haveSys, sysHex()); j += ",";
  addInt(j, "syssta_dec", st.haveSys, (long)st.sysSta); j += ",";
  addInt(j, "syssta_num", st.haveSysNum, st.sysNum); j += ",";
  addInt(j, "standby_countdown_s", st.haveSysNum, st.sysNum); j += ",";   // [%d] = auto-standby countdown, s
  addBool(j, "eco", st.haveSys, ecoOn()); j += ",";
  addInt(j, "min_t", st.haveMinT, st.minT); j += ",";
  addInt(j, "max_t", st.haveMaxT, st.maxT); j += ",";
  addInt(j, "mos", st.haveMos, st.mos); j += ",";
  addInt(j, "cell_max_mv", st.haveCellMax, st.cellMax); j += ",";
  addInt(j, "cell_min_mv", st.haveCellMin, st.cellMin); j += ",";
  addInt(j, "cell_delta_mv", st.haveCellMax && st.haveCellMin, st.cellMax - st.cellMin); j += ",";
  for (int i = 0; i < 5; i++) {
    char k[8]; snprintf(k, sizeof k, "t%d", i);
    addInt(j, k, st.haveT[i], st.t[i]); j += ",";
  }
  j += "\"ntc\":[";
  for (int i = 0; i < 9; i++) {
    if (i) j += ",";
    j += "{\"i\":" + String(i) + ",\"t\":";
    j += st.haveNtc[i] ? String(st.ntc[i]) : "null";
    j += ",\"flag\":";
    j += st.haveNtc[i] ? String(st.ntcFlag[i]) : "null";
    j += "}";
    if (st.haveNtc[i]) { char k[10]; snprintf(k, sizeof k, "ntc%d", i); }
  }
  j += "],";
  for (int i = 0; i < 9; i++) {
    char k[10]; snprintf(k, sizeof k, "ntc%d", i);
    addInt(j, k, st.haveNtc[i], st.ntc[i]); j += ",";
  }
  {
    bool anyNtc = false, anyTrip = false;
    for (int i = 0; i < 9; i++) {
      char k[16]; snprintf(k, sizeof k, "ntc%d_otp", i);
      addBool(j, k, st.haveNtc[i], st.ntcFlag[i] != 0); j += ",";
      if (st.haveNtc[i]) { anyNtc = true; if (st.ntcFlag[i]) anyTrip = true; }
    }
    addBool(j, "ntc_otp_any", anyNtc, anyTrip); j += ",";
  }
  for (int i = 0; i < 3; i++) {
    char k[16]; snprintf(k, sizeof k, "inv_temp_%d", i + 1);
    addNum(j, k, ex.haveInvTemp, ex.invTemp[i] / 10.0, 1); j += ",";
  }
  addStr(j, "inv_status", ex.haveInvStatus, String(ex.invStatus)); j += ",";
  for (int i = 0; i < 4; i++) {
    char k[24]; snprintf(k, sizeof k, "inv_status_%d", i + 1);
    addStr(j, k, ex.haveInvStatus, hexCode(ex.invCode[i])); j += ",";
    snprintf(k, sizeof k, "inv_status_%d_dec", i + 1);
    j += "\"" + String(k) + "\":" + (ex.haveInvStatus ? hexToDec(ex.invCode[i]) : String("null")) + ",";
  }
  addStr(j, "last_event", ex.haveEvent, lastEventText()); j += ",";
  addStr(j, "last_event_syssta", ex.haveEvent, sysHexOf(ex.eventSysSta)); j += ",";
  addInt(j, "last_event_syssta_dec", ex.haveEvent, (long)ex.eventSysSta); j += ",";
  addSysBits(j, "last_event_", ex.haveEvent, ex.eventSysSta);
  addInt(j, "last_event_num", ex.haveEvent, ex.eventNum); j += ",";
  addStr(j, "last_event_tag", ex.haveEvent, String(ex.eventTag)); j += ",";
  addInt(j, "last_event_uptime_s", ex.haveEvent, (long)ex.eventUptime); j += ",";
  addInt(j, "event_count", true, (long)ex.eventCount); j += ",";
  addInt(j, "car_vout", ex.haveCar, ex.carVout); j += ",";
  addBool(j, "inv_otp", ex.haveInvOtp, ex.invOtp != 0); j += ",";
  bool haveErr = ex.errCount > 0;
  const ErrorEntry *le = haveErr ? recentError(0) : nullptr;
  addStr(j, "last_error", haveErr, haveErr ? errorText(*le) : String("")); j += ",";
  addInt(j, "last_error_code", haveErr, haveErr ? le->code : 0); j += ",";
  addInt(j, "last_error_detail", haveErr, haveErr ? le->detail : 0); j += ",";
  addInt(j, "last_error_uptime_s", haveErr, haveErr ? (long)le->uptime : 0); j += ",";
  addInt(j, "error_count", true, (long)ex.errorCount); j += ",";
  // ERROR:%d %d = current error, previous error
  addInt(j, "error_code", haveErr, haveErr ? le->code : 0); j += ",";
  addInt(j, "error_prev", haveErr, haveErr ? le->detail : 0); j += ",";
  addStr(j, "error_text", haveErr, haveErr ? errorMeaningText(le->code) : String("")); j += ",";
  addStr(j, "error_prev_text", haveErr, haveErr ? errorMeaningText(le->detail) : String("")); j += ",";
  addBool(j, "error_active", haveErr, haveErr && le->code != 0); j += ",";
  // v1.3.0: AC output is SysSta bit 5 (0x20). Bit 8 (0x100) is "AC requested"; it was used here up to v1.2.1.
  addBool(j, "ac_output", st.haveSys, (st.sysSta & 0x0020) != 0); j += ",";
  addBool(j, "syssta_bit5", st.haveSys, (st.sysSta & 0x0020) != 0); j += ",";
  addBool(j, "car_output", st.haveSys, (st.sysSta & 0x0080) != 0); j += ",";
  addBool(j, "syssta_bit2", st.haveSys, (st.sysSta & 0x0004) != 0); j += ",";
  // decoded SysSta bits (flat keys)
  for (int i = 0; i < SYS_BITS_N; i++) {
    if (!strcmp(SYS_BITS[i].key, "ac_output_b5")) continue;   // published as ac_output above
    addBool(j, SYS_BITS[i].key, st.haveSys, (st.sysSta & SYS_BITS[i].mask) != 0); j += ",";
  }
  addInt(j, "led_bar_mode", st.haveSys, (long)((st.sysSta >> 10) & 0x3)); j += ",";
  bool stale = dataStale();
  addBool(j, "stale", true, stale); j += ",";
  addBool(j, "data_ok", true, !stale); j += ",";
  addInt(j, "age_ms", lastValidMs != 0, lastValidMs ? (long)(millis() - lastValidMs) : 0); j += ",";
  addInt(j, "lines_total", true, totalLines); j += ",";
  addInt(j, "lines_valid", true, validLines); j += ",";
  addInt(j, "lines_unknown", true, unknownLines); j += ",";
  addInt(j, "cycles", true, cycles); j += ",";
  addInt(j, "uptime_s", true, millis() / 1000);

  // network status
  j += ",\"net\":{";
  bool staConn = WiFi.status() == WL_CONNECTED;
  addBool(j, "wifi_connected", true, staConn); j += ",";
  addStr(j, "ssid", staConn, WiFi.SSID()); j += ",";
  addStr(j, "ip", staConn, WiFi.localIP().toString()); j += ",";
  addInt(j, "rssi", staConn, staConn ? WiFi.RSSI() : 0); j += ",";
  addBool(j, "ap_active", true, portalRequested || (WiFi.getMode() & WIFI_AP)); j += ",";
  addStr(j, "ap_ip", true, WiFi.softAPIP().toString()); j += ",";
  addStr(j, "mqtt_host", true, String(cfgMqttHost)); j += ",";
  addStr(j, "mqtt_state", true, String(mqttStateText())); j += ",";
  addStr(j, "topic_base", true, topicBase); j += ",";
  addStr(j, "fw", true, String(FW_VERSION)); j += ",";
  addInt(j, "free_heap", true, ESP.getFreeHeap());
  j += "}";

  if (withLogs) {
    j += ",\"tx\":{";
    addBool(j, "enabled", true, stationTxEnabled); j += ",";
    addStr(j, "eol", true, stationEol);
    j += "},\"raw\":[";
    for (int i = 0; i < rawCount; i++) {
      int idx = (rawHead - rawCount + i + RAW_N) % RAW_N;
      if (i) j += ",";
      j += "\"" + jsonEscape(rawLog[idx]) + "\"";
    }
    j += "],\"unknown\":[";
    for (int i = 0; i < unkCount; i++) {
      int idx = (unkHead - unkCount + i + UNK_N) % UNK_N;
      if (i) j += ",";
      j += "\"" + jsonEscape(unkLog[idx]) + "\"";
    }
    j += "],\"errors\":[";
    for (int i = 0; i < ex.errCount; i++) {
      const ErrorEntry *e = recentError(i);
      if (i) j += ",";
      j += "{";
      addInt(j, "code", true, e->code); j += ",";
      addInt(j, "detail", true, e->detail); j += ",";
      addInt(j, "prev", true, e->detail); j += ",";
      addStr(j, "text", true, errorMeaningText(e->code)); j += ",";
      addStr(j, "prev_text", true, errorMeaningText(e->detail)); j += ",";
      addInt(j, "uptime_s", true, (long)e->uptime);
      j += "}";
    }
    j += "]";
  }
  j += "}";
  return j;
}

// ---------------- MQTT ----------------
WiFiClient mqttNet;
PubSubClient mqtt(mqttNet);
uint32_t lastMqttAttempt = 0;
uint32_t mqttRetryMs = 5000;
bool discoverySent = false;
uint32_t lastPublishMs = 0;
String lastPublished;
bool mqttWasConnected = false;

const char *mqttStateText() {
  if (!strlen(cfgMqttHost)) return "not configured";
  if (WiFi.status() != WL_CONNECTED) return "waiting for Wi-Fi";
  if (mqtt.connected()) return "connected";
  switch (mqtt.state()) {
    case -4: return "timeout";
    case -3: return "connection lost";
    case -2: return "connect failed";
    case -1: return "disconnected";
    case 1: return "bad protocol";
    case 2: return "client id rejected";
    case 3: return "broker unavailable";
    case 4: return "bad credentials";
    case 5: return "not authorised";
    default: return "disconnected";
  }
}

String devJson() {
  String d = "\"dev\":{\"ids\":[\"anker757_" + chipId + "\"],\"name\":\"Anker 757 PowerHouse\",\"mf\":\"Anker\",\"mdl\":\"757 PowerHouse 1229Wh\",\"sw\":\"" + String(FW_VERSION) + "\"}";
  return d;
}

void pubDiscovery(const char *component, const char *obj, const String &extra) {
  String topic = "homeassistant/" + String(component) + "/anker757_" + chipId + "/" + obj + "/config";
  String p = "{";
  p += extra;
  p += ",\"uniq_id\":\"anker757_" + chipId + "_" + obj + "\"";
  p += ",\"stat_t\":\"" + topicState + "\"";
  p += ",\"avty_t\":\"" + topicAvail + "\"";
  p += "," + devJson();
  p += "}";
  if (!mqtt.publish(topic.c_str(), p.c_str(), true)) {
    Serial.printf("MQTT discovery publish failed for %s (len %u)\n", obj, (unsigned)p.length());
  }
  mqtt.loop();
}

String sensorExtra(const char *name, const char *key, const char *devClass, const char *unit, const char *stateClass, const char *category) {
  String e = "\"name\":\"" + String(name) + "\"";
  e += ",\"val_tpl\":\"{{ value_json." + String(key) + " }}\"";
  if (devClass && *devClass) e += ",\"dev_cla\":\"" + String(devClass) + "\"";
  if (unit && *unit) e += ",\"unit_of_meas\":\"" + String(unit) + "\"";
  if (stateClass && *stateClass) e += ",\"stat_cla\":\"" + String(stateClass) + "\"";
  if (category && *category) e += ",\"ent_cat\":\"" + String(category) + "\"";
  return e;
}

String binaryExtra(const char *name, const char *key, const char *devClass, const char *category) {
  String e = "\"name\":\"" + String(name) + "\"";
  e += ",\"val_tpl\":\"{{ 'ON' if value_json." + String(key) + " else 'OFF' }}\"";
  e += ",\"pl_on\":\"ON\",\"pl_off\":\"OFF\"";
  if (devClass && *devClass) e += ",\"dev_cla\":\"" + String(devClass) + "\"";
  if (category && *category) e += ",\"ent_cat\":\"" + String(category) + "\"";
  return e;
}

void pubControlSwitch(const char *obj, const char *name, const char *stateKey) {
  String topic = "homeassistant/switch/anker757_" + chipId + "/" + obj + "/config";
  String p = "{";
  p += "\"name\":\"" + String(name) + "\"";
  p += ",\"uniq_id\":\"anker757_" + chipId + "_" + obj + "\"";
  p += ",\"stat_t\":\"" + topicState + "\"";
  p += ",\"val_tpl\":\"{{ 'ON' if value_json." + String(stateKey) + " else 'OFF' }}\"";
  p += ",\"cmd_t\":\"" + topicCmd + "/" + obj + "\"";
  p += ",\"pl_on\":\"ON\",\"pl_off\":\"OFF\"";
  p += ",\"avty_t\":\"" + topicAvail + "\"";
  p += "," + devJson();
  p += "}";
  if (!mqtt.publish(topic.c_str(), p.c_str(), true))
    Serial.printf("MQTT discovery publish failed for switch %s\n", obj);
  mqtt.loop();
}

void pubControlButton(const char *obj, const char *name) {
  String topic = "homeassistant/button/anker757_" + chipId + "/" + obj + "/config";
  String p = "{";
  p += "\"name\":\"" + String(name) + "\"";
  p += ",\"uniq_id\":\"anker757_" + chipId + "_" + obj + "\"";
  p += ",\"cmd_t\":\"" + topicCmd + "/" + obj + "\"";
  p += ",\"avty_t\":\"" + topicAvail + "\"";
  p += "," + devJson();
  p += "}";
  if (!mqtt.publish(topic.c_str(), p.c_str(), true))
    Serial.printf("MQTT discovery publish failed for button %s\n", obj);
  mqtt.loop();
}

void sendControlDiscovery() {
  // Switches (state reflected from SysSta); 12V car output omitted (ERROR:9).
  pubControlSwitch("ctl_ac", "AC output", "ac_output");
  pubControlSwitch("ctl_eco", "Eco mode", "eco");
  // Momentary buttons (station commands are toggles/actions).
  pubControlButton("ctl_lcd", "LCD toggle");
  pubControlButton("ctl_led", "LED bar cycle");
  pubControlButton("ctl_sos", "LED SOS");
  pubControlButton("ctl_ping", "Ping station");
}

void sendDiscovery() {
  pubDiscovery("sensor", "soc", sensorExtra("Battery", "soc", "battery", "%", "measurement", ""));
  pubDiscovery("sensor", "soc_raw2", sensorExtra("SOC second value (raw BMS SOC)", "soc_raw2", "battery", "%", "measurement", "diagnostic"));
  pubDiscovery("sensor", "soc_bms_raw", sensorExtra("Raw BMS SOC", "soc_bms_raw", "battery", "%", "measurement", "diagnostic"));
  pubDiscovery("sensor", "full_cap", sensorExtra("Full capacity", "full_cap_mah", "", "mAh", "measurement", "diagnostic"));
  pubDiscovery("sensor", "remain_cap", sensorExtra("Remaining capacity", "remain_cap_mah", "", "mAh", "measurement", ""));
  pubDiscovery("sensor", "pack_voltage", sensorExtra("Pack voltage", "pack_v", "voltage", "V", "measurement", ""));
  pubDiscovery("sensor", "current", sensorExtra("Current", "curr_a", "current", "A", "measurement", ""));
  pubDiscovery("sensor", "power", sensorExtra("Power", "power_w", "power", "W", "measurement", ""));
  pubDiscovery("sensor", "remain_energy", sensorExtra("Remaining energy", "remain_wh", "energy_storage", "Wh", "measurement", ""));
  pubDiscovery("sensor", "full_energy", sensorExtra("Full energy", "full_wh", "energy_storage", "Wh", "measurement", "diagnostic"));
  pubDiscovery("sensor", "time_to_empty", sensorExtra("Time to empty", "time_to_empty_h", "duration", "h", "measurement", ""));
  pubDiscovery("sensor", "time_to_full", sensorExtra("Time to full", "time_to_full_h", "duration", "h", "measurement", ""));
  pubDiscovery("sensor", "battery_state", sensorExtra("Battery state", "battery", "", "", "", ""));
  pubDiscovery("sensor", "syssta", sensorExtra("SysSta", "syssta", "", "", "", "diagnostic"));
  pubDiscovery("sensor", "syssta_num", sensorExtra("SysSta number (standby countdown)", "syssta_num", "", "s", "", "diagnostic"));
  pubDiscovery("sensor", "standby_countdown", sensorExtra("Auto-standby countdown", "standby_countdown_s", "duration", "s", "measurement", ""));
  pubDiscovery("sensor", "led_bar_mode", sensorExtra("LED light bar mode", "led_bar_mode", "", "", "", ""));
  pubDiscovery("sensor", "bms_chg_value", sensorExtra("bmsChg value", "bms_chg", "", "", "", "diagnostic"));
  pubDiscovery("sensor", "bms_dis_value", sensorExtra("bmsDis value", "bms_dis", "", "", "", "diagnostic"));
  pubDiscovery("sensor", "min_temp", sensorExtra("Min cell temperature", "min_t", "temperature", "\xC2\xB0" "C", "measurement", ""));
  pubDiscovery("sensor", "max_temp", sensorExtra("Max cell temperature", "max_t", "temperature", "\xC2\xB0" "C", "measurement", ""));
  pubDiscovery("sensor", "mos_temp", sensorExtra("MOSFET temperature", "mos", "temperature", "\xC2\xB0" "C", "measurement", ""));
  for (int i = 0; i < 5; i++) {
    char obj[8], nm[24], key[6];
    snprintf(obj, sizeof obj, "t%d", i);
    snprintf(nm, sizeof nm, "Temperature T%d", i);
    snprintf(key, sizeof key, "t%d", i);
    pubDiscovery("sensor", obj, sensorExtra(nm, key, "temperature", "\xC2\xB0" "C", "measurement", ""));
  }
  for (int i = 0; i < 9; i++) {
    char obj[8], nm[24], key[8];
    snprintf(obj, sizeof obj, "ntc%d", i);
    snprintf(nm, sizeof nm, "NTC %d temperature", i);
    snprintf(key, sizeof key, "ntc%d", i);
    pubDiscovery("sensor", obj, sensorExtra(nm, key, "temperature", "\xC2\xB0" "C", "measurement", "diagnostic"));
  }
  pubDiscovery("sensor", "cell_max", sensorExtra("Max cell voltage", "cell_max_mv", "voltage", "mV", "measurement", "diagnostic"));
  pubDiscovery("sensor", "cell_min", sensorExtra("Min cell voltage", "cell_min_mv", "voltage", "mV", "measurement", "diagnostic"));
  pubDiscovery("sensor", "cell_delta", sensorExtra("Cell voltage delta", "cell_delta_mv", "voltage", "mV", "measurement", "diagnostic"));
  pubDiscovery("sensor", "wifi_rssi", sensorExtra("Wi-Fi signal", "net.rssi", "signal_strength", "dBm", "measurement", "diagnostic"));
  pubDiscovery("binary_sensor", "eco", binaryExtra("Eco mode", "eco", "", ""));
  pubDiscovery("binary_sensor", "bms_chg", binaryExtra("BMS charging flag", "bms_chg_on", "", "diagnostic"));
  pubDiscovery("binary_sensor", "bms_dis", binaryExtra("BMS discharging flag", "bms_dis_on", "", "diagnostic"));
  pubDiscovery("binary_sensor", "stale", binaryExtra("Data stale", "stale", "problem", "diagnostic"));
  pubDiscovery("binary_sensor", "data_ok", binaryExtra("Station data", "data_ok", "connectivity", "diagnostic"));
  for (int i = 1; i <= 3; i++) {
    char k[16], nm[32];
    snprintf(k, sizeof k, "inv_temp_%d", i);
    snprintf(nm, sizeof nm, "Inverter temperature %d", i);
    pubDiscovery("sensor", k, sensorExtra(nm, k, "temperature", "\xC2\xB0" "C", "measurement", ""));
  }
  {
    String a = ",\"json_attributes_topic\":\"" + topicState + "\"";
    String e = sensorExtra("Inverter status code", "inv_status", "", "", "", "diagnostic");
    e += a + ",\"json_attributes_template\":\"{{ dict(code_1=value_json.inv_status_1, code_2=value_json.inv_status_2, code_3=value_json.inv_status_3, code_4=value_json.inv_status_4) | tojson }}\"";
    pubDiscovery("sensor", "inv_status", e);
    for (int i = 1; i <= 4; i++) {
      char k[20], nm[32];
      snprintf(k, sizeof k, "inv_status_%d", i);
      snprintf(nm, sizeof nm, "Inverter status code %d", i);
      pubDiscovery("sensor", k, sensorExtra(nm, k, "", "", "", "diagnostic"));
    }
    e = sensorExtra("Last event", "last_event", "", "", "", "");
    e += a + ",\"json_attributes_template\":\"{{ dict(number=value_json.last_event_num, tag=value_json.last_event_tag, uptime_s=value_json.last_event_uptime_s) | tojson }}\"";
    pubDiscovery("sensor", "last_event", e);
    pubDiscovery("sensor", "last_event_num", sensorExtra("Last event number (legacy)", "last_event_num", "", "", "", "diagnostic"));
    pubDiscovery("sensor", "last_event_syssta", sensorExtra("Last event SysSta snapshot", "last_event_syssta", "", "", "", "diagnostic"));
    pubDiscovery("sensor", "last_event_tag", sensorExtra("Last event tag", "last_event_tag", "", "", "", "diagnostic"));
    pubDiscovery("sensor", "last_event_uptime", sensorExtra("Last event uptime", "last_event_uptime_s", "duration", "s", "", "diagnostic"));

    pubDiscovery("sensor", "car_vout", sensorExtra("Car output voltage (raw)", "car_vout", "", "", "measurement", ""));

    e = sensorExtra("Last error", "last_error", "", "", "", "");
    e += a + ",\"json_attributes_template\":\"{{ dict(code=value_json.last_error_code, detail=value_json.last_error_detail, uptime_s=value_json.last_error_uptime_s) | tojson }}\"";
    pubDiscovery("sensor", "last_error", e);
    pubDiscovery("sensor", "last_error_uptime", sensorExtra("Last error uptime", "last_error_uptime_s", "duration", "s", "", "diagnostic"));
    pubDiscovery("sensor", "error_count", sensorExtra("Error count", "error_count", "", "", "total_increasing", "diagnostic"));
    pubDiscovery("sensor", "error_code", sensorExtra("Current error code", "error_code", "", "", "", "diagnostic"));
    pubDiscovery("sensor", "error_prev", sensorExtra("Previous error code", "error_prev", "", "", "", "diagnostic"));
    pubDiscovery("sensor", "error_text", sensorExtra("Current error", "error_text", "", "", "", ""));
    pubDiscovery("sensor", "error_prev_text", sensorExtra("Previous error", "error_prev_text", "", "", "", "diagnostic"));
  }
  pubDiscovery("binary_sensor", "error_active", binaryExtra("Error active", "error_active", "problem", ""));
  pubDiscovery("binary_sensor", "inv_otp_logged", binaryExtra("Inverter OTP (inv OTP log)", "inv_otp", "problem", "diagnostic"));
  {
    static const char *BIT_NAMES[] = {
      "BMS communication fault", "DC / solar input", "Car 12 V output", "USB-C output", "USB-A output",
      "", "AC charging (input)", "Car output requested", "AC output requested", "LCD on",
      "Status flag b12 (always set)", "Eco mode (SysSta)", "NTC over-temp: car / DC", "NTC over-temp: USB-C port 0",
      "NTC over-temp: USB-C port 1", "NTC over-temp: DC / MPPT", "NTC over-temp: system / fan", "NTC over-temp: channel 7",
      "Battery full", "Firmware version display", "Inverter over-temperature"};
    static const char *BIT_OBJS[] = {
      "bms_comm_fault", "dc_solar_input", "car_12v_output", "usbc_output", "usba_output",
      "", "ac_charging", "car_requested", "ac_requested", "lcd_on",
      "ac_freq_60hz", "eco_mode", "ntc_otp_car_dc", "ntc_otp_usbc0",
      "ntc_otp_usbc1", "ntc_otp_dc_mppt", "ntc_otp_system_fan", "ntc_otp_ch7",
      "battery_full", "fw_version_display", "inverter_otp"};
    for (int i = 0; i < SYS_BITS_N; i++) {
      if (!BIT_OBJS[i][0]) continue;
      const char *dc = "";
      if (SYS_BITS[i].mask == 0x1 || (SYS_BITS[i].mask & 0x4F8000) || SYS_BITS[i].mask == 0x4000000) dc = "problem";
      else if (SYS_BITS[i].mask == 0x40) dc = "battery_charging";
      else if (SYS_BITS[i].mask == 0x4 || SYS_BITS[i].mask == 0x8) dc = "power";
      bool diag = SYS_BITS[i].mask == 0x80 || SYS_BITS[i].mask == 0x100 || SYS_BITS[i].mask == 0x2000 ||
                  SYS_BITS[i].mask == 0x1000 || SYS_BITS[i].mask == 0x10;
      pubDiscovery("binary_sensor", BIT_OBJS[i], binaryExtra(BIT_NAMES[i], SYS_BITS[i].key, dc, diag ? "diagnostic" : ""));
    }
  }
  pubDiscovery("binary_sensor", "ntc_otp_any", binaryExtra("NTC over-temp tripped (any channel)", "ntc_otp_any", "problem", "diagnostic"));
  pubDiscovery("binary_sensor", "ac_output", binaryExtra("AC output", "ac_output", "power", ""));
  pubDiscovery("binary_sensor", "syssta_bit5", binaryExtra("SysSta bit 5 = AC output", "syssta_bit5", "", "diagnostic"));
  pubDiscovery("binary_sensor", "car_output", binaryExtra("Car requested (SysSta bit 7, legacy)", "car_output", "", "diagnostic"));
  pubDiscovery("binary_sensor", "syssta_bit2", binaryExtra("SysSta bit 2 = car 12 V output", "syssta_bit2", "", "diagnostic"));
  Serial.println("MQTT: discovery published");
}

void publishState(bool force) {
  if (!mqtt.connected()) return;
  String s = buildStateJson(false);
  if (!force && s == lastPublished) return;
  if (mqtt.publish(topicState.c_str(), s.c_str(), true)) {
    lastPublished = s;
    lastPublishMs = millis();
  } else {
    Serial.printf("MQTT: state publish failed (len %u, buffer %u)\n", (unsigned)s.length(), (unsigned)mqtt.getBufferSize());
  }
}

void onMqttMessage(char *topic, byte *payload, unsigned int len) {
  String t = topic;
  String prefix = topicCmd + "/";
  if (!t.startsWith(prefix)) return;
  String obj = t.substring(prefix.length());
  String msg;
  msg.reserve(len);
  for (unsigned int i = 0; i < len; i++) msg += (char)payload[i];
  msg.trim();
  bool on = msg.equalsIgnoreCase("ON") || msg == "1" || msg.equalsIgnoreCase("true");
  bool off = msg.equalsIgnoreCase("OFF") || msg == "0" || msg.equalsIgnoreCase("false");
  Serial.printf("MQTT cmd: %s = %s\n", obj.c_str(), msg.c_str());

  if (obj == "ctl_ac") {
    bool cur = st.haveSys && (st.sysSta & 0x0020);   // AC output = SysSta b5
    if (on && !cur) sendControlCmd(0x02);
    else if (off && cur) sendControlCmd(0x02);
  } else if (obj == "ctl_eco") {
    if (on) sendControlCmd(0x04);
    else if (off) sendControlCmd(0x05);
  } else if (obj == "ctl_lcd") {
    sendControlCmd(0x03);
  } else if (obj == "ctl_led") {
    sendControlCmd(0x06);
  } else if (obj == "ctl_sos") {
    sendControlCmd(0x07);
  } else if (obj == "ctl_ping") {
    sendControlCmd(0x00);
  } else {
    return;
  }
  publishState(true);
}

void mqttLoop() {
  if (!strlen(cfgMqttHost) || WiFi.status() != WL_CONNECTED) return;
  if (!mqtt.connected()) {
    if (mqttWasConnected) {
      Serial.println("MQTT: disconnected");
      mqttWasConnected = false;
    }
    if (millis() - lastMqttAttempt < mqttRetryMs) return;
    lastMqttAttempt = millis();
    String cid = "anker757-" + chipId;
    bool ok;
    if (strlen(cfgMqttUser))
      ok = mqtt.connect(cid.c_str(), cfgMqttUser, cfgMqttPass, topicAvail.c_str(), 0, true, "offline");
    else
      ok = mqtt.connect(cid.c_str(), topicAvail.c_str(), 0, true, "offline");
    if (ok) {
      Serial.printf("MQTT: connected to %s:%s\n", cfgMqttHost, cfgMqttPort);
      mqttWasConnected = true;
      mqtt.publish(topicAvail.c_str(), "online", true);
      sendDiscovery();
      sendControlDiscovery();
      mqtt.subscribe((topicCmd + "/#").c_str());
      Serial.printf("MQTT: subscribed to %s/#\n", topicCmd.c_str());
      publishState(true);
      mqttRetryMs = 5000;
    } else {
      Serial.printf("MQTT: connect failed (%s), retry in %lu s\n", mqttStateText(), (unsigned long)(mqttRetryMs / 1000));
      if (mqttRetryMs < 60000) mqttRetryMs *= 2;
    }
    return;
  }
  mqtt.loop();
  // publish each station cycle (debounced), and at least every 10 s
  static uint32_t lastCyclePub = 0;
  if (cycleDirty && millis() - lastCyclePub > 1500) {
    cycleDirty = false;
    lastCyclePub = millis();
    publishState(false);
  } else if (millis() - lastPublishMs > 10000) {
    publishState(true);
  }
}

// ---------------- LED ----------------
void setLed(uint8_t r, uint8_t g, uint8_t b) {
  static uint32_t last = 0xFFFFFFFF;
  uint32_t v = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
  if (v == last) return;
  last = v;
  rgbLedWrite(PIN_LED, r, g, b);
}

void updateLed() {
  bool blink = (millis() / 500) % 2;
  if (portalRequested) setLed(0, 0, blink ? 40 : 4);            // blue: setup portal
  else if (WiFi.status() != WL_CONNECTED) setLed(blink ? 40 : 0, blink ? 20 : 0, 0); // amber blink: connecting
  else if (dataStale()) setLed(40, 0, 0);                        // red: no station data
  else if (strlen(cfgMqttHost) && !mqtt.connected()) setLed(30, 0, 30); // purple: wifi ok, mqtt down
  else setLed(0, 25, 0);                                         // green: ok
}

void handleHttpTx();
void handleHttpTxEnable();
void handleHttpControl();

// ---------------- web ----------------
WebServer server(80);
bool webStarted = false;
bool otaStarted = false;
uint32_t rebootAt = 0;
DNSServer dns;
bool dnsStarted = false;

const char INDEX_HTML[] PROGMEM = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Anker 757 Monitor</title>
<style>
:root{--bg:#0f1419;--card:#1a2129;--fg:#e6edf3;--mut:#8b98a5;--acc:#3fb950;--warn:#d29922;--bad:#f85149;--line:#2a3441}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.45 -apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif}
header{display:flex;align-items:center;gap:12px;padding:14px 18px;border-bottom:1px solid var(--line);flex-wrap:wrap}
header h1{font-size:19px;margin:0}#pill{padding:3px 10px;border-radius:999px;font-size:13px;background:#243040}
main{padding:16px;max-width:1100px;margin:auto}
.hero{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:12px;margin-bottom:14px}
.big{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:14px}
.big .l{color:var(--mut);font-size:13px}.big .v{font-size:30px;font-weight:600;margin-top:2px}.big .s{color:var(--mut);font-size:12px}
.bar{height:8px;background:#243040;border-radius:6px;overflow:hidden;margin-top:8px}.bar i{display:block;height:100%;background:var(--acc)}
section{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:12px 14px;margin-bottom:14px}
section h2{font-size:15px;margin:0 0 8px;color:var(--mut);font-weight:600;text-transform:uppercase;letter-spacing:.04em}
.grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(210px,1fr));gap:4px 18px}
.kv{display:flex;justify-content:space-between;border-bottom:1px dashed var(--line);padding:4px 0}.kv span:first-child{color:var(--mut)}
pre{background:#0b0f13;border:1px solid var(--line);border-radius:8px;padding:10px;max-height:320px;overflow:auto;font-size:12.5px;white-space:pre-wrap;margin:0}
button{background:#243040;color:var(--fg);border:1px solid var(--line);border-radius:8px;padding:8px 14px;font-size:14px;cursor:pointer;margin-right:8px}
button:hover{border-color:var(--acc)}button.danger{border-color:#5a2a2a}
.on{color:var(--acc)}.off{color:var(--mut)}
a{color:#58a6ff}
.tx-form{display:flex;gap:8px;align-items:center;flex-wrap:wrap}
.tx-form input[type=text],.tx-form select{background:#0b0f13;color:var(--fg);border:1px solid var(--line);border-radius:8px;padding:8px;font:inherit}
.tx-form input[type=text]{flex:1;min-width:180px}.tx-form button{margin:0}
button:disabled,select:disabled{opacity:.5;cursor:default}
</style></head><body>
<header><h1>Anker 757 PowerHouse</h1><span id="pill">connecting…</span><span style="color:var(--mut);font-size:13px" id="age"></span></header>
<main>
<div class="hero">
 <div class="big"><div class="l">Battery</div><div class="v" id="soc">–</div><div class="bar"><i id="socbar" style="width:0"></i></div><div class="s" id="batt"></div></div>
 <div class="big"><div class="l">Power</div><div class="v" id="power">–</div><div class="s" id="flow"></div></div>
 <div class="big"><div class="l">Pack voltage</div><div class="v" id="volt">–</div><div class="s" id="curr"></div></div>
 <div class="big"><div class="l">Remaining energy</div><div class="v" id="wh">–</div><div class="s" id="cap"></div></div>
 <div class="big"><div class="l">Time remaining</div><div class="v" id="trem">–</div><div class="s" id="treml"></div></div>
</div>
<section><h2>Status</h2><div class="grid" id="status"></div></section>
<section><h2>Status flags (SysSta), inverter and events</h2><div class="grid" id="extra"></div></section>
<section><h2>Recent errors (last 10)</h2><pre id="errors">(none)</pre></section>
<section><h2>Temperatures</h2><div class="grid" id="temps"></div></section>
<section><h2>Network</h2><div class="grid" id="net"></div>
 <div style="margin-top:12px"><button onclick="portal()">Reconfigure Wi-Fi / MQTT</button><button class="danger" onclick="reboot()">Reboot</button> <a href="/update">Firmware update</a> · <a href="/api/state">JSON</a></div>
 <div id="msg" style="color:var(--warn);margin-top:8px"></div></section>
<section><h2>Unknown lines</h2><pre id="unk">(none)</pre></section>
<section id="control"><h2>Station control</h2>
 <div style="color:var(--mut);font-size:13px;margin-bottom:10px">Sends control frames to the station (TX is enabled automatically). The 12V car output is omitted (hardware fault).</div>
 <div style="display:flex;flex-wrap:wrap;gap:8px">
  <button onclick="ctl('ac')">AC output toggle</button>
  <button onclick="ctl('lcd')">LCD toggle</button>
  <button onclick="ctl('led')">LED bar cycle</button>
  <button onclick="ctl('eco_on')">Eco on</button>
  <button onclick="ctl('eco_off')">Eco off</button>
  <button onclick="ctl('sos')">LED SOS</button>
  <button onclick="ctl('ping')">Ping</button>
 </div>
 <div id="ctl-msg" style="color:var(--mut);margin-top:8px;overflow-wrap:anywhere"></div>
</section>
<section id="station-console"><h2>Station console</h2>
 <div style="margin-bottom:10px"><label><input type="checkbox" id="tx-enable"> Enable TX (GPIO2)</label>
 <span id="tx-state" class="off" style="margin-left:10px">disabled</span></div>
 <form id="tx-form" class="tx-form">
 <input id="tx-input" type="text" maxlength="256" placeholder="Command or text to send" autocomplete="off" aria-label="Data to send to station">
 <select id="tx-eol" aria-label="Line ending"><option value="crlf">CRLF</option><option value="lf">LF</option><option value="cr">CR</option><option value="none">None</option></select>
 <label><input type="checkbox" id="tx-hex"> Hex</label>
 <button id="tx-send" type="submit" disabled>Send</button>
 </form>
 <div id="tx-msg" style="color:var(--mut);margin-top:8px;overflow-wrap:anywhere"></div>
</section>
<section><h2>Raw station log</h2><pre id="raw"></pre></section>
</main>
<script>
const $=id=>document.getElementById(id);
const f=(v,d,u)=>v===null||v===undefined?'–':(typeof v==='number'?v.toFixed(d):v)+(u||'');
const yn=v=>v===null||v===undefined?'–':(v?'<span class="on">ON</span>':'<span class="off">OFF</span>');
function kvHtml(label,html){return '<div class="kv"><span>'+esc(label)+'</span><span>'+html+'</span></div>'}
function kv(label,val){return '<div class="kv"><span>'+esc(label)+'</span><span>'+esc(val)+'</span></div>'}
function hrs(h){if(h===null||h===undefined)return '–';const m=Math.round(h*60);return Math.floor(m/60)+' h '+(m%60)+' min'}
const esc=v=>v===null||v===undefined?'–':String(v).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
let txEnabled=false,txBusy=false,txGeneration=0,txLastEol=null;
function txControls(){
 $('tx-enable').checked=txEnabled;
 $('tx-enable').disabled=txBusy;
 $('tx-send').disabled=txBusy||!txEnabled;
 $('tx-state').textContent=txEnabled?'enabled · 115200 8N1':'disabled · high-impedance input';
 $('tx-state').className=txEnabled?'on':'off';
}
function syncTx(s){
 if(txBusy||!s.tx)return;
 txEnabled=!!s.tx.enabled;
 if(txLastEol!==s.tx.eol){$('tx-eol').value=s.tx.eol;txLastEol=s.tx.eol;}
 txControls();
}
async function txRequest(url,params){
 if(txBusy)return;
 txBusy=true;txGeneration++;txControls();
 try{
  const r=await fetch(url,{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:params.toString()});
  const d=await r.json();
  if(typeof d.tx_enabled==='boolean')txEnabled=d.tx_enabled;
  $('tx-msg').innerHTML=esc(d.ok?(url==='/api/tx'?'Sent: '+d.sent_hex:(txEnabled?'TX enabled':'TX disabled')):(d.error||('HTTP '+r.status)));
 }catch(e){$('tx-msg').textContent='Request failed: '+e.message;}
 finally{txBusy=false;txGeneration++;txControls();}
 tick();
}
$('tx-enable').addEventListener('change',()=>{
 const on=$('tx-enable').checked;
 txRequest('/api/tx/enable?on='+(on?'1':'0'),new URLSearchParams());
});
$('tx-hex').addEventListener('change',()=>{
 const hex=$('tx-hex').checked;
 $('tx-input').maxLength=hex?1536:256;
 $('tx-input').placeholder=hex?'Hex bytes, e.g. 68 65 6C 70 0D 0A':'Command or text to send';
 $('tx-eol').disabled=hex;
});
$('tx-form').addEventListener('submit',e=>{
 e.preventDefault();
 if(!txEnabled||txBusy)return;
 const p=new URLSearchParams();
 if($('tx-hex').checked)p.set('hex',$('tx-input').value);
 else{p.set('data',$('tx-input').value);p.set('eol',$('tx-eol').value);}
 txRequest('/api/tx',p);
});
async function ctl(cmd){
 $('ctl-msg').textContent='Sending '+cmd+'\u2026';
 try{
  const p=new URLSearchParams();p.set('cmd',cmd);
  const r=await fetch('/api/control',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:p.toString()});
  const d=await r.json();
  $('ctl-msg').innerHTML=esc(d.ok?('Sent '+(d.name||cmd)+': '+d.sent_hex):(d.error||('HTTP '+r.status)));
 }catch(e){$('ctl-msg').textContent='Request failed: '+e.message;}
 tick();
}
async function tick(){
 try{
  const generation=txGeneration;
  const r=await fetch('/api/state',{cache:'no-store'});const s=await r.json();
  $('soc').textContent=f(s.soc,0,'%');$('socbar').style.width=(s.soc||0)+'%';
  $('batt').textContent=(s.battery||'')+(s.soc_bms_raw!==null&&s.soc_bms_raw!==undefined?' · raw BMS SOC '+s.soc_bms_raw+'%':'');
  $('power').textContent=f(s.power_w,2,' W');
  $('flow').textContent=s.curr_ma===null?'':(s.curr_ma<-50?'discharging':(s.curr_ma>50?'charging':'idle / small load'));
  $('volt').textContent=f(s.pack_v,3,' V');$('curr').textContent=f(s.curr_a,3,' A');
  $('wh').textContent=f(s.remain_wh,0,' Wh');$('cap').textContent=f(s.remain_cap_mah,0,'')+' / '+f(s.full_cap_mah,0,' mAh');
  if(s.time_to_full_h!==null){$('trem').textContent=hrs(s.time_to_full_h);$('treml').textContent='to full'}
  else if(s.time_to_empty_h!==null){$('trem').textContent=hrs(s.time_to_empty_h);$('treml').textContent='to empty'}
  else{$('trem').textContent='–';$('treml').textContent='no significant current'}
  const p=$('pill');p.textContent=s.stale?'STALE – no station data':'Live';p.style.background=s.stale?'#5a2a2a':'#1d3b28';
  $('age').textContent=s.age_ms===null?'':'last line '+(s.age_ms/1000).toFixed(1)+' s ago · uptime '+s.uptime_s+' s';
  let st=kv('Battery state',s.battery??'–')+kvHtml('Eco mode',yn(s.eco))+kv('SysSta',(s.syssta??'–')+' ['+(s.syssta_num??'–')+']')+kv('Auto-standby countdown',f(s.standby_countdown_s,0,' s'))
   +kv('bmsChg',s.bms_chg??'–')+kv('bmsDis',s.bms_dis??'–')+kv('Current',f(s.curr_ma,0,' mA'))+kv('Pack voltage',f(s.pack_mv,0,' mV'))
   +kv('Full energy (est.)',f(s.full_wh,0,' Wh'))+kv('Cycles seen',s.cycles)+kv('Lines valid / unknown',s.lines_valid+' / '+s.lines_unknown);
  $('status').innerHTML=st;
  let t=kv('Min cell',f(s.min_t,0,' °C'))+kv('Max cell',f(s.max_t,0,' °C'))+kv('MOSFET',f(s.mos,0,' °C'));
  if(s.cell_max_mv!==null)t+=kv('Max cell voltage',s.cell_max_mv+' mV');
  if(s.cell_min_mv!==null)t+=kv('Min cell voltage',s.cell_min_mv+' mV');
  if(s.cell_delta_mv!==null)t+=kv('Cell delta',s.cell_delta_mv+' mV');
  for(let i=0;i<5;i++){const v=s['t'+i];if(v!==null&&v!==undefined)t+=kv('T'+i,v+' °C')}
  (s.ntc||[]).forEach(n=>{if(n.t!==null)t+=kvHtml('NTC '+n.i,esc(n.t+' °C ')+(n.flag?'<span style="color:var(--warn)">over-temp tripped</span>':'<span style="color:var(--mut)">normal</span>'))});
  $('temps').innerHTML=t;

  const up=v=>{if(v===null||v===undefined)return '–';return Math.floor(v/3600)+':'+String(Math.floor(v/60)%60).padStart(2,'0')+':'+String(v%60).padStart(2,'0')};
  const ago=v=>v===null||v===undefined?'':' (uptime '+up(v)+', '+Math.max(0,s.uptime_s-v)+' s ago)';
  let xt='';
  for(let i=1;i<=3;i++)xt+=kv('Inverter temperature '+i,f(s['inv_temp_'+i],1,' °C'));
  xt+=kv('Inverter status',s.inv_status);
  for(let i=1;i<=4;i++)xt+=kv('Inverter status code '+i,s['inv_status_'+i]);
  xt+=kv('Car output voltage (raw, unit unknown)',s.car_vout);
  const flagDefs=[['bms_comm_fault','BMS comm fault'],['dc_solar_input','DC / solar input'],['car_12v_output','Car 12 V output'],['usbc_output','USB-C output'],['usba_output','USB-A output'],['ac_output','AC output'],['ac_charging','AC charging'],['car_requested','Car requested'],['ac_requested','AC requested'],['lcd_on','LCD on'],['eco_mode','Eco mode'],['battery_full','Battery full'],['inverter_otp','Inverter OTP'],['fw_version_display','FW version display'],['ntc_otp_car_dc','NTC OTP car/DC'],['ntc_otp_usbc0','NTC OTP USB-C 0'],['ntc_otp_usbc1','NTC OTP USB-C 1'],['ntc_otp_dc_mppt','NTC OTP DC/MPPT'],['ntc_otp_system_fan','NTC OTP system/fan'],['ntc_otp_ch7','NTC OTP ch 7']];
  let fl='';
  flagDefs.forEach(d=>{fl+=kvHtml(d[1],yn(s[d[0]]))});
  fl+=kv('LED light bar mode',s.led_bar_mode)+kvHtml('Status bit b12 (always set)',s.ac_freq_60hz===null||s.ac_freq_60hz===undefined?'–':esc(s.ac_freq_60hz?'set':'clear'));
  let ev=kv('Last event',s.last_event);
  if(s.last_event_syssta!==null&&s.last_event_syssta!==undefined){ev+=kv('Event tag',s.last_event_tag)+kv('SysSta snapshot at event',s.last_event_syssta)+kv('Event time','uptime '+up(s.last_event_uptime_s)+' ('+Math.max(0,s.uptime_s-s.last_event_uptime_s)+' s ago)');
   const on=flagDefs.filter(d=>s['last_event_'+d[0]]).map(d=>d[1]);ev+=kv('Snapshot flags',on.length?on.join(', '):'none');}
  const errTxt=(c,t)=>c===null||c===undefined?'–':c+' – '+(t??'');
  ev+=kv('Current error',s.error_code===null||s.error_code===undefined?'–':errTxt(s.error_code,s.error_text)+ago(s.last_error_uptime_s))+kv('Previous error',errTxt(s.error_prev,s.error_prev_text))+kv('Error count',s.error_count);
  if(s.inv_otp!==null&&s.inv_otp!==undefined)ev+=kvHtml('Inverter OTP (inv OTP log)',yn(s.inv_otp));
  $('extra').innerHTML=fl+xt+ev;
  $('errors').textContent=(s.errors&&s.errors.length)?s.errors.map(e=>'uptime '+up(e.uptime_s)+'  ERROR '+e.code+' '+e.detail+'  current: '+(e.text??'')+' | previous: '+(e.prev_text??'')).join('\n'):'(none)';
  const n=s.net;
  $('net').innerHTML=kv('Wi-Fi',n.wifi_connected?('connected to '+n.ssid):'not connected')+kv('IP',n.wifi_connected?n.ip+(location.hostname.match(/^\d/)?'':' (anker757.local)'):'–')
   +kv('RSSI',n.wifi_connected?n.rssi+' dBm':'–')+kv('Setup AP',n.ap_active?'active ('+n.ap_ip+')':'off')
   +kv('MQTT broker',n.mqtt_host||'(not set)')+kv('MQTT',n.mqtt_state)+kv('Topic base',n.topic_base)+kv('Firmware',n.fw)+kv('Free heap',n.free_heap);
  $('raw').innerHTML=(s.raw||[]).map(v=>esc(v)).join('\n');
  $('unk').innerHTML=(s.unknown&&s.unknown.length)?s.unknown.map(v=>esc(v)).join('\n'):'(none)';
  if(generation===txGeneration)syncTx(s);
 }catch(e){$('pill').textContent='ESP32 unreachable';$('pill').style.background='#5a2a2a'}
}
async function portal(){if(!confirm('Open the setup portal? The ESP32 will reboot into the "Anker757-Setup" access point.'))return;
 await fetch('/api/portal',{method:'POST'});$('msg').textContent='Rebooting into setup portal. Join Wi-Fi "Anker757-Setup" and open http://192.168.4.1'}
async function reboot(){if(!confirm('Reboot the ESP32?'))return;await fetch('/api/reboot',{method:'POST'});$('msg').textContent='Rebooting…'}
tick();setInterval(tick,1500);
</script></body></html>)HTML";

const char UPDATE_HTML[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Firmware update</title>
<style>body{background:#0f1419;color:#e6edf3;font:15px sans-serif;padding:20px}a{color:#58a6ff}</style></head><body>
<h2>Firmware update</h2><p>Upload <code>firmware.bin</code> from the PlatformIO build (<code>.pio/build/esp32-s3-zero/firmware.bin</code>).</p>
<form method="POST" action="/update" enctype="multipart/form-data"><input type="file" name="firmware" accept=".bin" required> <input type="submit" value="Upload"></form>
<p><a href="/">Back</a></p></body></html>)HTML";

void startWeb() {
  if (webStarted) return;
  server.on("/", HTTP_GET, []() { server.send_P(200, "text/html", INDEX_HTML); });
  server.on("/api/state", HTTP_GET, []() {
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "application/json", buildStateJson(true));
  });
  server.on("/api/portal", HTTP_POST, []() {
    prefs.begin("anker757", false);
    prefs.putBool("portal", true);
    prefs.end();
    server.send(200, "text/plain", "Rebooting into setup portal");
    rebootAt = millis() + 800;
  });
  server.on("/api/reboot", HTTP_POST, []() {
    server.send(200, "text/plain", "Rebooting");
    rebootAt = millis() + 800;
  });
  server.on("/update", HTTP_GET, []() { server.send_P(200, "text/html", UPDATE_HTML); });
  server.on("/update", HTTP_POST, []() {
    bool ok = !Update.hasError();
    server.sendHeader("Connection", "close");
    server.send(200, "text/plain", ok ? "Update OK, rebooting" : "Update FAILED");
    if (ok) rebootAt = millis() + 1000;
  }, []() {
    HTTPUpload &up = server.upload();
    if (up.status == UPLOAD_FILE_START) {
      Serial.printf("OTA web: start %s\n", up.filename.c_str());
      if (!Update.begin(UPDATE_SIZE_UNKNOWN)) Update.printError(Serial);
    } else if (up.status == UPLOAD_FILE_WRITE) {
      if (Update.write(up.buf, up.currentSize) != up.currentSize) Update.printError(Serial);
    } else if (up.status == UPLOAD_FILE_END) {
      if (Update.end(true)) Serial.printf("OTA web: success %u bytes\n", up.totalSize);
      else Update.printError(Serial);
    }
  });
  const char *txHeaders[] = {"Origin"};
  server.collectHeaders(txHeaders, 1);
  server.on("/api/tx", HTTP_POST, handleHttpTx);
  server.on("/api/tx/enable", HTTP_POST, handleHttpTxEnable);
  server.on("/api/control", HTTP_POST, handleHttpControl);
  // captive portal redirects while the setup AP is up
  server.onNotFound([]() {
    if (portalRequested) {
      server.sendHeader("Location", "http://192.168.4.1/", true);
      server.send(302, "text/plain", "");
    } else {
      server.send(404, "text/plain", "Not found");
    }
  });
  server.begin();
  webStarted = true;
  Serial.println("Web: server started on port 80");
}

void startMdnsAndOta() {
  if (otaStarted || WiFi.status() != WL_CONNECTED) return;
  if (MDNS.begin(MDNS_NAME)) {
    MDNS.addService("http", "tcp", 80);
    Serial.printf("mDNS: http://%s.local/\n", MDNS_NAME);
  }
  ArduinoOTA.setHostname(MDNS_NAME);
  ArduinoOTA.onStart([]() { Serial.println("ArduinoOTA: start"); });
  ArduinoOTA.onEnd([]() { Serial.println("ArduinoOTA: end"); });
  ArduinoOTA.onError([](ota_error_t e) { Serial.printf("ArduinoOTA: error %u\n", e); });
  ArduinoOTA.begin();
  otaStarted = true;
  Serial.println("ArduinoOTA: ready (hostname anker757)");
}

// ---------------- config ----------------
void loadConfig() {
  prefs.begin("anker757", true);
  strlcpy(cfgMqttHost, prefs.getString("mqtt_host", "").c_str(), sizeof cfgMqttHost);
  strlcpy(cfgMqttPort, prefs.getString("mqtt_port", "1883").c_str(), sizeof cfgMqttPort);
  strlcpy(cfgMqttUser, prefs.getString("mqtt_user", "").c_str(), sizeof cfgMqttUser);
  strlcpy(cfgMqttPass, prefs.getString("mqtt_pass", "").c_str(), sizeof cfgMqttPass);
  strlcpy(cfgDevName, prefs.getString("dev_name", "anker757").c_str(), sizeof cfgDevName);
  forcePortal = prefs.getBool("portal", false);
  prefs.end();
  if (!strlen(cfgDevName)) strcpy(cfgDevName, "anker757");
  if (!strlen(cfgMqttPort)) strcpy(cfgMqttPort, "1883");
}

void sanitizeName(char *s) {
  for (char *p = s; *p; p++) {
    if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '-')) *p = '_';
  }
  if (!strlen(s)) strcpy(s, "anker757");
}

void saveParamsCallback() {
  strlcpy(cfgMqttHost, pHost.getValue(), sizeof cfgMqttHost);
  strlcpy(cfgMqttPort, pPort.getValue(), sizeof cfgMqttPort);
  strlcpy(cfgMqttUser, pUser.getValue(), sizeof cfgMqttUser);
  strlcpy(cfgMqttPass, pPass.getValue(), sizeof cfgMqttPass);
  strlcpy(cfgDevName, pName.getValue(), sizeof cfgDevName);
  // trim
  String h = cfgMqttHost; h.trim(); strlcpy(cfgMqttHost, h.c_str(), sizeof cfgMqttHost);
  sanitizeName(cfgDevName);
  prefs.begin("anker757", false);
  prefs.putString("mqtt_host", cfgMqttHost);
  prefs.putString("mqtt_port", cfgMqttPort);
  prefs.putString("mqtt_user", cfgMqttUser);
  prefs.putString("mqtt_pass", cfgMqttPass);
  prefs.putString("dev_name", cfgDevName);
  prefs.end();
  // WiFiManager calls this before connecting to and storing the Wi-Fi network.
  // Never reboot here: wait until WiFiManager has finished closing the portal.
  portalParamsSaved = true;
  Serial.println("Config: portal MQTT settings saved; waiting for WiFiManager to finish");
}

void saveWifiCallback() {
  portalWifiAttempted = true;
}

bool checkBootButton() {
  pinMode(PIN_BOOT, INPUT_PULLUP);
  if (digitalRead(PIN_BOOT) != LOW) return false;
  Serial.println("BOOT button held, keep holding 5 s to open the setup portal...");
  uint32_t t0 = millis();
  while (digitalRead(PIN_BOOT) == LOW) {
    if (millis() - t0 >= 5000) {
      Serial.println("BOOT held 5 s: opening setup portal");
      return true;
    }
    delay(20);
  }
  return false;
}

// ---------------- Wi-Fi diagnostics ----------------
struct WifiDiagEvent {
  int event;
  uint32_t ms;
  char ssid[33];
  uint8_t bssid[6];
  int reason, channel, auth, rssi;
  uint32_t ip, gateway, subnet;
};
QueueHandle_t wifiDiagQueue = nullptr;
volatile uint32_t wifiDiagDropped = 0;
String wifiSavedSsid;
String wifiScanReport;
uint32_t wifiDisconnects = 0;
uint32_t wifiReconnects = 0;
int wifiLastReason = 0;
bool wifiDiagScanActive = false;
uint32_t wifiDiagScanStart = 0, wifiDiagLastScan = 0;

String diagMac(const uint8_t *m) {
  char b[18];
  snprintf(b, sizeof b, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
  return String(b);
}
const char *wifiAuthName(int a) {
  switch (a) {
    case 0: return "OPEN";
    case 1: return "WEP";
    case 2: return "WPA_PSK";
    case 3: return "WPA2_PSK";
    case 4: return "WPA_WPA2_PSK";
    case 5: return "WPA2_ENTERPRISE";
    case 6: return "WPA3_PSK";
    case 7: return "WPA2_WPA3_PSK";
    case 8: return "WAPI_PSK";
    case 9: return "OWE";
    case 10: return "WPA3_ENT_192";
    default: return "OTHER";
  }
}
const char *wifiStatusName(int v) {
  switch (v) {
    case WL_NO_SHIELD: return "NO_SHIELD/IDLE(255)";
    case WL_IDLE_STATUS: return "IDLE";
    case WL_NO_SSID_AVAIL: return "NO_SSID_AVAIL";
    case WL_SCAN_COMPLETED: return "SCAN_COMPLETED";
    case WL_CONNECTED: return "CONNECTED";
    case WL_CONNECT_FAILED: return "CONNECT_FAILED";
    case WL_CONNECTION_LOST: return "CONNECTION_LOST";
    case WL_DISCONNECTED: return "DISCONNECTED";
    default: return "UNKNOWN";
  }
}
String wifiReasonName(int r) {
  const char *n = WiFi.disconnectReasonName((wifi_err_reason_t)r);
  if (n && *n) return String(n);
  return String("UNKNOWN");
}

void onWifiDiagEvent(arduino_event_id_t event, arduino_event_info_t info) {
  WifiDiagEvent e = {};
  e.event = (int)event;
  e.ms = millis();
  switch (event) {
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
      const auto &d = info.wifi_sta_disconnected;
      memcpy(e.ssid, d.ssid, d.ssid_len > 32 ? 32 : d.ssid_len);
      memcpy(e.bssid, d.bssid, 6);
      e.reason = d.reason;
      e.rssi = d.rssi;
      break;
    }
    case ARDUINO_EVENT_WIFI_STA_CONNECTED: {
      const auto &c = info.wifi_sta_connected;
      memcpy(e.ssid, c.ssid, c.ssid_len > 32 ? 32 : c.ssid_len);
      memcpy(e.bssid, c.bssid, 6);
      e.channel = c.channel;
      e.auth = (int)c.authmode;
      break;
    }
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      e.ip = info.got_ip.ip_info.ip.addr;
      e.gateway = info.got_ip.ip_info.gw.addr;
      e.subnet = info.got_ip.ip_info.netmask.addr;
      break;
    case ARDUINO_EVENT_WIFI_STA_START:
    case ARDUINO_EVENT_WIFI_STA_STOP:
    case ARDUINO_EVENT_WIFI_STA_LOST_IP:
    case ARDUINO_EVENT_WIFI_STA_AUTHMODE_CHANGE:
    case ARDUINO_EVENT_WIFI_AP_START:
    case ARDUINO_EVENT_WIFI_AP_STOP:
      break;
    default:
      return;
  }
  if (!wifiDiagQueue || xQueueSend(wifiDiagQueue, &e, 0) != pdTRUE) wifiDiagDropped = wifiDiagDropped + 1;
}

void drainWifiDiag() {
  if (!wifiDiagQueue) return;
  WifiDiagEvent e;
  while (xQueueReceive(wifiDiagQueue, &e, 0) == pdTRUE) {
    unsigned long ms = (unsigned long)e.ms;
    switch (e.event) {
      case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
        wifiDisconnects++;
        wifiLastReason = e.reason;
        Serial.printf("WIFI[%lu ms] disconnected SSID='%s' BSSID=%s reason=%d (%s) RSSI=%d dBm disconnects=%lu\n",
                      ms, e.ssid, diagMac(e.bssid).c_str(), e.reason, wifiReasonName(e.reason).c_str(),
                      e.rssi, (unsigned long)wifiDisconnects);
        if (!portalRequested) {
          wifiReconnects++;
          Serial.printf("WIFI[%lu ms] automatic retry expected #%lu for SSID='%s' (auto-reconnect=%s)\n",
                        ms, (unsigned long)wifiReconnects, wifiSavedSsid.c_str(), WiFi.getAutoReconnect() ? "on" : "off");
        }
        break;
      case ARDUINO_EVENT_WIFI_STA_CONNECTED:
        Serial.printf("WIFI[%lu ms] associated SSID='%s' BSSID=%s channel=%d auth=%s; waiting for IP\n",
                      ms, e.ssid, diagMac(e.bssid).c_str(), e.channel, wifiAuthName(e.auth));
        break;
      case ARDUINO_EVENT_WIFI_STA_GOT_IP:
        Serial.printf("WIFI[%lu ms] got IP=%s gateway=%s subnet=%s hostname=%s\n", ms,
                      IPAddress(e.ip).toString().c_str(), IPAddress(e.gateway).toString().c_str(),
                      IPAddress(e.subnet).toString().c_str(), WiFi.getHostname() ? WiFi.getHostname() : "");
        break;
      default:
        Serial.printf("WIFI[%lu ms] event %s\n", ms, WiFi.eventName((arduino_event_id_t)e.event));
        break;
    }
  }
  if (wifiDiagDropped) {
    Serial.printf("WIFI diagnostic events dropped: %lu\n", (unsigned long)wifiDiagDropped);
    wifiDiagDropped = 0;
  }
}

void applyWifiRadio(const char *stage) {
  bool tx = WiFi.setTxPower(ANKER_WIFI_TX_POWER);
  for (int i = 0; !tx && i < 10; i++) {
    delay(50);
    tx = WiFi.setTxPower(ANKER_WIFI_TX_POWER);
  }
  bool sleep = WiFi.setSleep(false);
  // Pick the strongest AP for the SSID (mesh/multi-AP networks), not the first one found
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  bool host = WiFi.setHostname(MDNS_NAME);
  Serial.printf("WIFI radio (%s): tx power set=%s actual=%.2f dBm, sleep disabled=%s, hostname=%s set=%s\n",
                stage, tx ? "ok" : "FAILED", (int)WiFi.getTxPower() / 4.0,
                sleep ? "ok" : "FAILED", WiFi.getHostname() ? WiFi.getHostname() : "", host ? "ok" : "FAILED");
}

void loadWifiDiagSsid() {
  wifi_config_t conf = {};
  esp_err_t err = esp_wifi_get_config(WIFI_IF_STA, &conf);
  if (err == ESP_OK) {
    char b[33] = {};
    memcpy(b, conf.sta.ssid, 32);
    wifiSavedSsid = String(b);
  }
  memset(&conf, 0, sizeof conf);
  Serial.printf("WIFI saved SSID='%s' (read %s), STA MAC=%s\n", wifiSavedSsid.c_str(),
                esp_err_to_name(err), WiFi.macAddress().c_str());
}

void collectWifiScan(int16_t n) {
  String r;
  if (n < 0) {
    r = "WIFI scan failed\n";
  } else {
    int matches = 0, hidden = 0;
    for (int i = 0; i < n && i < 256; i++) {
      String name = WiFi.SSID(i);
      if (!name.length()) hidden++;
      bool target = name.length() && (name == WIFI_DIAG_SSID || name == wifiSavedSsid);
      if (!target) continue;
      matches++;
      char b[200];
      snprintf(b, sizeof b, "WIFI scan found SSID='%s' RSSI=%ld dBm channel=%ld auth=%s BSSID=%s\n",
               name.c_str(), (long)WiFi.RSSI(i), (long)WiFi.channel(i), wifiAuthName((int)WiFi.encryptionType(i)),
               WiFi.BSSIDstr(i).c_str());
      r += b;
    }
    for (int k = 0; k < 2; k++) {
      String name = k == 0 ? String(WIFI_DIAG_SSID) : wifiSavedSsid;
      if (!name.length() || (k == 1 && name == WIFI_DIAG_SSID)) continue;
      bool found = false;
      for (int i = 0; i < n && i < 256; i++) if (WiFi.SSID(i) == name) found = true;
      if (!found) r += "WIFI scan: SSID='" + name + "' NOT FOUND\n";
    }
    r += "WIFI scan complete: " + String((int)n) + " networks, " + String(matches) +
         " matching, " + String(hidden) + " hidden; scan completed at uptime " + String((unsigned long)(millis() / 1000)) + " s\n";
    WiFi.scanDelete();
  }
  wifiScanReport = r;
  Serial.print(r);
  wifiDiagLastScan = millis();
}

void initialWifiScan() {
  Serial.printf("WIFI scan starting for saved SSID='%s' and '%s'\n", wifiSavedSsid.c_str(), WIFI_DIAG_SSID);
  int16_t n = WiFi.scanNetworks(true, true);
  if (n == WIFI_SCAN_FAILED) {
    Serial.println("WIFI scan could not start");
    collectWifiScan(WIFI_SCAN_FAILED);
    return;
  }
  uint32_t start = millis();
  while ((n = WiFi.scanComplete()) == WIFI_SCAN_RUNNING && millis() - start < 10000) {
    readStation();
    drainWifiDiag();
    delay(20);
  }
  if (n == WIFI_SCAN_RUNNING) {
    esp_wifi_scan_stop();
    delay(100);
    WiFi.scanDelete();
    Serial.println("WIFI scan timed out");
    n = WIFI_SCAN_FAILED;
  }
  collectWifiScan(n);
}

void wifiDiagLoop() {
  drainWifiDiag();
  if (wifiDiagScanActive) {
    int16_t n = WiFi.scanComplete();
    if (n != WIFI_SCAN_RUNNING) {
      wifiDiagScanActive = false;
      collectWifiScan(n);
    } else if (millis() - wifiDiagScanStart > 10000) {
      wifiDiagScanActive = false;
      esp_wifi_scan_stop();
      collectWifiScan(WIFI_SCAN_FAILED);
    }
    return;
  }
  // Repeat the initial scan result as well, in case USB serial missed the boot output.
  static uint32_t lastRepeat = 0;
  if (millis() - wifiDiagLastScan >= 15000 && millis() - lastRepeat >= 15000) {
    lastRepeat = millis();
    // Rescan only when portal is not using the scanner, and try a few times early after boot.
    static int rescans = 0;
    // Avoid interrupting connection attempts with diagnostic rescans.
    if (!portalRequested && rescans < 3 && (WiFi.status() == WL_CONNECTED || wifiScanReport == "WIFI scan failed\n")) {
      rescans++;
      int16_t n = WiFi.scanNetworks(true, true);
      if (n != WIFI_SCAN_FAILED) {
        wifiDiagScanActive = true;
        wifiDiagScanStart = millis();
        return;
      }
      Serial.println("WIFI rescan could not start (station may be connecting); repeating previous result");
    }
    if (wifiScanReport.length()) {
      Serial.println("WIFI scan (previous result repeated):");
      Serial.print(wifiScanReport);
    }
    wifiDiagLastScan = millis();
  }
}

void printSummary(bool force) {
  static uint32_t last = 0;
  if (!force && millis() - last < 5000) return;
  last = millis();
  String s = "STATE ";
  s += dataStale() ? "[STALE] " : "[live] ";
  if (st.haveSoc) s += "SOC=" + String(st.soc) + "% ";
  if (st.haveSoc2) s += "(raw2=" + String(st.soc2) + ") ";
  if (st.haveRemain) s += "Remain=" + String(st.remainCap) + "mAh ";
  if (st.haveFull) s += "Full=" + String(st.fullCap) + "mAh ";
  if (st.haveVolt) s += "V=" + String(packV(), 3) + "V ";
  if (st.haveCurr) s += "I=" + String(currA(), 3) + "A ";
  if (st.haveVolt && st.haveCurr) s += "P=" + String(powerW(), 2) + "W ";
  if (st.haveRemain && st.haveVolt) s += "E=" + String(remainWh(), 1) + "Wh ";
  float tte = timeToEmptyH();
  if (tte >= 0) s += "TTE=" + String(tte, 1) + "h ";
  if (st.haveBatt) s += "Batt=" + String(st.battery) + " ";
  if (st.haveSys) s += "SysSta=" + sysHex() + " ";
  if (st.haveSysNum) s += "[" + String(st.sysNum) + "] ";
  if (st.haveSys) s += String("eco=") + (ecoOn() ? "ON" : "OFF") + " ";
  if (st.haveChg) s += "bmsChg=" + String(st.bmsChg) + " ";
  if (st.haveDis) s += "bmsDis=" + String(st.bmsDis) + " ";
  if (st.haveMinT) s += "MinT=" + String(st.minT) + " ";
  if (st.haveMaxT) s += "MaxT=" + String(st.maxT) + " ";
  if (st.haveMos) s += "Mos=" + String(st.mos) + " ";
  if (st.haveCellMax) s += "CellMax=" + String(st.cellMax) + "mV ";
  if (st.haveCellMin) s += "CellMin=" + String(st.cellMin) + "mV ";
  s += "lines=" + String(validLines) + "/" + String(totalLines);
  s += " | fw=" + String(FW_VERSION);
  const char *ynv[3] = {"OFF", "ON", "-"};
  s += String(" AC=") + ynv[st.haveSys ? ((st.sysSta & 0x0100) ? 1 : 0) : 2];
  s += String(" bit5=") + ynv[st.haveSys ? ((st.sysSta & 0x0020) ? 1 : 0) : 2];
  s += String(" car=") + ynv[st.haveSys ? ((st.sysSta & 0x0080) ? 1 : 0) : 2];
  s += String(" bit2=") + ynv[st.haveSys ? ((st.sysSta & 0x0004) ? 1 : 0) : 2];
  s += " inv_temp=";
  if (ex.haveInvTemp) s += String(ex.invTemp[0] / 10.0, 1) + "/" + String(ex.invTemp[1] / 10.0, 1) + "/" + String(ex.invTemp[2] / 10.0, 1) + "C";
  else s += "-";
  s += " inv_status=" + (ex.haveInvStatus ? String(ex.invStatus) : String("-"));
  s += " car_vout=" + (ex.haveCar ? String(ex.carVout) : String("-"));
  s += " last_event=" + (ex.haveEvent ? lastEventText() + " @" + String((unsigned long)ex.eventUptime) + "s" : String("-"));
  s += " last_error=" + (ex.errCount ? errorText(*recentError(0)) + " @" + String((unsigned long)recentError(0)->uptime) + "s" : String("-"));
  s += " error_count=" + String((unsigned long)ex.errorCount);
  Serial.println(s);
  String n = "NET   wifi=";
  if (portalRequested) n += "setup portal AP '" + String(AP_NAME) + "' at " + WiFi.softAPIP().toString();
  else if (WiFi.status() == WL_CONNECTED) n += "connected " + WiFi.SSID() + " ip=" + WiFi.localIP().toString() + " rssi=" + String(WiFi.RSSI());
  else n += "not connected";
  n += " mqtt=";
  n += mqttStateText();
  if (strlen(cfgMqttHost)) n += " (" + String(cfgMqttHost) + ":" + String(cfgMqttPort) + ")";
  Serial.println(n);
  Serial.printf("WIFI diag ssid='%s' status=%d (%s) IP=%s RSSI=%ld channel=%ld tx=%.2f dBm sleep=%s disconnects=%lu last_reason=%d (%s)\n",
                wifiSavedSsid.c_str(), (int)WiFi.status(), wifiStatusName((int)WiFi.status()),
                WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "-",
                (long)(WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0),
                (long)WiFi.channel(), (int)WiFi.getTxPower() / 4.0, WiFi.getSleep() ? "on" : "off",
                (unsigned long)wifiDisconnects, wifiLastReason,
                wifiLastReason ? wifiReasonName(wifiLastReason).c_str() : "none");
}

// Shared by initial setup, the dashboard reconfigure button, BOOT hold and fallback.
void openSetupPortal(const char *stage) {
  portalRequested = true;
  portalWifiAttempted = false;
  WiFi.mode(WIFI_AP);
  applyWifiRadio(stage);
  wm.startConfigPortal(AP_NAME);
  if (wm.getConfigPortalActive()) {
    Serial.printf("WiFi: setup portal active. Join '%s' and open http://192.168.4.1/\n", AP_NAME);
  } else {
    Serial.println("WiFi: setup portal failed to start");
  }
}

void finishSetupPortal() {
  if (!portalRequested || !portalWifiAttempted || wm.getConfigPortalActive()) return;
  portalWifiAttempted = false;
  drainWifiDiag();

  // The portal restores station mode when it closes. Check the actual driver storage.
  if (!(WiFi.getMode() & WIFI_STA)) WiFi.mode(WIFI_STA);
  bool saved = wm.getWiFiIsSaved();
  loadWifiDiagSsid();
  Serial.printf("WiFi: setup portal finished; saved credentials: %s; status=%d (%s); MQTT settings=%s\n",
                saved ? "yes" : "no", (int)WiFi.status(), wifiStatusName((int)WiFi.status()),
                portalParamsSaved ? "saved" : "unchanged");

  if (saved && WiFi.status() == WL_CONNECTED) {
    Serial.println("WiFi: credentials saved and connected; rebooting to apply Wi-Fi and MQTT settings");
    rebootAt = millis() + 800;
    if (!rebootAt) rebootAt = 1;
    return;
  }

  // Keep the saved MQTT settings and let the user correct the Wi-Fi details immediately.
  Serial.println("WiFi: setup connection failed; MQTT settings retained; reopening setup portal");
  openSetupPortal("setup portal retry");
}

void setup() {
  Serial.begin(115200);
  // Give USB serial a brief chance to attach so boot diagnostics are visible.
  uint32_t serialWait = millis();
  while (!Serial && millis() - serialWait < 1500) delay(10);
  pinMode(PIN_STATION_RX, INPUT);
  pinMode(PIN_CTR1, INPUT);
  pinMode(PIN_CTR2, INPUT);
  Serial1.setRxBufferSize(1024);
  Serial1.begin(115200, SERIAL_8N1, PIN_STATION_TX, -1);  // start RX only; TX must be explicitly enabled
  pinMode(PIN_STATION_RX, INPUT);
  stationTxEnabled = false;
  delay(300);
  Serial.println();
  Serial.printf("Anker 757 monitor fw %s\n", FW_VERSION);
  Serial.println("Station TX disabled. USB commands: tx enable | tx disable | tx <text> | txhex <hex bytes> | eol crlf|lf|cr|none | ctr <1|2> <hi|lo|z> | ctr read | status");

  chipId = String((uint32_t)(ESP.getEfuseMac() >> 24), HEX);
  bool bootPortal = checkBootButton();
  loadConfig();
  if (forcePortal) {
    prefs.begin("anker757", false);
    prefs.putBool("portal", false);
    prefs.end();
  }
  portalRequested = bootPortal || forcePortal;

  topicBase = String(cfgDevName);
  topicState = topicBase + "/state";
  topicAvail = topicBase + "/status";
  topicCmd = topicBase + "/cmd";

  pHost.setValue(cfgMqttHost, 64);
  pPort.setValue(cfgMqttPort, 6);
  pUser.setValue(cfgMqttUser, 64);
  pPass.setValue(cfgMqttPass, 64);
  pName.setValue(cfgDevName, 32);
  wm.addParameter(&pHead);
  wm.addParameter(&pHost);
  wm.addParameter(&pPort);
  wm.addParameter(&pUser);
  wm.addParameter(&pPass);
  wm.addParameter(&pName);
  wm.setSaveParamsCallback(saveParamsCallback);
  wm.setSaveConfigCallback(saveWifiCallback);
  wm.setTitle("Anker 757 Monitor Setup");
  wm.setConfigPortalBlocking(false);
  wm.setConnectTimeout(30);
  wm.setSaveConnectTimeout(30);
  wm.setSaveConnect(true);  // try the submitted network when the user saves
  wm.setConfigPortalTimeout(0);
  wm.setBreakAfterConfig(true);
  wm.setRestorePersistent(true);

  // The Wi-Fi driver must be initialised before the saved SSID can be read,
  // otherwise getWiFiIsSaved() reports stale/garbage data.
  wifiDiagQueue = xQueueCreate(32, sizeof(WifiDiagEvent));
  WiFi.onEvent(onWifiDiagEvent);
  // Leave persistent writes of new credentials to WiFiManager, which enables
  // storage while saving them and disables it during mode changes and scans.
  WiFi.setHostname(MDNS_NAME);
  WiFi.mode(WIFI_STA);
  applyWifiRadio("after STA mode");
  bool haveCreds = wm.getWiFiIsSaved();
  Serial.printf("WiFi: saved credentials: %s\n", haveCreds ? "yes" : "no");
  loadWifiDiagSsid();
  initialWifiScan();
  if (portalRequested || !haveCreds) {
    openSetupPortal("setup portal");
  } else {
    WiFi.mode(WIFI_STA);
    applyWifiRadio("before connect");
    wm.setEnableConfigPortal(false);
    Serial.printf("WIFI connect attempt 1: SSID='%s' hostname=%s\n", wifiSavedSsid.c_str(),
                  WiFi.getHostname() ? WiFi.getHostname() : "");
    wm.autoConnect();
    drainWifiDiag();
    Serial.printf("WIFI initial connect attempt returned: status=%d (%s) IP=%s\n", (int)WiFi.status(),
                  wifiStatusName((int)WiFi.status()), WiFi.localIP().toString().c_str());
    Serial.println("WiFi: connecting with saved credentials...");
  }

  mqtt.setBufferSize(8192);
  mqtt.setKeepAlive(30);
  mqtt.setSocketTimeout(3);
  if (strlen(cfgMqttHost)) mqtt.setServer(cfgMqttHost, atoi(cfgMqttPort));
  mqtt.setCallback(onMqttMessage);

  // WiFiManager runs its own web server on port 80 while the portal is active,
  // so our dashboard only starts once the portal is not in use.
  if (!portalRequested) startWeb();
  Serial.printf("Topics: state=%s status=%s discovery=homeassistant/<component>/anker757_%s/<object>/config\n",
                topicState.c_str(), topicAvail.c_str(), chipId.c_str());
}

uint32_t wifiLostSince = 0;

// ---------------- USB serial station commands ----------------
String usbCmd;
bool usbCmdOverflow = false;

void printUsbTxResult(const TxResult &r) {
  if (r.code != 200) {
    Serial.print("TX error: ");
    Serial.println(r.error);
  }
}

void printTxStatus() {
  Serial.printf("TX status: %s | GPIO2 | 115200 8N1 | eol=%s | fw=%s\n",
                stationTxEnabled ? "enabled" : "disabled (high-Z input)",
                stationEol.c_str(), FW_VERSION);
}

void printSummary(bool force = false);

void handleUsbCommand(const String &cmd) {
  if (!cmd.length()) return;
  if (cmd == "tx enable") setStationTx(true);
  else if (cmd == "tx disable") setStationTx(false);
  else if (cmd == "tx") printUsbTxResult(sendStationText("", stationEol));
  else if (cmd.startsWith("tx ")) printUsbTxResult(sendStationText(cmd.substring(3), stationEol));
  else if (cmd.startsWith("txhex ")) printUsbTxResult(sendStationHex(cmd.substring(6)));
  else if (cmd.startsWith("eol ")) {
    String e = cmd.substring(4);
    e.trim();
    if (eolBytes(e)) {
      stationEol = e;
      Serial.print("EOL set to ");
      Serial.println(stationEol);
    } else Serial.println("TX error: use eol crlf|lf|cr|none");
  } else if (cmd == "ctr" || cmd == "ctr read") {
    Serial.printf("CTR levels: ctr1(GPIO%d)=%d ctr2(GPIO%d)=%d\n", PIN_CTR1, digitalRead(PIN_CTR1), PIN_CTR2, digitalRead(PIN_CTR2));
  } else if (cmd.startsWith("ctr ")) {
    // ctr <1|2> <hi|lo|z>   (z = release, high-impedance input; default at boot)
    String a = cmd.substring(4); a.trim();
    int sp = a.indexOf(' ');
    int n = sp > 0 ? a.substring(0, sp).toInt() : 0;
    String st = sp > 0 ? a.substring(sp + 1) : "";
    st.trim();
    int pin = n == 1 ? PIN_CTR1 : (n == 2 ? PIN_CTR2 : -1);
    if (pin < 0 || !(st == "hi" || st == "lo" || st == "z")) {
      Serial.println("CTR error: use ctr <1|2> <hi|lo|z> or ctr read");
    } else {
      if (st == "z") pinMode(pin, INPUT);
      else { digitalWrite(pin, st == "hi" ? HIGH : LOW); pinMode(pin, OUTPUT); digitalWrite(pin, st == "hi" ? HIGH : LOW); }
      Serial.printf("CTR%d (GPIO%d) -> %s\n", n, pin, st.c_str());
      pushRing(rawLog, RAW_N, rawHead, rawCount, preciseStamp() + "  >> ctr" + String(n) + " " + st);
    }
  } else if (cmd == "status") {
    printTxStatus();
    printSummary(true);
  } else {
    Serial.println("Unknown command. Use: tx enable | tx disable | tx <text> | txhex <hex bytes> | eol crlf|lf|cr|none | ctr <1|2> <hi|lo|z> | ctr read | status");
  }
}

void readUsbCommands() {
  int budget = 1024;
  while (budget-- > 0 && Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r' || c == '\n') {
      if (usbCmdOverflow) Serial.println("TX error: USB command too long or invalid; discarded");
      else handleUsbCommand(usbCmd);
      usbCmd = "";
      usbCmdOverflow = false;
    } else if (c == '\b' || c == 127) {
      if (!usbCmdOverflow && usbCmd.length()) usbCmd.remove(usbCmd.length() - 1);
    } else if (c == 0 || usbCmd.length() >= 1536) {
      usbCmdOverflow = true;
    } else if (!usbCmdOverflow) {
      usbCmd += c;
    }
  }
}

// ---------------- HTTP station commands ----------------
void sendTxJson(const TxResult &r) {
  String j = "{\"ok\":";
  j += r.code == 200 ? "true" : "false";
  j += ",\"sent_hex\":\"" + r.sentHex + "\"";
  j += ",\"tx_enabled\":";
  j += stationTxEnabled ? "true" : "false";
  if (r.error.length()) {
    j += ",\"error\":\"" + jsonEscape(r.error) + "\"";
  }
  j += "}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(r.code, "application/json", j);
}

bool txCrossOrigin() {
  String origin = server.header("Origin");
  if (!origin.length()) return false;
  return origin != ("http://" + server.hostHeader());
}

void handleHttpTx() {
  if (txCrossOrigin()) { sendTxJson(txError(403, "Cross-origin request rejected")); return; }
  bool hasData = server.hasArg("data");
  bool hasHex = server.hasArg("hex");
  if (hasData == hasHex) {
    sendTxJson(txError(400, "Supply exactly one of data or hex"));
    return;
  }
  String eol = server.hasArg("eol") ? server.arg("eol") : stationEol;
  if (!eolBytes(eol)) {
    sendTxJson(txError(400, "Invalid eol; use crlf, lf, cr or none"));
    return;
  }
  if (hasHex) sendTxJson(sendStationHex(server.arg("hex")));  // raw bytes, no line ending
  else sendTxJson(sendStationText(server.arg("data"), eol));
}

void handleHttpTxEnable() {
  if (txCrossOrigin()) { sendTxJson(txError(403, "Cross-origin request rejected")); return; }
  String on = server.arg("on");
  if (!server.hasArg("on") || (on != "0" && on != "1")) {
    sendTxJson(txError(400, "Use on=1 or on=0"));
    return;
  }
  if (!setStationTx(on == "1")) sendTxJson(txError(500, "Could not change TX state"));
  else sendTxJson(TxResult());
}

void handleHttpControl() {
  if (txCrossOrigin()) { sendTxJson(txError(403, "Cross-origin request rejected")); return; }
  if (!server.hasArg("cmd")) { sendTxJson(txError(400, "Missing cmd")); return; }
  String id = server.arg("cmd");
  for (size_t i = 0; i < CONTROL_CMD_N; i++) {
    if (id == CONTROL_CMDS[i].id) {
      TxResult r = sendControlCmd(CONTROL_CMDS[i].code);
      String j = "{\"ok\":";
      j += r.code == 200 ? "true" : "false";
      j += ",\"sent_hex\":\"" + r.sentHex + "\"";
      j += ",\"name\":\"" + jsonEscape(String(CONTROL_CMDS[i].name)) + "\"";
      j += ",\"tx_enabled\":";
      j += stationTxEnabled ? "true" : "false";
      if (r.error.length()) j += ",\"error\":\"" + jsonEscape(r.error) + "\"";
      j += "}";
      server.sendHeader("Cache-Control", "no-store");
      server.send(r.code, "application/json", j);
      return;
    }
  }
  sendTxJson(txError(400, "Unknown cmd"));
}

void loop() {
  readUsbCommands();
  readStation();
  drainWifiDiag();
  wm.process();
  finishSetupPortal();
  if (webStarted) server.handleClient();

  if (!portalRequested) {
    if (WiFi.status() == WL_CONNECTED) {
      wifiLostSince = 0;
      startMdnsAndOta();
      if (otaStarted) ArduinoOTA.handle();
      mqttLoop();
    } else {
      // if saved Wi-Fi never comes back, fall back to the setup portal
      if (wifiLostSince == 0) wifiLostSince = millis();
      if (millis() - wifiLostSince > 180000) {
        Serial.println("WiFi: not connected for 3 min, rebooting into setup portal");
        prefs.begin("anker757", false);
        prefs.putBool("portal", true);
        prefs.end();
        ESP.restart();
      }
    }
  }

  if (rebootAt && (int32_t)(millis() - rebootAt) >= 0) {
    if (mqtt.connected()) {
      mqtt.publish(topicAvail.c_str(), "offline", true);
      mqtt.disconnect();
    }
    delay(100);
    ESP.restart();
  }

  wifiDiagLoop();
  updateLed();
  printSummary();
}
