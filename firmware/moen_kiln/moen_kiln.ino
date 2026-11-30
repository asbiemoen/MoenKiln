// Moen Kiln – Arduino Uno R4 WiFi
// 2026-11-30  Web UI: tap a profile to see its steps and schedule graph (#111)
// 2026-11-30  Firing report covers the whole firing from the 10 min full log (#110)
// 2026-11-30  Email: one-time EEPROM migration to Resend defaults (#108)
// 2026-11-30  Keep PID integral across up-ramp/hold segment changes (#106)
// 2026-08-24  Allow custom profile segments down to 20 C (#99)
// 2026-07-21  Add built-in profiles: Heating Hot + Drying Glaze (#94)
// 2026-07-01  Add built-in profiles: Iris lustre + Heating (#90)
// 2026-06-30  Runtime-configurable TC gain via web UI, persisted in EEPROM (#88)
// 2026-06-30  Controlled cooling: PID drives elements on descending ramps (#85)
// 2026-06-30  Log UI: newest entry first + 4 min auto-refresh (#86)
// 2026-06-24  TC gain calibration (#81) + ceiling plateau / heating-fault handling (#83)

#include <SPI.h>
#include <Adafruit_MAX31855.h>
#include <WiFiS3.h>
#include "ArduinoGraphics.h"
#include "Arduino_LED_Matrix.h"
#include "config.h"
#include "profiles.h"
#include "custom_profiles.h"
#include "web_ui.h"
#include "led_display.h"
#include "email.h"
#include "cloud_log.h"
#include "tc_log.h"

void triggerAlarm(const __FlashStringHelper* alarmMsg, uint8_t evType = EV_ERR_TERMO);

// ── Hardware ──────────────────────────────────────────────────────────────────
Adafruit_MAX31855 tc(PIN_CS_THERMO);
ArduinoLEDMatrix  ledMatrix;

// ── State machine ─────────────────────────────────────────────────────────────
enum State { IDLE, RAMPING, HOLDING, FREE_COOL, COMPLETE, ESTOPPED, ERR };
State kilnState = IDLE;

// ── Sensor ────────────────────────────────────────────────────────────────────
float currentTemp = 0.0f;
float prevTemp    = 0.0f;   // forrige avlesning for delta-beregning
float peakTemp    = 0.0f;   // høyeste temperatur i denne brenningen
float tcGain      = TC_GAIN; // live TC gain; default fra config.h, overstyres fra EEPROM (#88)

// ── Aktiv profil ──────────────────────────────────────────────────────────────
const Profile*  profile      = nullptr;
uint8_t         segIdx       = 0;
float           segStartTemp = 0.0f;
unsigned long   segStartMs   = 0;
unsigned long   holdStartMs  = 0;

// Ceiling-plateau & heating-fault tracking (issue #83). 0 ms = uninitialised.
float           stallRefTemp  = 0.0f;
unsigned long   stallRefMs    = 0;
float           noHeatRefTemp = 0.0f;
unsigned long   noHeatRefMs   = 0;

// ── PID ───────────────────────────────────────────────────────────────────────
float setpoint   = 0.0f;
float pidOutput  = 0.0f;
float pidI       = 0.0f;
float pidLastErr = 0.0f;
unsigned long pidLastMs = 0;

// ── Relay-vindu ───────────────────────────────────────────────────────────────
unsigned long relayWinMs = 0;

// ── Timing ────────────────────────────────────────────────────────────────────
unsigned long lastSampleMs = 0;

// ── Nødstopp-interrupt ────────────────────────────────────────────────────────
volatile bool          estopFlag      = false;
volatile unsigned long estopLastMs    = 0;
bool                   estopAnnounced = false;

void onEstop() {
  unsigned long now = millis();
  if (now - estopLastMs < 300) return;
  estopLastMs = now;
  digitalWrite(PIN_RELAY, LOW);
  estopFlag = true;
}

// Startknapp-interrupt – setter flagg umiddelbart uansett hva loop gjør
volatile bool btnStartFlag = false;
void onBtnStart() { btnStartFlag = true; }

// ── WiFi og webserver ─────────────────────────────────────────────────────────
WiFiServer httpServer(WEB_PORT);

// ── Data-logg ─────────────────────────────────────────────────────────────────
DataPoint     logBuf[LOG_SIZE];          // detaljlogg: 15 sek, siste 2 timer (RAM)
uint16_t      logHead  = 0;
uint16_t      logCount = 0;
unsigned long firingStartMs  = 0;
unsigned long lastLogMs      = 0;

DataPoint     fullLogBuf[FULL_LOG_SIZE]; // fulllogg: 10 min, hele brenningen (RAM + EEPROM)
uint16_t      fullLogHead  = 0;
uint16_t      fullLogCount = 0;
unsigned long lastFullLogMs = 0;

Event         eventLog[EVENT_LOG_SIZE];
uint8_t       eventCount = 0;

// ── LED-display ───────────────────────────────────────────────────────────────
uint8_t       displayScreen   = 0;    // 0=navn 1=temp 2=P:hh:mm 3=T:hh:mm
unsigned long displayScreenMs = 0;
bool          matrixDone      = false;
bool          showingIP   = true;  // vis IP-adresse til noen besøker siden eller 30 s har gått
unsigned long ipShowMs   = 0;     // tidsstempel for første WiFi-connect
bool    serverReady      = false; // satt etter at HTTP-server er oppe
bool    reportSent       = false; // hindrer dobbel utsending per brenning
bool    manualRelay      = false; // manuell reléstyring i IDLE
uint8_t firingId         = 0;    // økes ved ny brenning – brukes av GUI til å tømme graf
bool    cancelHeld       = false; // startknapp holdes inne under brenning
unsigned long stoppedMs  = 0;    // tidsstempel for "stanset"-bekreftelse på display
bool     sensorMissing = false; // MAX31855 ikke tilkoblet eller feiler
uint32_t tcWindow      = 0xFFFFF; // siste 20 avlesninger, bit 1=gyldig 0=ERR (init: anta OK)
bool     tcLogActive   = false; // kontinuerlig TC-logging til Azure
bool     tcLogError    = false; // siste Azure-batch feilet
unsigned long testTimeoutMs  = 0; // non-zero under Config Test: fires at firingStartMs + 4 h
unsigned long lastWifiRetryMs = 0; // last time we attempted a reconnect


// ─────────────────────────────────────────────────────────────────────────────
void setup() {
  // Relay LOW first — pin floats high-Z before pinMode, relay must not fire
  pinMode(PIN_RELAY, OUTPUT);
  digitalWrite(PIN_RELAY, LOW);

  // matrixBegin() wakes the ESP32-S3; call it before Serial.begin() so
  // boot bytes are discarded rather than forwarded to the Serial Monitor
  matrixBegin();
  delay(1500);

  Serial.begin(115200);

  pinMode(LEDR, OUTPUT); digitalWrite(LEDR, HIGH);  // aktiv lav – start av
  pinMode(LEDG, OUTPUT); digitalWrite(LEDG, HIGH);
  pinMode(LEDB, OUTPUT); digitalWrite(LEDB, HIGH);

  pinMode(PIN_ESTOP, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(PIN_ESTOP), onEstop, FALLING);

  pinMode(PIN_BTN_START, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(PIN_BTN_START), onBtnStart, FALLING);

  Serial.println(F("=== Moen Kiln ==="));
  Serial.print(F("Pins: relay=")); Serial.print(PIN_RELAY);
  Serial.print(F(" estop=")); Serial.print(PIN_ESTOP);
  Serial.print(F(" start=")); Serial.println(PIN_BTN_START);

  if (!tc.begin()) {
    Serial.println(F("WARNING: No MAX31855 connected"));
    sensorMissing = true;
  } else {
    Serial.println(F("MAX31855 OK"));
    delay(200);
    readTemp();
    if (sensorMissing) {
      Serial.println(F("WARNING: No MAX31855 connected"));
    } else {
      Serial.print(F("Temp: ")); Serial.print(currentTemp, 1); Serial.println(F("C"));
    }
  }

  loadPersistentLog();
  loadCustomProfiles();
  loadTcGain();
  migrateEmailConfig();
  setupWiFi();
  cloudLogInit();

  relayWinMs = millis();
  pidLastMs  = millis();
  printHelp();

  if (WiFi.status() == WL_CONNECTED) loadAndSendPendingReport();
}

