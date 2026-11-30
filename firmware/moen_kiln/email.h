#pragma once
#include <EEPROM.h>
#include "config.h"

// Globals definert i moen_kiln.ino
extern DataPoint      fullLogBuf[];
extern uint16_t       fullLogHead;
extern uint16_t       fullLogCount;
extern const Profile* profile;
extern float          peakTemp;

// Where the report links for minute-resolution data. Override in config_secrets.h.
#ifndef CLOUD_DASHBOARD_URL
#define CLOUD_DASHBOARD_URL "https://milncloud.moenadvisory.no"
#endif

#define REPORT_ROW_INTERVAL_S 1800   // one table row per 30 min (+ segment starts)
extern unsigned long  firingStartMs;
extern float          currentTemp;

// ── EEPROM-helpers ────────────────────────────────────────────────────────────
static void eepStr(int addr, const char* s, int n) {
  for (int i = 0; i < n - 1; i++) {
    EEPROM.update(addr + i, (uint8_t)s[i]);
    if (!s[i]) break;
  }
  EEPROM.update(addr + n - 1, 0);
}

static void eepRead(int addr, char* buf, int n) {
  for (int i = 0; i < n - 1; i++) {
    uint8_t b = EEPROM.read(addr + i);
    if (b == 0) { buf[i] = 0; break; }
    if (b < 0x20 || b > 0x7E) { buf[0] = 0; break; }  // uinitialisert EEPROM (0xFF e.l.)
    buf[i] = (char)b;
  }
  buf[n - 1] = 0;
}

void saveEmailConfig(const char* key, const char* to, const char* cc, const char* frm) {
  eepStr(EEPROM_API_KEY,    key, 50);
  eepStr(EEPROM_EMAIL_TO,   to,  50);
  eepStr(EEPROM_EMAIL_CC,   cc,  50);
  eepStr(EEPROM_EMAIL_FROM, frm, 50);
}

void loadEmailConfig(char* key, char* to, char* cc, char* frm) {
  eepRead(EEPROM_API_KEY,    key, 50);
  eepRead(EEPROM_EMAIL_TO,   to,  50);
  eepRead(EEPROM_EMAIL_CC,   cc,  50);
  eepRead(EEPROM_EMAIL_FROM, frm, 50);

  // Fall back to defaults if not set
  if (!key[0]) strncpy(key, DEFAULT_API_KEY,    49);
  if (!to[0])  strncpy(to,  DEFAULT_EMAIL_TO,   49);
  if (!frm[0]) strncpy(frm, DEFAULT_EMAIL_FROM, 49);
}

// One-time migration (#108): the stored sender/API key predate the move to
// Resend from kirkejakten.no and are rejected. Clear them once so the compiled
// defaults from config_secrets.h apply; recipient and CC are kept. Values saved
// later from the web UI are left alone (the version byte is then already set).
void migrateEmailConfig() {
  if (EEPROM.read(EEPROM_EMAIL_CFG_VER) == EMAIL_CFG_VER) return;
  EEPROM.update(EEPROM_API_KEY,    0);
  EEPROM.update(EEPROM_EMAIL_FROM, 0);
  EEPROM.update(EEPROM_EMAIL_CFG_VER, EMAIL_CFG_VER);
  Serial.println(F("Email: config migrated to compiled defaults (#108)"));
}

// ── URL-dekoder (for settings POST body) ──────────────────────────────────────
static String urlDecode(const String& s) {
  String r = "";
  for (int i = 0; i < (int)s.length(); i++) {
    if (s[i] == '+') r += ' ';
    else if (s[i] == '%' && i + 2 < (int)s.length()) {
      char hex[3] = { s[i+1], s[i+2], 0 };
      r += (char)strtol(hex, nullptr, 16);
      i += 2;
    } else r += s[i];
  }
  return r;
}