// ─────────────────────────────────────────────────────────────────────────────
void loop() {
  if (btnStartFlag) {   // satt av interrupt – umiddelbar respons uavhengig av HTTP-blokkering
    btnStartFlag = false;
    matrixClear();
    showingIP = false;
  }
  handleSerial();
  maybeReconnectWiFi();
  handleHTTP();
  checkStartButton();

  if (estopFlag) {
    handleEstop();
    updateLED();
    return;
  }

  unsigned long now = millis();
  if (now - lastSampleMs >= SAMPLE_MS) {
    prevTemp     = currentTemp;
    lastSampleMs = now;
    readTemp();
    tick();
    printStatus();
    logData();
    maybeSendCloudPoint(now);
    cloudLogTick(now);
    tcLogTick(now);
    updateLED();

  }

  updateRelay();
  updateStatusLED();
}

// ── TC gain-kalibrering (runtime, #88) ────────────────────────────────────────
void loadTcGain() {
  if (EEPROM.read(EEPROM_TCGAIN_FLAG) == 0x47) {
    float g; EEPROM.get(EEPROM_TCGAIN_VAL, g);
    if (g >= TC_GAIN_MIN && g <= TC_GAIN_MAX) { tcGain = g; return; }
  }
  tcGain = TC_GAIN;   // fersk enhet eller ugyldig lagret verdi → fabrikkstandard
}

void saveTcGain(float g) {
  tcGain = constrain(g, TC_GAIN_MIN, TC_GAIN_MAX);
  EEPROM.put(EEPROM_TCGAIN_VAL, tcGain);
  EEPROM.update(EEPROM_TCGAIN_FLAG, 0x47);
}

// ── Temperaturlesing ──────────────────────────────────────────────────────────
void readTemp() {
  double t = tc.readCelsius();
  bool valid = !isnan(t);

  // Sliding window: 20 siste avlesninger, bit=1 er gyldig. Alarm hvis <3 gyldige av 20.
  tcWindow = ((tcWindow << 1) | (valid ? 1u : 0u)) & 0xFFFFF;
  uint8_t goodCount = (uint8_t)__builtin_popcount(tcWindow);

  if (!valid) {
    Serial.print(F("TC: bad read (")); Serial.print(goodCount); Serial.println(F("/20 good)"));
    if (kilnState == RAMPING || kilnState == HOLDING || kilnState == FREE_COOL)
      forceLogPoint();
  }

  sensorMissing = (goodCount < 3);
  if (sensorMissing && kilnState != IDLE)
    triggerAlarm(F("Thermocouple error"));

  if (valid) {
    currentTemp = (float)t * tcGain;  // runtime cone-derived calibration, see config.h / #81 / #88
    if (currentTemp > peakTemp) peakTemp = currentTemp;
  }
}

// ── Hoved-tick ────────────────────────────────────────────────────────────────
void tick() {
  if (testTimeoutMs > 0 && millis() >= testTimeoutMs &&
      (kilnState == RAMPING || kilnState == HOLDING || kilnState == FREE_COOL)) {
    testTimeoutMs = 0;
    Serial.println(F("=== CONFIG TEST: 4h timeout – sending report ==="));
    logEvent(EV_FERDIG);
    kilnState = COMPLETE; pidOutput = 0;
    digitalWrite(PIN_RELAY, LOW);
    maybeSendReport();
    cloudLogEndFiring("completed");
    return;
  }
  switch (kilnState) {
    case RAMPING:   tickRamping();  break;
    case HOLDING:   tickHolding();  break;
    case FREE_COOL: tickFreeCool(); break;
    default:        pidOutput = 0;  break;
  }
}

void tickRamping() {
  const Segment& seg = profile->segments[segIdx];
  float elapsed = (millis() - segStartMs) / 1000.0f;
  bool  rampUp  = (seg.targetTemp >= segStartTemp);
  float rate    = seg.ratePerHour;

  if (rampUp) {
    setpoint = segStartTemp + (rate / 3600.0f) * elapsed;
    setpoint = min(setpoint, seg.targetTemp);
  } else {
    setpoint = segStartTemp - (rate / 3600.0f) * elapsed;
    setpoint = max(setpoint, seg.targetTemp);
  }

  if (setpoint == seg.targetTemp) {
    bool atTarget = rampUp ? (currentTemp >= seg.targetTemp - 2.0f)
                           : (currentTemp <= seg.targetTemp + 2.0f);

    // Ceiling plateau (#83): on an up-ramp, if the kiln drives near full power
    // but temperature has stopped rising, treat the target as reached so the
    // firing advances instead of hanging forever. Window resets while climbing.
    bool plateau = false;
    if (rampUp && !atTarget) {
      if (stallRefMs == 0 || currentTemp >= stallRefTemp + STALL_RISE_C) {
        stallRefMs = millis(); stallRefTemp = currentTemp;   // (re)start window
      } else if (pidOutput >= STALL_MIN_DUTY &&
                 millis() - stallRefMs >= STALL_WINDOW_MS) {
        plateau = true;
        logEvent(EV_PLATEAU);
        Serial.print(F("Plateau at ceiling (")); Serial.print(currentTemp, 0);
        Serial.print(F("C / target ")); Serial.print(seg.targetTemp, 0);
        Serial.println(F("C) – advancing"));
      }
    }

    if (atTarget || plateau) {
      if (seg.holdMin > 0) {
        kilnState = HOLDING; holdStartMs = millis();
        logEvent(EV_HOLD);
        Serial.print(F("Hold: ")); Serial.println(seg.name);
      } else { nextSegment(); }
      return;
    }
  }

  // Controlled cooling (#85): a descending ramp must drive the elements to hold
  // the programmed cooling rate, exactly like an up-ramp. computePID returns 0 on
  // its own when the kiln is above setpoint (cooling too slow), so no direction
  // special-case is needed here. Pure free-fall stays in FREE_COOL (rate == 0).
  pidOutput = computePID(setpoint, currentTemp);
  checkAlarms();
}

void tickHolding() {
  const Segment& seg = profile->segments[segIdx];
  setpoint  = seg.targetTemp;
  pidOutput = computePID(setpoint, currentTemp);

  unsigned long holdMs = (unsigned long)seg.holdMin * 60000UL;
  if (millis() - holdStartMs >= holdMs) nextSegment();
  checkAlarms();
}

void tickFreeCool() {
  pidOutput = 0;
  if (currentTemp <= profile->segments[segIdx].targetTemp + 5.0f) nextSegment();
  checkAlarms();
}

void savePendingReport() {
  unsigned long totalSec = (firingStartMs > 0) ? (millis()-firingStartMs)/1000UL : 0;
  uint16_t maxT = (uint16_t)(peakTemp + 0.5f);
  uint8_t profIdx = 0;
  for (uint8_t i = 0; i < PROFILE_COUNT; i++) if (profile == &PROFILES[i]) profIdx = i;

  // Skriv metadata
  EEPROM.update(EEPROM_PENDING_PROF, profIdx);
  EEPROM.update(EEPROM_PENDING_SEC+0, (totalSec >> 24) & 0xFF);
  EEPROM.update(EEPROM_PENDING_SEC+1, (totalSec >> 16) & 0xFF);
  EEPROM.update(EEPROM_PENDING_SEC+2, (totalSec >>  8) & 0xFF);
  EEPROM.update(EEPROM_PENDING_SEC+3, (totalSec      ) & 0xFF);
  EEPROM.update(EEPROM_PENDING_MAXT+0, (maxT >> 8) & 0xFF);
  EEPROM.update(EEPROM_PENDING_MAXT+1, (maxT     ) & 0xFF);
  EEPROM.update(EEPROM_PENDING_LCNT+0, (fullLogCount >> 8) & 0xFF);
  EEPROM.update(EEPROM_PENDING_LCNT+1, (fullLogCount     ) & 0xFF);

  // Write the full log (whole firing, #110) in chronological order
  uint16_t start = (fullLogCount == FULL_LOG_SIZE) ? fullLogHead % FULL_LOG_SIZE : 0;
  for (uint16_t i = 0; i < fullLogCount; i++) {
    DataPoint dp = fullLogBuf[(start + i) % FULL_LOG_SIZE];
    EEPROM.put(EEPROM_PENDING_LOG + (int)i * (int)sizeof(DataPoint), dp);
  }

  EEPROM.update(EEPROM_PENDING_FLAG, 0x42);  // sett flagg til slutt
  Serial.println(F("Email: report saved to EEPROM"));
}

void loadAndSendPendingReport() {
  if (EEPROM.read(EEPROM_PENDING_FLAG) != 0x42) { Serial.println(F("Email: no pending report")); return; }
  // A WiFi reconnect can happen mid-firing; wait until the kiln is idle.
  if (kilnState == RAMPING || kilnState == HOLDING || kilnState == FREE_COOL) return;

  uint8_t profIdx = EEPROM.read(EEPROM_PENDING_PROF);
  uint16_t lcnt = ((uint16_t)EEPROM.read(EEPROM_PENDING_LCNT+0) << 8)
                | (uint16_t)EEPROM.read(EEPROM_PENDING_LCNT+1);
  uint16_t maxT = ((uint16_t)EEPROM.read(EEPROM_PENDING_MAXT+0) << 8)
                | (uint16_t)EEPROM.read(EEPROM_PENDING_MAXT+1);
  unsigned long tsec = (unsigned long)EEPROM.read(EEPROM_PENDING_SEC+0) << 24
                     | (unsigned long)EEPROM.read(EEPROM_PENDING_SEC+1) << 16
                     | (unsigned long)EEPROM.read(EEPROM_PENDING_SEC+2) <<  8
                     | (unsigned long)EEPROM.read(EEPROM_PENDING_SEC+3);

  // Sanity: ugyldig data (eller gammel 480-punkts rapport) → slett og avbryt
  if (profIdx >= PROFILE_COUNT || lcnt == 0 || lcnt > FULL_LOG_SIZE || tsec == 0 || tsec > 172800UL) {
    Serial.println(F("Email: invalid EEPROM data, clearing flag"));
    EEPROM.update(EEPROM_PENDING_FLAG, 0);
    return;
  }

  Serial.println(F("Email: sending saved report from EEPROM..."));
  EEPROM.update(EEPROM_PENDING_FLAG, 0);  // slett flagg FØR sending
  sendFiringReportFrom(&PROFILES[profIdx], tsec, maxT, true, lcnt);
}

void maybeSendReport() {
  if (reportSent || firingStartMs == 0) return;
  reportSent = true;
  if (WiFi.status() != WL_CONNECTED) {
    savePendingReport();
    return;
  }
  sendFiringReport();
}

void nextSegment() {
  segIdx++;
  if (segIdx >= profile->segCount) {
    kilnState = COMPLETE; pidOutput = 0;
    digitalWrite(PIN_RELAY, LOW);
    Serial.println(F("=== FIRING COMPLETE ==="));
    logEvent(EV_FERDIG);
    maybeSendReport();
    cloudLogEndFiring("completed");
    return;
  }
  logEvent(EV_SEGMENT);
  startSegment();
}

void startSegment() {
  const Segment& seg = profile->segments[segIdx];
  segStartTemp = currentTemp;
  segStartMs   = millis();
  stallRefMs   = 0;   // reset plateau/heating-fault windows for the new segment (#83)
  noHeatRefMs  = 0;
  // Clear the integral only when the new segment heads down, so a saturated
  // up-ramp doesn't fire elements into the following cool (#85). Up-ramps and
  // holds keep it: at high temperature the integral is what holds the kiln near
  // 100 % duty, and clearing it collapsed output for minutes (#106).
  bool headsDown = (seg.ratePerHour == 0) || (seg.targetTemp < segStartTemp);
  if (headsDown) { pidI = 0.0f; pidOutput = 0; }
  pidLastErr = 0.0f;   // setpoint restarts at currentTemp: error is ~0, no D kick
  setpoint = segStartTemp;
  Serial.print(F("Segment: ")); Serial.print(seg.name);
  Serial.print(F("  Target: ")); Serial.print(seg.targetTemp, 0); Serial.println(F("C"));
  kilnState = (seg.ratePerHour == 0) ? FREE_COOL : RAMPING;
}

// ── PID ───────────────────────────────────────────────────────────────────────
float computePID(float sp, float pv) {
  unsigned long now = millis();
  float dt = (now - pidLastMs) / 1000.0f;
  if (dt <= 0.0f || dt > 5.0f) { pidLastMs = now; return pidOutput; }
  float err = sp - pv;
  float p   = PID_KP * err;
  pidI += err * dt;
  pidI = constrain(pidI, -100.0f / (PID_KI + 0.0001f), 100.0f / (PID_KI + 0.0001f));
  float i = PID_KI * pidI;
  float d = PID_KD * (err - pidLastErr) / dt;
  pidLastErr = err; pidLastMs = now;
  return constrain(p + i + d, 0.0f, 100.0f);
}

// ── Relay: tidsproporsjonell ───────────────────────────────────────────────────
void updateRelay() {
  static bool lastRelay = false;
  bool next;
  if (estopFlag || kilnState == ESTOPPED || kilnState == ERR
               || kilnState == COMPLETE || kilnState == FREE_COOL) {
    next = false;
  } else if (kilnState == IDLE) {
    next = manualRelay;
  } else {
    unsigned long now = millis();
    if (now - relayWinMs >= RELAY_WINDOW_MS) relayWinMs = now;
    unsigned long onTime = (unsigned long)((pidOutput / 100.0f) * RELAY_WINDOW_MS);
    if (onTime < RELAY_MIN_ON_MS) onTime = 0;
    next = (now - relayWinMs < onTime);
  }
  if (next != lastRelay) {
    Serial.print(F("Relay: ")); Serial.println(next ? F("ON") : F("OFF"));
    lastRelay = next;
  }
  digitalWrite(PIN_RELAY, next ? HIGH : LOW);
}

// ── Status-LED: rød puls under brenning ───────────────────────────────────────
void updateStatusLED() {
  bool active = (kilnState == RAMPING || kilnState == HOLDING || kilnState == FREE_COOL);
  if (!active) { digitalWrite(LEDR, HIGH); return; }   // av
  digitalWrite(LEDR, (millis() / 500) % 2 == 0 ? LOW : HIGH);  // 1 Hz puls
}

// ── Alarmer ───────────────────────────────────────────────────────────────────
void checkAlarms() {
  if (currentTemp > MAX_TEMP_C) triggerAlarm(F("Max temperature exceeded"), EV_ERR_MAXTEMP);

  // Heating fault (#83): if we drive near full power but temperature *falls*
  // and stays down, the heating chain has failed (element / relay / open door).
  // A flat plateau is handled separately in tickRamping; only a real drop alarms.
  // Skip during a controlled cool (#85): there the temperature is *meant* to fall
  // while the elements fire to hold the rate, which would otherwise false-trigger.
  bool descendingRamp = (kilnState == RAMPING &&
                         profile->segments[segIdx].targetTemp < segStartTemp);
  if (!descendingRamp && pidOutput >= STALL_MIN_DUTY) {
    if (noHeatRefMs == 0 || currentTemp >= noHeatRefTemp) {
      noHeatRefMs = millis(); noHeatRefTemp = currentTemp;   // new high → reset
    } else if (currentTemp <= noHeatRefTemp - NOHEAT_DROP_C &&
               millis() - noHeatRefMs >= NOHEAT_WINDOW_MS) {
      triggerAlarm(F("Heating fault: temperature falling at full power"), EV_ERR_NOHEAT);
    }
  } else {
    noHeatRefMs = 0;   // not driving hard → don't evaluate
  }
}

void triggerAlarm(const __FlashStringHelper* alarmMsg, uint8_t evType) {
  digitalWrite(PIN_RELAY, LOW); estopFlag = true; kilnState = ERR;
  logEvent(evType);
  Serial.print(F("ALARM: ")); Serial.println(alarmMsg);
  maybeSendReport();
  cloudLogEndFiring("estop");
}