static String formParam(const String& body, const String& key) {
  String search = key + "=";
  int start = body.indexOf(search);
  if (start < 0) return "";
  start += search.length();
  int end = body.indexOf('&', start);
  return urlDecode(body.substring(start, end < 0 ? body.length() : end));
}

// ── Streaming write helpers (to-pass: telle bytes, så sende) ─────────────────
static bool           _stCount = false;
static unsigned long  _stBytes = 0;
static WiFiSSLClient* _stCl    = nullptr;
static char           _stBuf[256];
static int            _stBufN  = 0;

static void _stFlush() {
  if (_stCount || !_stBufN || !_stCl) { _stBufN = 0; return; }
  _stCl->write((const uint8_t*)_stBuf, _stBufN);
  _stBufN = 0;
}
static void _stCh(char c) {
  if (_stCount) { _stBytes++; return; }
  _stBuf[_stBufN++] = c;
  if (_stBufN >= 250) _stFlush();
}
static void _stS(const char* s) { while (*s) _stCh(*s++); }
static void _stN(unsigned int v) { char b[8]; snprintf(b,sizeof(b),"%u",v); _stS(b); }
static void _stEsc(const char* s) {   // JSON-escape
  while (*s) {
    if      (*s == '"')  { _stCh('\\'); _stCh('"'); }
    else if (*s == '\\') { _stCh('\\'); _stCh('\\'); }
    else if (*s == '\n') { _stCh('\\'); _stCh('n');  }
    else                 _stCh(*s);
    s++;
  }
}

// ── Report data source ───────────────────────────────────────────────────────
// The report covers the whole firing from the full log (#110): either the live
// ring buffer in RAM, or the chronological copy saved to EEPROM when WiFi was
// down at the end of the firing. Reading the saved copy straight from EEPROM
// leaves the live buffers untouched.
static bool     _rpFromEeprom = false;
static uint16_t _rpCount      = 0;

static DataPoint _rpPoint(uint16_t i) {
  DataPoint dp;
  if (_rpFromEeprom) {
    EEPROM.get(EEPROM_PENDING_LOG + (int)i * (int)sizeof(DataPoint), dp);
  } else {
    uint16_t start = (fullLogCount == FULL_LOG_SIZE) ? fullLogHead % FULL_LOG_SIZE : 0;
    dp = fullLogBuf[(start + i) % FULL_LOG_SIZE];
  }
  return dp;
}