// ── Nødstopp ──────────────────────────────────────────────────────────────────
void handleEstop() {
  if (estopAnnounced) return;
  estopAnnounced = true;
  digitalWrite(PIN_RELAY, LOW); pidOutput = 0;

  // Alarm-driven stop (thermocouple / max-temp): triggerAlarm() already set ERR
  // and sent the report. Stay latched in ERR and require an explicit 'reset'.
  if (kilnState == ERR) {
    Serial.println(F("ERR latched – type 'reset'"));
    return;
  }

  // Physical emergency stop: end the firing automatically (closes #70).
  // Finalize the report/cloud log, then return to IDLE without a manual reset.
  kilnState = ESTOPPED;
  logEvent(EV_NODSTOPP);
  maybeSendReport();
  cloudLogEndFiring("estop");
  estopFlag = false; estopAnnounced = false;
  kilnState = IDLE; pidI = 0; setpoint = 0;
  stoppedMs = millis();
  matrixWord4("STOP");
  Serial.println(F("Emergency stop – firing ended"));
}


// ── Data-logg ─────────────────────────────────────────────────────────────────
void logEvent(uint8_t type) {
  if (eventCount >= EVENT_LOG_SIZE) return;
  Event& ev = eventLog[eventCount];
  ev.sec  = (firingStartMs > 0) ? (uint16_t)min((millis()-firingStartMs)/1000UL, 65535UL) : 0;
  ev.type = type;
  ev.temp = (uint16_t)(currentTemp + 0.5f);
  EEPROM.put(EEPROM_ELOG_LOG + eventCount * (int)sizeof(Event), ev);
  eventCount++;
  EEPROM.update(EEPROM_ELOG_CNT, eventCount);
  EEPROM.update(EEPROM_ELOG_FLAG, 0x45);
}

const char* eventStr(uint8_t t) {
  switch(t) {
    case EV_START:      return "Firing started";
    case EV_SEGMENT:    return "New segment";
    case EV_HOLD:       return "Hold started";
    case EV_ERR_TERMO:  return "ERR: Thermocouple error";
    case EV_ERR_MAXTEMP:return "ERR: Max temperature exceeded";
    case EV_NODSTOPP:   return "Emergency stop";
    case EV_FERDIG:     return "Firing complete";
    case EV_AVBRYT:     return "Cancelled by user";
    case EV_PLATEAU:    return "Ceiling reached (advanced)";
    case EV_ERR_NOHEAT: return "ERR: Temperature falling at full power";
    default:            return "Unknown";
  }
}

const char* secToHMS(uint16_t sec) {
  static char buf[9];
  snprintf(buf, sizeof(buf), "%02u:%02u:%02u", sec / 3600, (sec % 3600) / 60, sec % 60);
  return buf;
}

const char* segName(uint8_t rawIdx) {
  uint8_t si = rawIdx & 0x7F;
  if (profile && si < profile->segCount) return profile->segments[si].name;
  return "";
}

void writeFullLogPoint(unsigned long now, uint16_t tempRaw) {
  uint16_t idx = fullLogHead % FULL_LOG_SIZE;
  DataPoint& dp = fullLogBuf[idx];
  dp.sec    = (uint16_t)min((now - firingStartMs) / 1000UL, 65535UL);
  dp.temp   = tempRaw;
  dp.sp     = (uint16_t)(setpoint + 0.5f);
  dp.pid    = (uint8_t)constrain((int)(pidOutput + 0.5f), 0, 100);
  dp.segIdx = (uint8_t)((digitalRead(PIN_RELAY) ? 0x80 : 0) | (segIdx & 0x7F));
  fullLogHead++;
  if (fullLogCount < FULL_LOG_SIZE) fullLogCount++;
  EEPROM.put(EEPROM_PLOG_LOG + (int)idx * (int)sizeof(DataPoint), dp);
  EEPROM.update(EEPROM_PLOG_HEAD,   (fullLogHead >> 8) & 0xFF);
  EEPROM.update(EEPROM_PLOG_HEAD+1, fullLogHead & 0xFF);
  EEPROM.update(EEPROM_PLOG_LCNT,   (fullLogCount >> 8) & 0xFF);
  EEPROM.update(EEPROM_PLOG_LCNT+1, fullLogCount & 0xFF);
  EEPROM.update(EEPROM_PLOG_FLAG, 0x44);
}

void writeDetailLogPoint(unsigned long now, uint16_t tempRaw) {
  uint16_t idx = logHead % LOG_SIZE;
  DataPoint& dp = logBuf[idx];
  dp.sec    = (uint16_t)min((now - firingStartMs) / 1000UL, 65535UL);
  dp.temp   = tempRaw;
  dp.sp     = (uint16_t)(setpoint + 0.5f);
  dp.pid    = (uint8_t)constrain((int)(pidOutput + 0.5f), 0, 100);
  dp.segIdx = (uint8_t)((digitalRead(PIN_RELAY) ? 0x80 : 0) | (segIdx & 0x7F));
  logHead++;
  if (logCount < LOG_SIZE) logCount++;
}

// Umiddelbar logging av TC-feil til detailloggen. Fullloggen berøres ikke —
// den skal kun inneholde jevne 5-minutters intervaller med gyldige temp-verdier.
void forceLogPoint() {
  if (firingStartMs == 0) return;
  unsigned long now = millis();
  writeDetailLogPoint(now, 0xFFFF);  // 0xFFFF = TC error sentinel
  lastLogMs = now;  // reset slik at neste normale punkt ikke dobler
}

void logData() {
  if (kilnState != RAMPING && kilnState != HOLDING && kilnState != FREE_COOL) return;
  unsigned long now = millis();

  if (now - lastLogMs >= LOG_INTERVAL_MS) {
    lastLogMs = now;
    writeDetailLogPoint(now, (uint16_t)(currentTemp + 0.5f));
  }

  if (now - lastFullLogMs >= FULL_LOG_INTERVAL_MS) {
    lastFullLogMs = now;
    writeFullLogPoint(now, (uint16_t)(currentTemp + 0.5f));
  }
}

void loadPersistentLog() {
  if (EEPROM.read(EEPROM_PLOG_FLAG) != 0x44) { Serial.println(F("EEPROM: no log")); return; }
  uint16_t cnt = ((uint16_t)EEPROM.read(EEPROM_PLOG_LCNT)   << 8) | EEPROM.read(EEPROM_PLOG_LCNT+1);
  uint16_t hd  = ((uint16_t)EEPROM.read(EEPROM_PLOG_HEAD)   << 8) | EEPROM.read(EEPROM_PLOG_HEAD+1);
  if (cnt == 0 || cnt > FULL_LOG_SIZE) return;
  for (uint16_t i = 0; i < cnt; i++)
    EEPROM.get(EEPROM_PLOG_LOG + (int)(i % FULL_LOG_SIZE) * (int)sizeof(DataPoint), fullLogBuf[i]);
  fullLogCount = cnt; fullLogHead = hd;
  Serial.print(F("EEPROM: loaded ")); Serial.print(cnt); Serial.println(F(" full-log entries"));

  if (EEPROM.read(EEPROM_ELOG_FLAG) == 0x45) {
    uint8_t ecnt = EEPROM.read(EEPROM_ELOG_CNT);
    if (ecnt <= EVENT_LOG_SIZE) {
      for (uint8_t i = 0; i < ecnt; i++)
        EEPROM.get(EEPROM_ELOG_LOG + i * (int)sizeof(Event), eventLog[i]);
      eventCount = ecnt;
      Serial.print(F("EEPROM: loaded ")); Serial.print(ecnt); Serial.println(F(" events"));
    }
  }
}

// ── Segment-fremdrift ─────────────────────────────────────────────────────────
float getSegmentProgress() {
  if (!profile) return 0.0f;
  const Segment& seg = profile->segments[segIdx];
  if (kilnState == HOLDING) {
    unsigned long holdMs = (unsigned long)seg.holdMin * 60000UL;
    return constrain((float)(millis() - holdStartMs) / (float)holdMs, 0.0f, 1.0f);
  }
  if (kilnState == RAMPING) {
    float range = abs(seg.targetTemp - segStartTemp);
    if (range < 1.0f) return 1.0f;
    return constrain(abs(currentTemp - segStartTemp) / range, 0.0f, 1.0f);
  }
  return 1.0f;
}

long getTotalRemaining() {
  if (!profile || kilnState == IDLE || kilnState == COMPLETE) return 0;
  long total = getSegmentRemaining();
  float prev = profile->segments[segIdx].targetTemp;
  for (uint8_t i = segIdx + 1; i < profile->segCount; i++) {
    const Segment& seg = profile->segments[i];
    if (seg.ratePerHour > 0)
      total += (long)(fabs(seg.targetTemp - prev) / seg.ratePerHour * 3600.0f);
    total += (long)seg.holdMin * 60L;
    prev = seg.targetTemp;
  }
  return total;
}

long getSegmentRemaining() {
  if (!profile) return 0;
  const Segment& seg = profile->segments[segIdx];
  if (kilnState == HOLDING) {
    unsigned long holdMs = (unsigned long)seg.holdMin * 60000UL;
    long elapsed = (long)(millis() - holdStartMs);
    return max(0L, (long)(holdMs - elapsed) / 1000L);
  }
  if (kilnState == RAMPING) {
    float rate = seg.ratePerHour;
    if (rate < 1.0f) return 0;
    float remaining = abs(seg.targetTemp - currentTemp);
    return (long)(remaining / rate * 3600.0f);
  }
  return 0;
}

// ── LED-hjelper: tid → 4 tegn (f.eks. "1H45", "45M", "12H3") ─────────────────
void formatTime4(char* out, long sec) {
  int h = (int)(sec / 3600L);
  int m = (int)((sec % 3600L) / 60L);
  if (h >= 10)
    snprintf(out, 5, "%d:%d", h, m / 10);   // "12:3" = 12 t, 3x min
  else
    snprintf(out, 5, "%d:%02d", h, m);       // "1:45" eller "0:45"
}

// ── LED-hjelper: segmentnavn → 4 tegn (f.eks. "GLA1", "BIS2") ────────────────
static char _up(char c) { return (c >= 'a' && c <= 'z') ? c - 32 : c; }

void formatSegName4(char* out, const char* name) {
  char cmp[16] = {};
  int j = 0;
  for (int i = 0; name[i] && j < 15; i++)
    if (name[i] != ' ') cmp[j++] = name[i];
  int n = min(j, 4);
  for (int i = 0; i < n; i++) out[i] = _up(cmp[i]);
  if (j > 4) out[3] = _up(cmp[j - 1]);
  out[n] = 0;
}

// ── IP-display ved oppstart ───────────────────────────────────────────────────
void updateIPDisplay() {
  if (!serverReady) { matrixClear(); return; }
  IPAddress ip = WiFi.localIP();
  char buf[16];
  snprintf(buf, sizeof(buf), "%d.%d.%d.%d", ip[0], ip[1], ip[2], ip[3]);
  matrixText(buf);
}

// ── LED-display ───────────────────────────────────────────────────────────────

void checkStartButton() {
  static bool          last       = HIGH;
  static unsigned long holdStart  = 0;
  static unsigned long lastPress  = 0;
  static bool          glazeArmed = false;

  bool btn = digitalRead(PIN_BTN_START);
  unsigned long now = millis();

  if (btn == HIGH) {
    // Knapp sluppet
    bool wasCancelHeld = cancelHeld;
    if (cancelHeld) cancelHeld = false;
    if (glazeArmed && kilnState == IDLE) {
      // Sluppet mellom 1 s og 5 s → start Glaze
      glazeArmed = false; holdStart = 0;
      showingIP = false;
      if (!sensorMissing) startProfile(&PROFILES[0]);
      last = HIGH;
      return;
    }
    glazeArmed = false;
    holdStart = 0;
    last = HIGH;
    // Oppdater display umiddelbart etter slipp – ikke vent på neste sekund-tick
    if (wasCancelHeld) updateLED();
    return;
  }

  if (last == HIGH) {
    if (now - lastPress < 50) { last = LOW; return; }
    lastPress = now;
    holdStart = now;
    matrixClear();  // tøm skjermen umiddelbart ved ethvert trykk

    if (kilnState == IDLE) {
      Serial.println(F("Button: pressed (hold 2s=Glaze, 5s=Bisque)"));
      showingIP = false;
    } else if (kilnState == RAMPING || kilnState == HOLDING || kilnState == FREE_COOL) {
      displayScreen = (displayScreen + 1) % 4;
      displayScreenMs = now;
      updateLED();
    }
  }

  // Hold i IDLE: 2 s = Glaze klar, 5 s = Bisque
  if (holdStart > 0 && kilnState == IDLE) {
    unsigned long held = now - holdStart;
    cancelHeld = true;
    drawCancelCountdown(min(1.0f, (float)held / 5000.0f));
    if (!glazeArmed && held >= 2000) {
      glazeArmed = true;
    }
    if (held >= 5000) {
      cancelHeld = false; glazeArmed = false; holdStart = 0;
      showingIP = false;
      if (!sensorMissing) startProfile(&PROFILES[1]);  // Bisque
    }
  }

  // Hold under aktiv brenning: vis nedtelling etter 500 ms, avbryt ved 5 s
  if (holdStart > 0 && (kilnState == RAMPING || kilnState == HOLDING || kilnState == FREE_COOL)) {
    unsigned long held = now - holdStart;
    if (held >= 500) {
      cancelHeld = true;
      drawCancelCountdown(min(1.0f, (float)(held - 500) / 4500.0f));
      if (held >= 5000) {
        cancelHeld = false; holdStart = 0;
        digitalWrite(PIN_RELAY, LOW);
        logEvent(EV_AVBRYT);
        maybeSendReport();
        cloudLogEndFiring("stopped");
        estopFlag = false; estopAnnounced = false;
        kilnState = IDLE; pidOutput = 0; pidI = 0; setpoint = 0;
        showingIP = false;
        stoppedMs = millis();
        matrixWord4("STOP");
        Serial.println(F("Cancelled via button"));
      }
    }
  }

  last = LOW;
}

void updateLED() {
  if (cancelHeld) return;

  static bool blinkOn = false;
  blinkOn = !blinkOn;

  if (kilnState == ESTOPPED || kilnState == ERR) {
    if (blinkOn) matrixWord4("ERR!"); else matrixClear();
    return;
  }

  if (kilnState == COMPLETE) {
    if (!matrixDone) { matrixDone = true; matrixWord4("DONE"); }
    return;
  }

  unsigned long now = millis();

  // "STOP"-bekreftelse: hold i 5 sekunder, så vis grader
  if (stoppedMs > 0) {
    if (now - stoppedMs < 5000) return;
    stoppedMs = 0;
    displayScreen = 1;
    displayScreenMs = now;
  }

  // IP-adresse ved oppstart: vis frem til noen besøker siden eller 30 s har gått
  if (showingIP && ipShowMs > 0 && now - ipShowMs >= 30000UL) showingIP = false;
  if (showingIP && kilnState == IDLE) {
    updateIPDisplay();
    return;
  }

  // Alltid fall tilbake til grader etter 15 sekunder
  if (displayScreen != 1 && now - displayScreenMs >= 15000UL) {
    displayScreen = 1;
    displayScreenMs = now;
  }

  bool firingDot = blinkOn && (kilnState == RAMPING || kilnState == HOLDING || kilnState == FREE_COOL);

  char buf[5];
  switch (displayScreen) {
    case 0:
      if (profile && kilnState != IDLE) {
        formatSegName4(buf, profile->segments[segIdx].name);
        matrixWord4(buf, firingDot);
        break;
      }
      // fall through til grader om IDLE eller ingen profil
    case 1:
      matrixTemp((int)(currentTemp + 0.5f), firingDot);
      break;
    case 2: {
      formatTime4(buf, getSegmentRemaining());
      matrixWord4(buf, firingDot);
      break;
    }
    case 3: {
      formatTime4(buf, getTotalRemaining());
      matrixWord4(buf, firingDot);
      break;
    }
  }
}