// ── Generer hele e-post-body (kalles to ganger: telle + sende) ───────────────
static void _genBody(const char* fromA, const char* toA, const char* ccA,
                     const Profile* prof, unsigned long totalSec, uint16_t maxT) {
  char buf[32];

  // JSON wrapper
  _stS("{\"from\":\""); _stS(fromA); _stS("\"");
  _stS(",\"to\":[\"");  _stS(toA);   _stS("\"]");
  if (ccA[0]) { _stS(",\"cc\":[\""); _stS(ccA); _stS("\"]"); }
  _stS(",\"subject\":\"Firing complete");
  if (prof) { _stS(" - "); _stS(prof->name); }
  _stS("\",\"html\":\"");

  // HTML start
  _stEsc("<div style='font-family:sans-serif;background:#111;color:#eee;"
         "padding:20px;max-width:640px;margin:0 auto'>");
  _stEsc("<h1 style='color:#ff7700;margin:0 0 14px;font-size:1.3em'>"
         "Moen Kiln &ndash; Firing complete</h1>");

  // Sammendragstabell
  _stEsc("<table cellpadding='6' cellspacing='0' style='border-collapse:collapse;"
         "margin-bottom:18px'>");
  if (prof) {
    _stEsc("<tr><td style='color:#888;padding-right:24px'>Profile</td>"
           "<td><b>"); _stEsc(prof->name); _stEsc("</b></td></tr>");
  }
  snprintf(buf, sizeof(buf), "%dh %dm", (int)(totalSec/3600),(int)((totalSec%3600)/60));
  _stEsc("<tr><td style='color:#888'>Total time</td><td><b>"); _stEsc(buf); _stEsc("</b></td></tr>");
  snprintf(buf, sizeof(buf), "%u", maxT);
  _stEsc("<tr><td style='color:#888'>Max temperature</td><td><b>"); _stEsc(buf);
  _stEsc(" &deg;C</b></td></tr></table>");

  // Table-based bar chart (SVG is stripped by Gmail and unsupported in Outlook)
  const uint16_t n = _rpCount;
  if (n >= 2) {
    float yMax = 0, yMin = 9999;
    for (uint16_t i = 0; i < n; i++) {
      DataPoint dp = _rpPoint(i);
      if (dp.temp == 0xFFFF) continue;   // TC error sentinel
      if (dp.temp > yMax) yMax = dp.temp;
      if (dp.temp < yMin) yMin = dp.temp;
    }
    if (yMin > yMax) { yMin = 0; yMax = 100; }
    yMax += 30; yMin = (yMin > 30) ? yMin - 30 : 0;
    float yr = yMax - yMin;

    const int N_BARS  = (n < 30) ? n : 30;
    const int CHART_H = 100;

    _stEsc("<table cellpadding='0' cellspacing='1' bgcolor='#222' "
           "style='margin-bottom:18px' width='420'><tr>");
    for (int b = 0; b < N_BARS; b++) {
      DataPoint dp = _rpPoint((uint16_t)((long)b * (n - 1) / (N_BARS - 1)));
      int bh = (dp.temp == 0xFFFF) ? 1
             : (yr > 0) ? (int)(((float)dp.temp - yMin) / yr * CHART_H) : CHART_H / 2;
      if (bh < 1)       bh = 1;
      if (bh > CHART_H) bh = CHART_H;
      int sh = CHART_H - bh;
      _stEsc("<td valign='bottom' width='13'>"
             "<table cellpadding='0' cellspacing='0'>");
      if (sh > 0) {
        snprintf(buf, sizeof(buf), "%d", sh);
        _stEsc("<tr><td bgcolor='#222' height='"); _stEsc(buf);
        _stEsc("' width='13'>&nbsp;</td></tr>");
      }
      snprintf(buf, sizeof(buf), "%d", bh);
      _stEsc("<tr><td bgcolor='#ff7700' height='"); _stEsc(buf);
      _stEsc("' width='13'>&nbsp;</td></tr>");
      _stEsc("</table></td>");
    }
    _stEsc("</tr></table>");
  }

  // Temperature table: one row per 30 min, plus the first point of each
  // segment and the last point, so the whole firing fits on a phone screen.
  if (n > 0) {
    _stEsc("<h2 style='color:#ff7700;margin:0 0 8px;font-size:1em'>Temperature log</h2>");
    _stEsc("<table cellpadding='5' cellspacing='0' style='border-collapse:collapse;"
           "width:100%;font-size:12px'>");
    _stEsc("<tr style='background:#333;color:#ff7700'>"
           "<th style='text-align:left'>Segment</th>"
           "<th>Time</th>"
           "<th>Temp</th>"
           "<th>Target</th></tr>");
    uint16_t rows = 0, lastRowSec = 0;
    uint8_t  prevSeg = 0xFF;
    for (uint16_t i = 0; i < n; i++) {
      DataPoint dp = _rpPoint(i);
      uint8_t seg = dp.segIdx & 0x7F;
      bool show = (i == 0) || (i == n - 1) || (seg != prevSeg)
               || (dp.sec - lastRowSec >= REPORT_ROW_INTERVAL_S);
      prevSeg = seg;
      if (!show) continue;
      lastRowSec = dp.sec;
      const char* sn = (prof && seg < prof->segCount) ? prof->segments[seg].name : "?";
      snprintf(buf, sizeof(buf), "%02d:%02d",
               (int)(dp.sec/3600), (int)((dp.sec%3600)/60));
      _stEsc(rows++ % 2 == 0 ? "<tr style='background:#1e1e1e'>" : "<tr style='background:#242424'>");
      _stEsc("<td>"); _stEsc(sn); _stEsc("</td>");
      _stEsc("<td style='text-align:center;font-variant-numeric:tabular-nums'>");
      _stEsc(buf); _stEsc("</td>");
      _stEsc("<td style='text-align:right'>");
      if (dp.temp == 0xFFFF) _stEsc("ERR"); else { _stN(dp.temp); _stEsc("&deg;C"); }
      _stEsc("</td>");
      _stEsc("<td style='text-align:right'>"); _stN(dp.sp);   _stEsc("&deg;C</td>");
      _stEsc("</tr>");
    }
    _stEsc("</table>");
  }

  _stEsc("<p style='color:#888;font-size:12px;margin:16px 0 0'>"
         "Minute-by-minute data: <a style='color:#ff7700' href='" CLOUD_DASHBOARD_URL "'>"
         "MilnCloudLog</a></p>");

  _stEsc("</div>");
  _stS("\"}");
}