// ── WiFi ──────────────────────────────────────────────────────────────────────
void setupWiFi() {
  if (String(WIFI_SSID) == "ditt_nett") {
    Serial.println(F("WiFi: not configured"));
    return;
  }
  Serial.print(F("WiFi: ")); Serial.println(WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  for (int i = 0; i < 20 && WiFi.status() != WL_CONNECTED; i++) {
    delay(500); Serial.print('.');
  }
  Serial.println();
  if (WiFi.status() != WL_CONNECTED) {
    Serial.print(F("WiFi: trying ")); Serial.println(WIFI_SSID2);
    WiFi.begin(WIFI_SSID2, WIFI_PASSWORD2);
    for (int i = 0; i < 20 && WiFi.status() != WL_CONNECTED; i++) {
      delay(500); Serial.print('.');
    }
    Serial.println();
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.print(F("WiFi: trying ")); Serial.println(WIFI_SSID3);
    WiFi.begin(WIFI_SSID3, WIFI_PASSWORD3);
    for (int i = 0; i < 20 && WiFi.status() != WL_CONNECTED; i++) {
      delay(500); Serial.print('.');
    }
    Serial.println();
  }
  if (WiFi.status() == WL_CONNECTED) {
    httpServer.begin();
    serverReady = true;
    ipShowMs = millis();
    Serial.print(F("IP: ")); Serial.println(WiFi.localIP());
  } else {
    Serial.println(F("WiFi failed"));
  }
}

// ── WiFi reconnect (prøver hvert 60 sek hvis tilkoblingen er borte) ───────────
void maybeReconnectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  unsigned long now = millis();
  if (now - lastWifiRetryMs < 60000UL) return;
  lastWifiRetryMs = now;
  Serial.println(F("WiFi: lost – reconnecting..."));
  const char* ssids[]  = { WIFI_SSID,  WIFI_SSID2,  WIFI_SSID3  };
  const char* passes[] = { WIFI_PASSWORD, WIFI_PASSWORD2, WIFI_PASSWORD3 };
  for (uint8_t i = 0; i < 3; i++) {
    WiFi.begin(ssids[i], passes[i]);
    for (int j = 0; j < 10 && WiFi.status() != WL_CONNECTED; j++) delay(500);
    if (WiFi.status() == WL_CONNECTED) {
      if (!serverReady) { httpServer.begin(); serverReady = true; }
      Serial.print(F("WiFi: reconnected – IP ")); Serial.println(WiFi.localIP());
      loadAndSendPendingReport();
      return;
    }
  }
  Serial.println(F("WiFi: reconnect failed"));
}

// ── Profile helpers ───────────────────────────────────────────────────────────
uint8_t getTotalProfileCount() {
  return PROFILE_COUNT + customProfileCount;
}

const Profile* getProfileByIndex(uint8_t idx) {
  if (idx < PROFILE_COUNT) return &PROFILES[idx];
  uint8_t ci = idx - PROFILE_COUNT;
  if (ci < customProfileCount) return &customProfiles[ci];
  return nullptr;
}

// ── HTTP server ───────────────────────────────────────────────────────────────
void handleHTTP() {
  if (WiFi.status() != WL_CONNECTED) return;
  WiFiClient client = httpServer.available();
  if (!client) return;

  String req = "";
  int contentLen = 0;
  unsigned long t0 = millis();

  while (client.connected() && millis() - t0 < 300) {
    if (!client.available()) continue;
    String line = client.readStringUntil('\n'); line.trim();
    if (req.isEmpty()) req = line;
    else if (line.startsWith("Content-Length:")) contentLen = line.substring(16).toInt();
    else if (line.isEmpty()) break;
  }

  String body = "";
  for (int i = 0; i < contentLen && client.connected() && millis() - t0 < 500; i++) {
    while (!client.available() && millis() - t0 < 500);
    if (client.available()) body += (char)client.read();
  }

  if (req.startsWith("POST ")) showingIP = false;

  if (req.startsWith("GET / ")) {
    showingIP = false;
    httpOK(client, "text/html");
    client.print(WEB_UI);

  } else if (req.startsWith("GET /api/status")) {
    float progress = getSegmentProgress();
    float delta    = currentTemp - prevTemp;
    long  rem      = getSegmentRemaining();

    httpOK(client, "application/json");
    client.print(F("{\"state\":\"")); client.print(stateStr()); client.print('"');
    client.print(F(",\"temp\":")); client.print(currentTemp, 1);
    client.print(F(",\"setpoint\":")); client.print(setpoint, 1);
    client.print(F(",\"pid\":")); client.print(pidOutput, 1);
    client.print(F(",\"delta\":")); client.print(delta, 3);
    client.print(F(",\"progress\":")); client.print(progress, 3);
    client.print(F(",\"remaining\":")); client.print(rem);
    client.print(F(",\"totalRemaining\":")); client.print(getTotalRemaining());
    client.print(F(",\"showingIP\":")); client.print(showingIP ? "true" : "false");
    client.print(F(",\"manualRelay\":")); client.print(manualRelay ? "true" : "false");
    if (firingStartMs > 0) { client.print(F(",\"elapsed\":")); client.print((millis() - firingStartMs) / 1000UL); }
    client.print(F(",\"firingId\":")); client.print(firingId);
    client.print(F(",\"sensorMissing\":")); client.print(sensorMissing ? "true" : "false");
    client.print(F(",\"cloudEnabled\":")); client.print(cloudLogEnabled() ? "true" : "false");
    client.print(F(",\"cloudFiringId\":")); client.print(cloudFiringId());
    client.print(F(",\"tcLogActive\":")); client.print(tcLogActive ? "true" : "false");
    client.print(F(",\"tcLogError\":")); client.print(tcLogError ? "true" : "false");
    if (profile) {
      client.print(F(",\"profile\":\"")); client.print(profile->name); client.print('"');
      client.print(F(",\"segIdx\":")); client.print(segIdx);
      client.print(F(",\"segCount\":")); client.print(profile->segCount);
      client.print(F(",\"segNames\":["));
      for (uint8_t i = 0; i < profile->segCount; i++) {
        if (i) client.print(',');
        client.print('"'); client.print(profile->segments[i].name); client.print('"');
      }
      client.print(F("],\"segs\":["));
      for (uint8_t i = 0; i < profile->segCount; i++) {
        const Segment& s = profile->segments[i];
        if (i) client.print(',');
        client.print(F("{\"t\":")); client.print((int)s.targetTemp);
        client.print(F(",\"r\":")); client.print((int)s.ratePerHour);
        client.print(F(",\"h\":")); client.print(s.holdMin);
        client.print('}');
      }
      client.print(']');
      if (kilnState != IDLE && kilnState != COMPLETE) {
        client.print(F(",\"segment\":\"")); client.print(profile->segments[segIdx].name); client.print('"');
        client.print(F(",\"segTarget\":")); client.print((int)profile->segments[segIdx].targetTemp);
      }
    }
    client.print('}');

  } else if (req.startsWith("GET /api/detail.csv")) {
    client.println(F("HTTP/1.1 200 OK"));
    client.println(F("Content-Type: text/csv"));
    client.println(F("Content-Disposition: attachment; filename=\"detail-log.csv\""));
    client.println(F("Connection: close"));
    client.println();
    client.println(F("sec;hh:mm:ss;temp;setpoint;relay;duty_pct;comment"));
    uint16_t dstart = (logCount == LOG_SIZE) ? logHead % LOG_SIZE : 0;
    for (uint16_t i = 0; i < logCount; i++) {
      const DataPoint& dp = logBuf[(dstart + i) % LOG_SIZE];
      client.print(dp.sec); client.print(';');
      client.print(secToHMS(dp.sec)); client.print(';');
      if (dp.temp == 0xFFFF) client.print(F("ERR")); else client.print(dp.temp); client.print(';');
      client.print(dp.sp); client.print(';');
      client.print((dp.segIdx & 0x80) ? 1 : 0); client.print(';');
      client.print(dp.pid); client.print(';');
      client.println(segName(dp.segIdx));
    }

  } else if (req.startsWith("GET /api/log.csv")) {
    client.println(F("HTTP/1.1 200 OK"));
    client.println(F("Content-Type: text/csv"));
    client.println(F("Content-Disposition: attachment; filename=\"firing.csv\""));
    client.println(F("Connection: close"));
    client.println();
    client.println(F("sec;hh:mm:ss;temp;setpoint;relay;duty_pct;comment"));
    uint16_t fstart = (fullLogCount == FULL_LOG_SIZE) ? fullLogHead % FULL_LOG_SIZE : 0;
    uint8_t  ei = 0;
    for (uint16_t i = 0; i < fullLogCount; i++) {
      const DataPoint& dp = fullLogBuf[(fstart + i) % FULL_LOG_SIZE];
      while (ei < eventCount && eventLog[ei].sec <= dp.sec) {
        client.print(eventLog[ei].sec); client.print(';');
        client.print(secToHMS(eventLog[ei].sec)); client.print(';');
        client.print(eventLog[ei].temp); client.print(F(";;;;"));
        client.println(eventStr(eventLog[ei].type));
        ei++;
      }
      client.print(dp.sec); client.print(';');
      client.print(secToHMS(dp.sec)); client.print(';');
      if (dp.temp == 0xFFFF) client.print(F("ERR")); else client.print(dp.temp); client.print(';');
      client.print(dp.sp); client.print(';');
      client.print((dp.segIdx & 0x80) ? 1 : 0); client.print(';');
      client.print(dp.pid); client.print(';');
      client.println(segName(dp.segIdx));
    }
    while (ei < eventCount) {
      client.print(eventLog[ei].sec); client.print(';');
      client.print(secToHMS(eventLog[ei].sec)); client.print(';');
      client.print(eventLog[ei].temp); client.print(F(";;;;"));
      client.println(eventStr(eventLog[ei].type));
      ei++;
    }

  } else if (req.startsWith("GET /api/events")) {
    httpOK(client, "application/json");
    client.print('[');
    for (uint8_t i = 0; i < eventCount; i++) {
      if (i) client.print(',');
      client.print(F("{\"sec\":")); client.print(eventLog[i].sec);
      client.print(F(",\"temp\":")); client.print(eventLog[i].temp);
      client.print(F(",\"type\":")); client.print(eventLog[i].type);
      client.print(F(",\"txt\":\"")); client.print(eventStr(eventLog[i].type)); client.print(F("\"}"));
    }
    client.print(']');

  } else if (req.startsWith("GET /api/fulllog")) {
    httpOK(client, "application/json");
    client.print('[');
    uint16_t fstart = (fullLogCount == FULL_LOG_SIZE) ? fullLogHead % FULL_LOG_SIZE : 0;
    for (uint16_t i = 0; i < fullLogCount; i++) {
      const DataPoint& dp = fullLogBuf[(fstart + i) % FULL_LOG_SIZE];
      if (i) client.print(',');
      client.print('['); client.print(dp.sec); client.print(',');
      if (dp.temp == 0xFFFF) client.print(F("null")); else client.print(dp.temp); client.print(',');
      client.print(dp.sp); client.print(',');
      client.print(dp.segIdx); client.print(']');
    }
    client.print(']');

  } else if (req.startsWith("GET /api/history")) {
    httpOK(client, "application/json");
    client.print('[');
    uint16_t start = (logCount == LOG_SIZE) ? logHead % LOG_SIZE : 0;
    for (uint16_t i = 0; i < logCount; i++) {
      const DataPoint& dp = logBuf[(start + i) % LOG_SIZE];
      if (i) client.print(',');
      client.print('['); client.print(dp.sec); client.print(',');
      if (dp.temp == 0xFFFF) client.print(F("null")); else client.print(dp.temp); client.print(','); client.print(dp.sp, 1);
      client.print(','); client.print(dp.segIdx); client.print(']');
    }
    client.print(']');

  } else if (req.startsWith("GET /api/profiles")) {
    httpOK(client, "application/json");
    sendProfilesJSON(client);

  } else if (req.startsWith("POST /api/profiles")) {
    const char* err = parseAndSaveCustomProfiles(body.c_str());
    httpOK(client, "application/json");
    if (err) {
      client.print(F("{\"ok\":false,\"error\":\""));
      client.print(err);
      client.print(F("\"}"));
    } else {
      client.print(F("{\"ok\":true}"));
    }

  } else if (req.startsWith("POST /api/start")) {
    if (sensorMissing) {
      httpOK(client, "application/json"); client.print(F("{\"ok\":false,\"error\":\"no sensor\"}"));
    } else {
      int idx = constrain(formParam(body, "profile").toInt(), 0, (int)getTotalProfileCount() - 1);
      const Profile* p = getProfileByIndex((uint8_t)idx);
      if (p) {
        startProfile(p);
        httpOK(client, "application/json"); client.print(F("{\"ok\":true}"));
      } else {
        httpOK(client, "application/json"); client.print(F("{\"ok\":false,\"error\":\"invalid profile\"}"));
      }
    }

  } else if (req.startsWith("POST /api/tclog")) {
    tcLogSetActive(formParam(body, "state") == "1");
    httpOK(client, "application/json"); client.print(F("{\"ok\":true}"));

  } else if (req.startsWith("POST /api/relay")) {
    if (kilnState == IDLE) manualRelay = (formParam(body, "state") == "1");
    httpOK(client, "application/json"); client.print(F("{\"ok\":true}"));

  } else if (req.startsWith("POST /api/dismiss")) {
    showingIP = false;
    httpOK(client, "application/json"); client.print(F("{\"ok\":true}"));

  } else if (req.startsWith("POST /api/stop")) {
    if (kilnState != IDLE) {
      digitalWrite(PIN_RELAY, LOW);
      maybeSendReport();
      cloudLogEndFiring("stopped");
      logEvent(EV_AVBRYT);
      kilnState = IDLE; pidOutput = 0; pidI = 0; setpoint = 0;
      stoppedMs = millis();
    }
    httpOK(client, "application/json"); client.print(F("{\"ok\":true}"));

  } else if (req.startsWith("POST /api/reset")) {
    digitalWrite(PIN_RELAY, LOW);
    maybeSendReport();
    if (kilnState != IDLE) cloudLogEndFiring("stopped");
    estopFlag = false; estopAnnounced = false;
    kilnState = IDLE; pidOutput = 0; pidI = 0; setpoint = 0;
    matrixClear();
    httpOK(client, "application/json"); client.print(F("{\"ok\":true}"));

  } else if (req.startsWith("GET /api/settings")) {
    char key[50]={0}, to[50]={0}, cc[50]={0}, frm[50]={0};
    loadEmailConfig(key, to, cc, frm);
    httpOK(client, "application/json");
    client.print(F("{\"to\":\""));   client.print(to);
    client.print(F("\",\"cc\":\""));  client.print(cc);
    client.print(F("\",\"from\":\"")); client.print(frm);
    client.print(F("\",\"hasKey\":")); client.print(key[0] ? "true" : "false");
    client.print('}');

  } else if (req.startsWith("POST /api/settings")) {
    String newKey  = formParam(body, "key");
    String newTo   = formParam(body, "to");
    String newCc   = formParam(body, "cc");
    String newFrom = formParam(body, "from");
    char key[50]={0}, to[50]={0}, cc[50]={0}, frm[50]={0};
    loadEmailConfig(key, to, cc, frm);
    if (newTo.length())   strncpy(to,  newTo.c_str(),   49);
    if (newCc.length())   strncpy(cc,  newCc.c_str(),   49);
    if (newFrom.length()) strncpy(frm, newFrom.c_str(), 49);
    if (newKey.length())  strncpy(key, newKey.c_str(),  49);
    saveEmailConfig(key, to, cc, frm);
    httpOK(client, "application/json"); client.print(F("{\"ok\":true}"));

  } else if (req.startsWith("GET /api/tcgain")) {
    httpOK(client, "application/json");
    client.print(F("{\"gain\":"));    client.print(tcGain, 4);
    client.print(F(",\"default\":")); client.print((float)TC_GAIN, 4);
    client.print(F(",\"min\":"));     client.print((float)TC_GAIN_MIN, 3);
    client.print(F(",\"max\":"));     client.print((float)TC_GAIN_MAX, 3);
    client.print(F(",\"idle\":"));    client.print(kilnState == IDLE ? "true" : "false");
    client.print('}');

  } else if (req.startsWith("POST /api/tcgain")) {
    httpOK(client, "application/json");
    if (kilnState != IDLE) {
      client.print(F("{\"ok\":false,\"error\":\"not idle\"}"));   // avoid mid-firing jump
    } else {
      float g = formParam(body, "gain").toFloat();
      if (g < TC_GAIN_MIN || g > TC_GAIN_MAX) {
        client.print(F("{\"ok\":false,\"error\":\"out of range\"}"));
      } else {
        saveTcGain(g);
        client.print(F("{\"ok\":true,\"gain\":")); client.print(tcGain, 4); client.print('}');
      }
    }

  } else if (req.startsWith("GET /api/cloudlog")) {
    httpOK(client, "application/json");
    client.print(F("{\"enabled\":"));
    client.print(cloudLogEnabled() ? "true" : "false");
    client.print(F(",\"firingId\":"));
    client.print(cloudFiringId());
#ifdef CLOUD_DASHBOARD_URL
    client.print(F(",\"dashboardUrl\":\""));
    client.print(F(CLOUD_DASHBOARD_URL));
    client.print('"');
#endif
    client.print('}');

  } else if (req.startsWith("POST /api/cloudlog")) {
    setCloudLogEnabled(formParam(body, "enabled") == "1");
    httpOK(client, "application/json"); client.print(F("{\"ok\":true}"));

  } else {
    client.println(F("HTTP/1.1 404 Not Found\r\nConnection: close\r\n"));
  }

  delay(2);
  client.stop();
}