// ── Rapport-generator ─────────────────────────────────────────────────────────
// fromEeprom: read the log from the saved pending report instead of RAM.
void sendFiringReportFrom(const Profile* prof, unsigned long totalSec, uint16_t maxT,
                          bool fromEeprom, uint16_t count) {
  char apiKey[50]={0}, toAddr[50]={0}, ccAddr[50]={0}, fromAddr[50]={0};
  loadEmailConfig(apiKey, toAddr, ccAddr, fromAddr);
  if (!apiKey[0] || !toAddr[0] || !fromAddr[0]) {
    Serial.println(F("Email: not configured")); return;
  }

  _rpFromEeprom = fromEeprom;
  _rpCount      = count;

  // Pass 1: tell opp Content-Length uten å sende noe
  _stCount = true; _stBytes = 0;
  _genBody(fromAddr, toAddr, ccAddr, prof, totalSec, maxT);
  unsigned long contentLen = _stBytes;
  Serial.print(F("Email: body ")); Serial.print(contentLen); Serial.println(F(" bytes"));

  // Koble til
  WiFiSSLClient client;
  Serial.println(F("Email: connecting to api.resend.com..."));
  if (!client.connect("api.resend.com", 443)) {
    Serial.println(F("Email: connection failed")); return;
  }

  // Send headers
  client.print(F("POST /emails HTTP/1.1\r\n"));
  client.print(F("Host: api.resend.com\r\n"));
  client.print(F("Content-Type: application/json\r\n"));
  client.print(F("Authorization: Bearer ")); client.print(apiKey); client.print(F("\r\n"));
  client.print(F("Content-Length: ")); client.print(contentLen); client.print(F("\r\n"));
  client.print(F("Connection: close\r\n\r\n"));

  // Pass 2: send body
  _stCount = false; _stCl = &client; _stBufN = 0;
  _genBody(fromAddr, toAddr, ccAddr, prof, totalSec, maxT);
  _stFlush();

  // Les svar
  unsigned long t0 = millis();
  String line = "";
  bool logged = false;
  while (client.connected() && millis()-t0 < 15000) {
    while (client.available()) {
      char c = client.read();
      if (c == '\n') {
        if (!logged && line.length()>0) {
          Serial.print(F("Email response: ")); Serial.println(line); logged=true;
        }
        line = "";
      } else if (c != '\r' && line.length()<100) line += c;
    }
  }
  client.stop();
  Serial.println(F("Email: done"));
}

// Report for the firing that just ended, from the live full log.
void sendFiringReport() {
  unsigned long totalSec = (firingStartMs > 0) ? (millis() - firingStartMs) / 1000UL : 0;
  sendFiringReportFrom(profile, totalSec, (uint16_t)(peakTemp + 0.5f), false, fullLogCount);
}