void httpOK(WiFiClient& c, const char* ct) {
  c.println(F("HTTP/1.1 200 OK"));
  c.print(F("Content-Type: ")); c.println(ct);
  c.println(F("Access-Control-Allow-Origin: *"));
  c.println(F("Connection: close"));
  c.println();
}

// ── Serielle kommandoer ───────────────────────────────────────────────────────
void handleSerial() {
  if (!Serial.available()) return;
  String cmd = Serial.readStringUntil('\n');
  cmd.trim(); cmd.toLowerCase();

  if (cmd.startsWith("start ")) {
    if (sensorMissing) { Serial.println(F("ERROR: no sensor")); }
    else {
      int idx = cmd.substring(6).toInt();
      const Profile* p = (idx >= 0) ? getProfileByIndex((uint8_t)idx) : nullptr;
      if (p) startProfile(p);
      else Serial.println(F("Unknown profile"));
    }

  } else if (cmd == "relay on")  {
    if (kilnState == IDLE) { manualRelay = true;  Serial.println(F("Relay: ON")); }
    else Serial.println(F("Only available in IDLE"));
  } else if (cmd == "relay off") {
    manualRelay = false; Serial.println(F("Relay: OFF"));
  } else if (cmd == "stop")    {
    if (kilnState != IDLE) { digitalWrite(PIN_RELAY, LOW); maybeSendReport(); cloudLogEndFiring("stopped"); logEvent(EV_AVBRYT); kilnState = IDLE; pidOutput = 0; pidI = 0; setpoint = 0; stoppedMs = millis(); }
    Serial.println(F("Stopped"));
  } else if (cmd == "reset")   {
    digitalWrite(PIN_RELAY, LOW);
    maybeSendReport();
    if (kilnState != IDLE) cloudLogEndFiring("stopped");
    estopFlag = false; estopAnnounced = false;
    kilnState = IDLE; pidOutput = 0; pidI = 0; setpoint = 0;
    matrixClear();
    Serial.println(F("Reset"));
  } else if (cmd == "status")  { printStatus();
  } else if (cmd == "ip")      {
    if (WiFi.status() == WL_CONNECTED) Serial.println(WiFi.localIP());
    else Serial.println(F("Not connected"));
  } else if (cmd == "profiles") {
    for (uint8_t i = 0; i < getTotalProfileCount(); i++) {
      const Profile* p = getProfileByIndex(i);
      Serial.print(i); Serial.print(F(": ")); Serial.print(p->name);
      if (i >= PROFILE_COUNT) Serial.print(F(" [custom]"));
      Serial.println();
    }
  } else if (cmd == "display") {
    displayScreen = (displayScreen + 1) % 4;
    displayScreenMs = millis();
    Serial.print(F("Display: ")); Serial.println(displayScreen);
  } else if (cmd == "help")    { printHelp(); }
}

void startProfile(const Profile* p) {
  logHead = 0; logCount = 0; lastLogMs = 0;
  fullLogHead = 0; fullLogCount = 0; lastFullLogMs = 0;
  eventCount = 0;
  firingStartMs = millis();
  peakTemp = 0.0f; reportSent = false; manualRelay = false; matrixDone = false;
  testTimeoutMs = (strcmp(p->id, "configtest") == 0) ? firingStartMs + 4UL * 3600UL * 1000UL : 0;
  profile = p; segIdx = 0; estopFlag = false; estopAnnounced = false; kilnState = RAMPING;
  pidI = 0; pidOutput = 0; pidLastMs = millis();
  // Vis første 4 tegn av profilnavn (f.eks. "GLAZ" / "BISQ")
  char word[5] = {0};
  for (int i = 0; i < 4 && p->name[i]; i++)
    word[i] = (p->name[i] >= 'a' && p->name[i] <= 'z') ? p->name[i] - 32 : p->name[i];
  matrixWord4(word);
  Serial.print(F("Starting: ")); Serial.println(p->name);
  readTemp();
  if (sensorMissing) { kilnState = IDLE; return; }

  // Skip-ahead (#71): if the kiln is already hot, skip leading rising segments
  // whose target the kiln has already climbed past, so the firing resumes at the
  // segment matching the current temperature instead of treating early segments
  // as cooling phases. Never skips past the last segment, and only touches the
  // leading run at start — later cooling segments are left untouched.
  while (segIdx < profile->segCount - 1 &&
         profile->segments[segIdx].targetTemp <= currentTemp) {
    segIdx++;
  }
  if (segIdx > 0) {
    Serial.print(F("Skip-ahead: starting at segment ")); Serial.print(segIdx + 1);
    Serial.print(F(" (kiln at ")); Serial.print(currentTemp, 0); Serial.println(F("C)"));
  }

  firingId++;
  cloudLogNewFiring();
  EEPROM.update(EEPROM_PLOG_FLAG, 0);
  EEPROM.update(EEPROM_ELOG_FLAG, 0);
  digitalWrite(PIN_RELAY, HIGH); delay(500); digitalWrite(PIN_RELAY, LOW);
  startSegment();
  lastFullLogMs = millis();
  writeFullLogPoint(millis(), (uint16_t)(currentTemp + 0.5f));
  logEvent(EV_START);
}

// ── Utskrift ──────────────────────────────────────────────────────────────────
const char* stateStr() {
  switch (kilnState) {
    case IDLE:      return "IDLE";
    // A descending ramp is a controlled cool, not a heat-up (#85): report it as
    // COOL so the UI shows "Cooling down" instead of "Heating up".
    case RAMPING:   return (profile->segments[segIdx].targetTemp < segStartTemp)
                             ? "COOL" : "RAMP";
    case HOLDING:   return "HOLD";
    case FREE_COOL: return "COOL";
    case COMPLETE:  return "DONE";
    case ESTOPPED:  return "STOP";
    case ERR:       return "ERR";
    default:        return "?";
  }
}

void printStatus() {
  Serial.print(stateStr());
  if (profile && kilnState != IDLE && kilnState != COMPLETE) {
    Serial.print(F(" [")); Serial.print(profile->segments[segIdx].name); Serial.print(F("]"));
  }
  Serial.print(F("  T:")); Serial.print(currentTemp, 1);
  Serial.print(F("C  SP:")); Serial.print(setpoint, 1);
  Serial.print(F("C  PID:")); Serial.print(pidOutput, 1); Serial.println(F("%"));
}

void printHelp() {
  Serial.println(F("Commands:"));
  Serial.print(F("  start <n>    – start profile by index (type 'profiles' to list)"));
  Serial.println();
  Serial.println(F("  stop / reset"));
  Serial.println(F("  relay on/off – manual relay (IDLE only)"));
  Serial.println(F("  display      – toggle LED mode"));
  Serial.println(F("  profiles / status / ip / help"));
}

