// SPDX-License-Identifier: GPL-2.0-or-later
/*
  lora32-r900-receiver — standalone Neptune R900 water-meter reader for the LilyGO LoRa32 (SX1276).
  Copyright (C) 2026  Eric Thomas

  The on-MCU R900 frame decoder (r900_decode / map16to6 / base-6 unpack, below) is a C port of
  rtl_433's devices/neptune_r900.c (Copyright (C) 2022 Jeffrey S. Ruby), which is GPL-2.0-or-later;
  this program therefore is licensed GPL-2.0-or-later. See LICENSE and README (Credits).

  ---
  How it reads R900: SX1276 RSSI-envelope capture + on-MCU software decode.

  The SX127x hardware OOK data slicer cannot read R900 — it splits the sustained 2x/3x pulses
  (proven across PEAK/AVERAGE/FIXED thresholds, AGC on/off, narrow/wide RxBw — the demod envelope
  AC-couples). So this firmware bypasses the slicer entirely: it reads RegRssiValue (0x11), the RAW
  received signal strength upstream of the slicer, so a sustained carrier reads continuously high.
  It tunes one R900 channel in OOK continuous mode and, on burst onset, captures RegRssiValue as fast
  as possible into RAM, recovers the bit-clock in software, and decodes + RS-corrects the R900 frame
  on-MCU (see r900_decode / rsCorrect below), then publishes to MQTT / Home Assistant.

  Build/flash: pio run -t upload   (host-side capture analysis lives in experiments/)
*/
#include <Arduino.h>
#include <SPI.h>
#include <RadioLib.h>   // RADIOLIB_LOW_LEVEL=1 (build flag) exposes getMod() for direct register access
#include <WiFi.h>
#include <WebServer.h>     // custom config portal (replaces WiFiManager): serves the SPA + JSON API
#include <DNSServer.h>     // captive-portal DNS so phones on the AP land on the setup page
#include <ArduinoJson.h>   // build/parse the /api/* JSON
#include <Preferences.h>   // NVS storage for the runtime config
#include <PubSubClient.h>
#include <U8g2lib.h>     // SSD1306 OLED (LoRa32 V2.1.6: I2C SDA=21 SCL=22 RST=16)
#include <Wire.h>
#include <Ticker.h>      // background flashing of the leak LED (independent of the capture loop)
#include <esp_task_wdt.h> // loop watchdog: a wedged loop reboots instead of hanging until power-cycle
// No compile-time secrets: the device always starts blank and is configured only via the setup portal.

// ---- board selection (build flag -DBOARD_HELTEC_V4; default = LilyGO LoRa32 V2.1.6) ----
#ifdef BOARD_HELTEC_V4
// Heltec WiFi LoRa 32 V4: ESP32-S3 + SX1262. Pins per the Meshtastic heltec_v4 variant (field-proven):
// SX1262 NSS=8 DIO1(IRQ)=14 RST=12 BUSY=13 ; SPI SCK=9 MISO=11 MOSI=10 ; OLED SDA=17 SCL=18 RST=21
// behind Vext(GPIO36, active LOW) ; RF front-end module (V4.2 GC1109 / V4.3 KCT8103L) powered in setup().
// The SX1262 has no register-mapped RSSI — see fastRssi() for the GetRssiInst command path.
SX1262 radio = new Module(8, 14, 12, 13);
#define CS_PIN     8       // SX1262 NSS
#define BUSY_PIN   13      // SX1262 BUSY: must be low before every SPI command
#define SPI_PINS   9, 11, 10, 8    // SCK, MISO, MOSI, SS
#define BOARD_NAME "Heltec V4 SX1262"
#define RDR_ID     "hv4r900"       // per-board HA reader-device identity (meters stay shared)
#define RDR_NAME   "R900 Heltec V4 Reader"
#define RDR_MF     "Heltec"
#else
// ttgo-lora32-v21 SX1276 pins: NSS=18 DIO0=26 RST=23 DIO1=33 ; SPI SCK=5 MISO=19 MOSI=27
SX1276 radio = new Module(18, 26, 23, 33);
#define RSSI_REG 0x11      // RADIOLIB_SX127X_REG_RSSI_VALUE_FSK ; dBm = -val/2
#define CS_PIN   18        // SX1276 NSS
#define SPI_PINS 5, 19, 27, 18
#define BOARD_NAME "LoRa32 SX1276"
#define RDR_ID     "lora32r900"    // per-board HA reader-device identity (meters stay shared)
#define RDR_NAME   "R900 LoRa32 Reader"
#define RDR_MF     "LilyGO"
#endif
#define CAP_N    15000     // ~59ms at 3.93us/sample -> covers a full R900 burst (~50-60ms)
static uint8_t cap[CAP_N];           // raw RSSI ring buffer (capture order)
static uint8_t lin[CAP_N];           // ring linearised to chronological order + median-filtered
#ifdef DUMP_RAW
static char    hexbuf[CAP_N * 2 + 1];   // hex-dump staging (~30KB) — debug builds only
#endif

// ---- on-MCU R900 decode (faithful port of rtl_433 devices/neptune_r900.c) ----
#define BIT_US 30.5176f              // R900 chip = 1/32768 s
static const int8_t map16to6[16] = { -1,-1,-1,0,-1,1,2,-1,-1,5,4,-1,3,-1,-1,-1 };

// ---- R900 Reed-Solomon integrity check (wiki: "R900 Reed-Solomon Parity") ----
// The frame's last 5 symbols are parity of a shortened RS(31,26) over GF(32) (poly x^5+x^2+1,
// generator 2): data symbols at codeword[0..15], zeros at [16..25], parity at [26..30]. Genuine
// frame <=> all five syndromes S_i = C(alpha^(29+i)), i=0..4, are zero. rtlamr validates this on
// every decode; rtl_433 never ported it (its "extra" field is 24 of these 25 parity bits). Detects
// ANY corruption of <=5 symbols — which covers the bit-clock sweep's resampling artifacts, the
// failure mode the base-6 alphabet check alone cannot catch.
static uint8_t gfExp[62], gfLog[32];
static void gfInit() {
  int x = 1;
  for (int i = 0; i < 31; i++) {
    gfExp[i] = gfExp[i + 31] = (uint8_t)x; gfLog[x] = (uint8_t)i;
    x <<= 1; if (x & 32) x ^= 37;
  }
  gfLog[0] = 0;                       // unused: gfMul guards zero operands
}
static inline uint8_t gfMul(uint8_t a, uint8_t b) {
  return (a && b) ? gfExp[gfLog[a] + gfLog[b]] : 0;
}
static inline uint8_t gfDiv(uint8_t a, uint8_t b) { return a ? gfExp[(gfLog[a] + 31 - gfLog[b]) % 31] : 0; }
static inline uint8_t gfPow(int logbase, int e) { return gfExp[((logbase * e) % 31 + 31) % 31]; }
// Sweep diagnostics: candidates that reached RS but weren't correctable (gRsRejects), and corrected
// decodes whose id was unknown so the correction was not trusted (gRsUnknownId).
static uint32_t gRsRejects = 0, gRsUnknownId = 0;
static int      gLastFixed = 0;      // symbols repaired in the most recent successful decode
static bool     rsIdKnown(uint32_t id);   // defined with the meters table below

static void syndromes5(const uint8_t *buf, uint8_t *S) {
  for (int i = 0; i < 5; i++) {
    uint8_t alpha = gfExp[(29 + i) % 31], syn = buf[0];
    for (int k = 1; k < 31; k++) syn = gfMul(syn, alpha) ^ buf[k];
    S[i] = syn;
  }
}

// Solve for error magnitudes at the m hypothesized buffer positions (Vandermonde via Gaussian
// elimination over GF(32)), then verify the solution against ALL five syndromes — inconsistent
// hypotheses self-reject, which is what keeps brute-force position search safe.
static bool solveAt(const uint8_t *S, const int *pos, int m, uint8_t *mag) {
  if (m == 0) { for (int i = 0; i < 5; i++) if (S[i]) return false; return true; }
  uint8_t A[5][6];
  for (int i = 0; i < m; i++) {
    for (int k = 0; k < m; k++) A[i][k] = gfPow(30 - pos[k], i);
    A[i][m] = S[i];
  }
  for (int c = 0; c < m; c++) {
    int p = -1;
    for (int r = c; r < m; r++) if (A[r][c]) { p = r; break; }
    if (p < 0) return false;
    if (p != c) for (int k = 0; k <= m; k++) { uint8_t t = A[c][k]; A[c][k] = A[p][k]; A[p][k] = t; }
    uint8_t inv = gfDiv(1, A[c][c]);
    for (int k = 0; k <= m; k++) A[c][k] = gfMul(A[c][k], inv);
    for (int r = 0; r < m; r++) {
      if (r == c || !A[r][c]) continue;
      uint8_t f = A[r][c];
      for (int k = 0; k <= m; k++) A[r][k] ^= gfMul(f, A[c][k]);
    }
  }
  uint8_t u[5];
  for (int k = 0; k < m; k++) u[k] = A[k][m];
  for (int i = 0; i < 5; i++) {
    uint8_t acc = 0;
    for (int k = 0; k < m; k++) acc ^= gfMul(u[k], gfPow(30 - pos[k], i));
    if (acc != S[i]) return false;
  }
  for (int k = 0; k < m; k++) mag[k] = gfDiv(u[k], gfPow(30 - pos[k], 29));
  return true;
}

// Errors-and-erasures decode: erasures come from the chip stage (invalid 2-of-4 nibbles mark WHICH
// symbols are bad), unknown errors are brute-forced (nu <= 2), subject to 2*nu + f <= 5. Corrects
// sym21 in place. Returns corrections applied, -1 = uncorrectable. Validated natively: 441/441
// correctable mixes recovered exactly, 0 miscorrections in 300 beyond-capability trials.
static int rsCorrect(int8_t *sym21, const int *eras, int nEras) {
  static const int bufIdx[21] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,26,27,28,29,30};
  if (nEras > 5) return -1;
  uint8_t buf[31] = {0};
  bool isEras[21] = {false};
  for (int i = 0; i < nEras; i++) isEras[eras[i]] = true;
  for (int i = 0; i < 21; i++) buf[bufIdx[i]] = isEras[i] ? 0 : (uint8_t)sym21[i];
  uint8_t S[5], mag[5];
  syndromes5(buf, S);
  int pos[5];
  for (int i = 0; i < nEras; i++) pos[i] = bufIdx[eras[i]];
  int maxNu = (5 - nEras) / 2;
  for (int nu = 0; nu <= maxNu; nu++) {
    if (nu == 0) {
      if (solveAt(S, pos, nEras, mag)) {
        for (int k = 0; k < nEras; k++) buf[pos[k]] ^= mag[k];
        for (int i = 0; i < 21; i++) sym21[i] = (int8_t)buf[bufIdx[i]];
        int n = 0; for (int k = 0; k < nEras; k++) n += (mag[k] != 0);
        return n;
      }
    } else if (nu == 1) {
      for (int a = 0; a < 21; a++) {
        if (isEras[a]) continue;
        pos[nEras] = bufIdx[a];
        if (solveAt(S, pos, nEras + 1, mag) && mag[nEras]) {
          for (int k = 0; k < nEras + 1; k++) buf[pos[k]] ^= mag[k];
          for (int i = 0; i < 21; i++) sym21[i] = (int8_t)buf[bufIdx[i]];
          int n = 1; for (int k = 0; k < nEras; k++) n += (mag[k] != 0);
          return n;
        }
      }
    } else {
      for (int a = 0; a < 20; a++) {
        if (isEras[a]) continue;
        for (int b = a + 1; b < 21; b++) {
          if (isEras[b]) continue;
          pos[nEras] = bufIdx[a]; pos[nEras + 1] = bufIdx[b];
          if (solveAt(S, pos, nEras + 2, mag) && mag[nEras] && mag[nEras + 1]) {
            for (int k = 0; k < nEras + 2; k++) buf[pos[k]] ^= mag[k];
            for (int i = 0; i < 21; i++) sym21[i] = (int8_t)buf[bufIdx[i]];
            int n = 2; for (int k = 0; k < nEras; k++) n += (mag[k] != 0);
            return n;
          }
        }
      }
    }
  }
  return -1;
}
static uint8_t gbits[2100];          // recovered bitstream (1 = carrier on)
static int     gnbits = 0;

struct R900 { uint32_t id, consumption; int backflow, leak, leaknow; };

// Majority-vote each bit over the central 50% of its window (robust to edge bleed / shallow depth).
static void recover(int thresh, float spb, float phase) {
  float guard = spb * 0.25f;
  gnbits = 0;
  for (int k = 0; ; k++) {
    int ia = (int)(phase + k * spb + guard);
    int ib = (int)(phase + (k + 1) * spb - guard);
    if (ib >= CAP_N) break;
    int on = 0, tot = 0;
    for (int i = ia; i <= ib; i++) { tot++; if (lin[i] < thresh) on++; }
    gbits[gnbits++] = (on * 2 >= tot) ? 1 : 0;
    if (gnbits >= (int)sizeof(gbits) - 4) break;
  }
}

static inline uint8_t getbyte(int k) { uint8_t v = 0; for (int j = 0; j < 8; j++) v = (v << 1) | gbits[k + j]; return v; }

// Search recovered bits for the (1-bit-shifted) preamble+sync, validate base-6 payload, extract fields.
// Ported from rtl_433 devices/neptune_r900.c (C) 2022 Jeffrey S. Ruby, GPL-2.0-or-later.
static bool r900_decode(R900 *out) {
  static const uint8_t pre[7] = {0x55, 0x55, 0x55, 0xa9, 0x66, 0x69, 0x65}; // 56 bits
  for (int start = 0; start + 56 + 168 <= gnbits; start++) {
    bool ok = true;
    for (int bi = 0; bi < 56 && ok; bi++)
      if (gbits[start + bi] != ((pre[bi >> 3] >> (7 - (bi & 7))) & 1)) ok = false;
    if (!ok) continue;
    int base = start + 56;
    int8_t base6[21]; int eras[5], nEras = 0; bool valid = true;
    for (int c = 0; c < 21; c++) {
      uint8_t byte = getbyte(base + c * 8);
      int hi = map16to6[(byte >> 4) & 0xF], lo = map16to6[byte & 0xF];
      int sym = (hi < 0 || lo < 0) ? -1 : 6 * hi + lo;
      if (sym > 31) sym = -1;                   // GF(32) symbols only (rtl_433 silently masked 32..35)
      if (sym < 0) {                            // alphabet violation marks WHICH symbol is bad -> erasure
        if (nEras >= 5) { valid = false; break; }   // > 5 erasures exceeds RS capability — junk candidate
        eras[nEras++] = c; base6[c] = 0;
      } else base6[c] = (int8_t)sym;
    }
    if (!valid) continue;
    int fixed = rsCorrect(base6, eras, nEras);  // 0 = clean frame; >0 = repaired; -1 = uncorrectable
    if (fixed < 0) { gRsRejects++; continue; }
    uint8_t pay[110]; int pn = 0;               // base6 -> 5 bits each (MSB first) = 105 bits
    for (int c = 0; c < 21; c++) { uint8_t d = base6[c];
      pay[pn++] = (d >> 4) & 1; pay[pn++] = (d >> 3) & 1; pay[pn++] = (d >> 2) & 1;
      pay[pn++] = (d >> 1) & 1; pay[pn++] = d & 1; }
    uint8_t b[13];                              // first 104 bits -> 13 bytes
    for (int i = 0; i < 13; i++) { uint8_t v = 0; for (int j = 0; j < 8; j++) v = (v << 1) | pay[i * 8 + j]; b[i] = v; }
    out->id          = ((uint32_t)b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3];
    out->consumption = (b[6] << 16) | (b[7] << 8) | b[8];
    out->backflow    = b[5] & 0x03;
    out->leak        = ((b[9] >> 1) & 0x0F) >> 1;
    out->leaknow     = b[9] & 0x03;
    // Corrected frames may only rescue meters we already know (watch list / preferred / recently
    // heard): a repaired unknown id has no cross-check, so it must arrive clean to be believed.
    if (fixed > 0 && !rsIdKnown(out->id)) { gRsUnknownId++; continue; }
    gLastFixed = fixed;
    return true;
  }
  return false;
}

// ---- WiFi + MQTT (Home Assistant auto-discovery) ----
// Publishes each decoded meter as a SEPARATE HA device "Neptune R900 (LoRa32) <id>" so it never
// collides with the production rtlamr2mqtt entity for the same meter. Non-blocking: never stalls RF.
static char cfgTopic[24] = "r900_meter";   // MQTT base topic (configurable in the portal, persisted NVS)
static char availTopic[40];                // "<cfgTopic>/availability" — built at runtime by buildTopics()
static char diagTopic[40];                 // "<cfgTopic>/diag/state"
static char battTopic[40];                 // "<cfgTopic>/batt/state"
static void buildTopics() {
  snprintf(availTopic, sizeof(availTopic), "%s/availability", cfgTopic);
  snprintf(diagTopic,  sizeof(diagTopic),  "%s/diag/state",   cfgTopic);
  snprintf(battTopic,  sizeof(battTopic),  "%s/batt/state",   cfgTopic);
}
static WiFiClient   espClient;
static PubSubClient mqtt(espClient);
static uint32_t     seenIds[8]; static int nSeen = 0;   // ids that already got a discovery message (LRU ring)
static uint32_t     lastBeat = 0;                       // last heartbeat publish (ms)

// retained publish with a failure log: PubSubClient silently drops payloads bigger than its buffer,
// which would leave a meter with no (or truncated) HA discovery and nothing in the logs.
static void pubRetained(const char *t, const char *p) {
  if (!mqtt.publish(t, p, true))
    Serial.printf("WARN: MQTT publish failed (%s, %u bytes — over the buffer?)\n", t, (unsigned)strlen(p));
}

// ---- runtime configuration (set via the setup portal, persisted in NVS; no compile-time defaults) ----
// This board (Lilygo T3 v1.6.x) has NO BOOT button, so the portal is triggered by DOUBLE-TAPPING
// the RST button. The "armed" flag is stored in NVS/flash, NOT RTC memory: the physical RST button
// drives the EN pin, a full hardware reset that WIPES RTC RAM on the ESP32 (RTC double-reset never
// fires). Flash survives it. Each boot arms the flag for ~3s; a 2nd reset in that window leaves it
// armed, and the next boot reads it set -> force portal.
#define PRODUCT_NAME  "R900 Reader"      // shown on the OLED + as the captive-portal heading
#define CFG_AP_NAME   "R900-Reader-Setup"
#define CFG_AP_PASS   "r900-setup"       // WPA2 on the setup AP: the save/factory APIs are unauthenticated,
                                         // so an open AP would allow drive-by tampering. Shown on the OLED.
#define DRD_WINDOW_MS 5000               // double-tap window (time to press RST again for setup)
static Preferences  prefs;
static char         cfgSsid[33];         // WiFi SSID  (we manage creds ourselves, not WiFiManager)
static char         cfgWpass[64];        // WiFi password (never sent to the config page)
static char         cfgServer[40];       // MQTT broker host/IP
static uint16_t     cfgPort = 1883;      // MQTT port
static char         cfgUser[32];         // MQTT username
static char         cfgPass[48];         // MQTT password
// ---- watch-list: meters the device tracks, each with an optional nickname (empty list = watch ALL) ----
#define MAX_WATCH 8
#define NICK_LEN  10                     // max nickname length (chars)
struct Watch { uint32_t id; char nick[NICK_LEN + 1]; };
static Watch        gWatch[MAX_WATCH];
static int          gWatchN = 0;
static uint32_t     gPreferred = 0;      // top-priority meter: drives channel selection + shows first (0 = none)
// "Watch all": report EVERY meter, ignoring the explicit list. Independently settable (HA master switch /
// portal empty-list), persisted in NVS. gWatch[] still holds the explicit picks so toggling back restores them.
static bool         gWatchAll = true;
static bool         watchAll() { return gWatchAll; }
static int          watchIdx(uint32_t id) { for (int i = 0; i < gWatchN; i++) if (gWatch[i].id == id) return i; return -1; }
static bool         isWatched(uint32_t id) { return gWatchAll || id == gPreferred || watchIdx(id) >= 0; }
static const char  *nickOf(uint32_t id) { int i = watchIdx(id); return (i >= 0 && gWatch[i].nick[0]) ? gWatch[i].nick : nullptr; }
// label for the OLED / logs: the nickname if set, else "Meter: <id>"
static void meterLabel(uint32_t id, char *buf, size_t n) {
  const char *nk = nickOf(id);
  if (nk) snprintf(buf, n, "%s", nk); else snprintf(buf, n, "Meter: %u", (unsigned)id);
}
static bool         diagEnabled = false; // publish diagnostic sensors to MQTT (toggle in the portal, NVS)
static uint32_t     lastDiag = 0;        // last diagnostic publish (ms)
static uint32_t     lastBatt = 0;        // last battery publish (ms)
#define BATT_MS     300000UL             // publish battery every 5 min
#ifdef BOARD_HELTEC_V4
#define BATT_PIN      1                  // Heltec V4: VBAT via ~1/4.9 divider on GPIO1 …
#define BATT_ADC_CTRL 37                 // … gated by ADC_CTRL (drive HIGH to enable the divider)
#else
#define BATT_PIN    35                   // LilyGO LoRa32 V2.1.6: VBAT/2 via 100K/100K divider on GPIO35
#endif
static void publishBatt();               // forward decl (defined below publishDiag)

// HA diagnostic sensors (watched freq / last-known-good / seconds since last decode). Published only
// when diagEnabled; passing en=false sends empty retained configs to REMOVE them from HA.
static void publishDiagDiscovery(bool en) {
  struct { const char *obj, *name, *tpl, *unit; } d[] = {
    {"watch_freq",   "Watch Frequency",        "{{ value_json.freq }}",    "MHz"},
    {"good_freq",    "Last-Known-Good Freq",   "{{ value_json.good }}",    "MHz"},
    {"since_decode", "Since Last Decode",      "{{ value_json.since_s }}", "s"},
  };
  char t[96], p[420];
  for (auto &x : d) {
    snprintf(t, sizeof(t), "homeassistant/sensor/" RDR_ID "_%s/config", x.obj);
    if (en) {
      snprintf(p, sizeof(p),
        "{\"name\":\"%s\",\"uniq_id\":\"" RDR_ID "_%s\",\"stat_t\":\"%s\",\"avty_t\":\"%s\","
        "\"ent_cat\":\"diagnostic\",\"unit_of_meas\":\"%s\",\"val_tpl\":\"%s\","
        "\"dev\":{\"ids\":[\"" RDR_ID "_reader\"]}}", x.name, x.obj, diagTopic, availTopic, x.unit, x.tpl);
      pubRetained(t, p);
    } else {
      mqtt.publish(t, "", true);            // empty retained payload removes the entity from HA
    }
  }
}

static void publishBattDiscovery() {
  char t[80], p[420];
  struct { const char *obj, *name, *dev_cla, *unit, *icon, *tpl; } d[] = {
    {"battery",     "Battery",      "battery",    "%",  nullptr,             "{{ value_json.pct | round(0) }}"},
    {"power_source","Power Source", nullptr,      nullptr, "mdi:power-plug", "{{ value_json.src }}"},
  };
  for (auto &x : d) {
    snprintf(t, sizeof(t), "homeassistant/sensor/" RDR_ID "_%s/config", x.obj);
    char dca[32] = "", unt[32] = "", ico[40] = "";
    if (x.dev_cla) snprintf(dca, sizeof(dca), "\"dev_cla\":\"%s\",", x.dev_cla);
    if (x.unit)    snprintf(unt, sizeof(unt), "\"unit_of_meas\":\"%s\",", x.unit);
    if (x.icon)    snprintf(ico, sizeof(ico), "\"ic\":\"%s\",", x.icon);
    snprintf(p, sizeof(p),
      "{\"name\":\"%s\",\"uniq_id\":\"" RDR_ID "_%s\",\"stat_t\":\"%s\",\"avty_t\":\"%s\","
      "\"ent_cat\":\"diagnostic\",%s%s%s\"val_tpl\":\"%s\","
      "\"dev\":{\"ids\":[\"" RDR_ID "_reader\"]}}",
      x.name, x.obj, battTopic, availTopic, dca, unt, ico, x.tpl);
    pubRetained(t, p);
  }
}

// HA connectivity binary_sensor for the board itself (fed by LWT/birth/heartbeat on AVAIL_TOPIC).
static void publishReaderDiscovery() {
  char p[400];
  snprintf(p, sizeof(p),
    "{\"name\":\"Reader Online\",\"obj_id\":\"" RDR_ID "_reader_online\",\"uniq_id\":\"" RDR_ID "_reader_online\","
    "\"stat_t\":\"%s\",\"dev_cla\":\"connectivity\",\"pl_on\":\"online\",\"pl_off\":\"offline\","
    "\"dev\":{\"ids\":[\"" RDR_ID "_reader\"],\"name\":\"" RDR_NAME "\",\"mf\":\"" RDR_MF "\",\"mdl\":\"" BOARD_NAME "\"}}",
    availTopic);
  mqtt.publish("homeassistant/binary_sensor/" RDR_ID "_reader_online/config", p, true);
}

// ---- writable HA controls: the device subscribes to <base>/reader/+/set (diag/watchall switches +
// setup/reboot/rescan buttons) and <base>/+/watch/set (per-meter watch switches), applies the change,
// persists to NVS, and echoes retained state so HA restores it across reboots. Heavy actions defer to loop().
static void publishControlsDiscovery();
static void publishReaderControlStates();
static void publishWatchState(uint32_t id);
static void publishWatchSwitchDiscovery(uint32_t id);
static void republishMeterSwitches();
static void onMqtt(char *topic, uint8_t *payload, unsigned int len);
static volatile bool gRebootReq = false, gSetupReq = false, gRescanReq = false;
static void persistWatch() {
  Preferences p; p.begin("r900", false);
  p.putInt("watchn", gWatchN);
  if (gWatchN) p.putBytes("watch", gWatch, gWatchN * sizeof(Watch)); else p.remove("watch");
  p.putUInt("pref", gPreferred);
  p.putBool("watchall", gWatchAll);
  p.end();
}
static void persistDiag() { Preferences p; p.begin("r900", false); p.putBool("diag", diagEnabled); p.end(); }

#define MQTT_RETRY_MS 30000UL      // connect() blocks on the TCP handshake; without a retry interval
static uint32_t lastMqttTry = 0;   // a down broker would stall the radio-capture loop on every pass
static void mqttEnsure() {
  if (WiFi.status() != WL_CONNECTED || mqtt.connected() || cfgServer[0] == '\0') return;
  if (lastMqttTry && millis() - lastMqttTry < MQTT_RETRY_MS) return;
  lastMqttTry = millis();
  String cid = RDR_ID "-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  // LWT: if we drop without a clean disconnect, the broker retains "offline" on AVAIL_TOPIC.
  if (mqtt.connect(cid.c_str(), cfgUser, cfgPass, availTopic, 0, true, "offline")) {
    mqtt.publish(availTopic, "online", true);     // birth (retained, overwrites the previous value)
    lastBeat = millis();
    publishReaderDiscovery();
    publishBattDiscovery();
    publishBatt(); lastBatt = millis();
    publishDiagDiscovery(diagEnabled);           // create or remove the diagnostic sensors per the toggle
    publishControlsDiscovery();                  // HA switches (diag/watch-all) + action buttons
    publishReaderControlStates();
    republishMeterSwitches();                    // re-advertise per-meter watch switches after a reconnect
    char sub[64];                                // command topics (re-subscribed on every reconnect)
    snprintf(sub, sizeof(sub), "%s/reader/+/set", cfgTopic); mqtt.subscribe(sub);
    snprintf(sub, sizeof(sub), "%s/+/watch/set",  cfgTopic); mqtt.subscribe(sub);
  }
}

static void publishDiscovery(uint32_t id) {
  char t[112], p[560];
  snprintf(t, sizeof(t), "homeassistant/sensor/lora32r900_%u_consumption/config", id);
  snprintf(p, sizeof(p),
    "{\"name\":\"Consumption\",\"uniq_id\":\"lora32r900_%u_consumption\","
    "\"stat_t\":\"%s/%u/state\",\"json_attr_t\":\"%s/%u/state\",\"avty_t\":\"%s\","
    "\"unit_of_meas\":\"gal\",\"dev_cla\":\"water\","
    "\"stat_cla\":\"total_increasing\",\"sug_dsp_prc\":1,"
    "\"val_tpl\":\"{{ (value_json.consumption | int) / 10 }}\","  // R900 reports 1/10 gal; name rides as an attribute
    "\"dev\":{\"ids\":[\"lora32r900_%u\"],\"name\":\"Neptune R900 (LoRa32) %u\",\"mf\":\"Neptune\",\"mdl\":\"R900\"}}",
    id, cfgTopic, id, cfgTopic, id, availTopic, id, id);
  pubRetained(t, p);
  snprintf(t, sizeof(t), "homeassistant/sensor/lora32r900_%u_leaknow/config", id);
  snprintf(p, sizeof(p),
    "{\"name\":\"Leak Now\",\"uniq_id\":\"lora32r900_%u_leaknow\",\"stat_t\":\"%s/%u/state\","
    "\"avty_t\":\"%s\","
    "\"val_tpl\":\"{{ value_json.leaknow }}\",\"dev\":{\"ids\":[\"lora32r900_%u\"]}}", id, cfgTopic, id, availTopic, id);
  pubRetained(t, p);
  snprintf(t, sizeof(t), "homeassistant/sensor/lora32r900_%u_rssi/config", id);
  snprintf(p, sizeof(p),
    "{\"name\":\"RSSI\",\"uniq_id\":\"lora32r900_%u_rssi\",\"stat_t\":\"%s/%u/state\","
    "\"avty_t\":\"%s\","
    "\"unit_of_meas\":\"dBm\",\"dev_cla\":\"signal_strength\",\"stat_cla\":\"measurement\","
    "\"val_tpl\":\"{{ value_json.rssi }}\",\"dev\":{\"ids\":[\"lora32r900_%u\"]}}", id, cfgTopic, id, availTopic, id);
  pubRetained(t, p);
}

static void publishReading(const R900 &r, int rssiVal) {
  if (!isWatched(r.id)) return;        // report watched meters only (all when the watch-list is empty)
  mqttEnsure();
  if (!mqtt.connected()) { Serial.println("  (mqtt offline — serial only)"); return; }
  int nsMax = nSeen < 8 ? nSeen : 8;
  bool known = false; for (int i = 0; i < nsMax; i++) if (seenIds[i] == r.id) known = true;
  // ring, not a hard cap: a 9th id evicts the oldest slot (re-publishing discovery on its return
  // is harmless) — otherwise meters past the 8th would publish state with no HA entity ever created.
  if (!known) { publishDiscovery(r.id); seenIds[nSeen % 8] = r.id; nSeen++; }
  const char *nk = nickOf(r.id);       // nickname rides along as an MQTT attribute (empty if unset)
  char t[64], p[224];
  snprintf(t, sizeof(t), "%s/%u/state", cfgTopic, r.id);
  snprintf(p, sizeof(p),
    "{\"id\":%u,\"name\":\"%s\",\"consumption\":%u,\"backflow\":%d,\"leak\":%d,\"leaknow\":%d,\"rssi\":%d}",
    r.id, nk ? nk : "", r.consumption, r.backflow, r.leak, r.leaknow, -rssiVal / 2);
  pubRetained(t, p);
  Serial.printf("  -> MQTT published (%s)\n", t);
}

// Retained ON/OFF for a per-meter watch switch (literal list membership, independent of Watch-all).
static void publishWatchState(uint32_t id) {
  char t[56]; snprintf(t, sizeof(t), "%s/%u/watch/state", cfgTopic, id);
  pubRetained(t, watchIdx(id) >= 0 ? "ON" : "OFF");
}
// Per-meter "Watched" switch. Published for EVERY heard meter (from upsertMeter), so an unwatched
// neighbour is still selectable from HA — otherwise picking meters there would be chicken-and-egg.
// Carries the full device block so the meter shows a proper name even before any sensor data arrives.
static void publishWatchSwitchDiscovery(uint32_t id) {
  char t[64], p[400];
  snprintf(t, sizeof(t), "homeassistant/switch/lora32r900_%u_watch/config", id);
  snprintf(p, sizeof(p),
    "{\"name\":\"Watched\",\"uniq_id\":\"lora32r900_%u_watch\",\"stat_t\":\"%s/%u/watch/state\","
    "\"cmd_t\":\"%s/%u/watch/set\",\"avty_t\":\"%s\",\"ent_cat\":\"config\",\"ic\":\"mdi:eye\","
    "\"dev\":{\"ids\":[\"lora32r900_%u\"],\"name\":\"Neptune R900 (LoRa32) %u\",\"mf\":\"Neptune\",\"mdl\":\"R900\"}}",
    id, cfgTopic, id, cfgTopic, id, availTopic, id, id);
  pubRetained(t, p);
  publishWatchState(id);
}
static void publishReaderControlStates() {
  char t[56];
  snprintf(t, sizeof(t), "%s/reader/diag/state", cfgTopic);     pubRetained(t, diagEnabled ? "ON" : "OFF");
  snprintf(t, sizeof(t), "%s/reader/watchall/state", cfgTopic); pubRetained(t, gWatchAll ? "ON" : "OFF");
}
static void publishControlsDiscovery() {
  char t[80], p[400];
  snprintf(t, sizeof(t), "homeassistant/switch/" RDR_ID "_diag/config");
  snprintf(p, sizeof(p),
    "{\"name\":\"Diagnostics\",\"uniq_id\":\"" RDR_ID "_diag\",\"stat_t\":\"%s/reader/diag/state\","
    "\"cmd_t\":\"%s/reader/diag/set\",\"avty_t\":\"%s\",\"ent_cat\":\"config\",\"ic\":\"mdi:bug-check\","
    "\"dev\":{\"ids\":[\"" RDR_ID "_reader\"]}}", cfgTopic, cfgTopic, availTopic);
  pubRetained(t, p);
  snprintf(t, sizeof(t), "homeassistant/switch/" RDR_ID "_watchall/config");
  snprintf(p, sizeof(p),
    "{\"name\":\"Watch All Meters\",\"uniq_id\":\"" RDR_ID "_watchall\",\"stat_t\":\"%s/reader/watchall/state\","
    "\"cmd_t\":\"%s/reader/watchall/set\",\"avty_t\":\"%s\",\"ent_cat\":\"config\",\"ic\":\"mdi:eye-check\","
    "\"dev\":{\"ids\":[\"" RDR_ID "_reader\"]}}", cfgTopic, cfgTopic, availTopic);
  pubRetained(t, p);
  struct { const char *obj, *name, *ic; } btn[] = {
    {"setup",  "Enter Setup Mode", "mdi:cog"},
    {"reboot", "Reboot",           "mdi:restart"},
    {"rescan", "Rescan Channels",  "mdi:radar"},
  };
  for (auto &b : btn) {
    snprintf(t, sizeof(t), "homeassistant/button/" RDR_ID "_%s/config", b.obj);
    snprintf(p, sizeof(p),
      "{\"name\":\"%s\",\"uniq_id\":\"" RDR_ID "_%s\",\"cmd_t\":\"%s/reader/%s/set\",\"avty_t\":\"%s\","
      "\"ent_cat\":\"config\",\"ic\":\"%s\",\"dev\":{\"ids\":[\"" RDR_ID "_reader\"]}}",
      b.name, b.obj, cfgTopic, b.obj, availTopic, b.ic);
    pubRetained(t, p);
  }
}
// MQTT command handler (runs inside mqtt.loop()). Switches carry "ON"/"OFF"; buttons any payload.
static void onMqtt(char *topic, uint8_t *payload, unsigned int len) {
  char msg[8]; unsigned int n = len < sizeof(msg) - 1 ? len : sizeof(msg) - 1;
  memcpy(msg, payload, n); msg[n] = 0;
  bool on = (n >= 2 && msg[0] == 'O' && msg[1] == 'N');
  size_t bl = strlen(cfgTopic);
  if (strncmp(topic, cfgTopic, bl) != 0 || topic[bl] != '/') return;
  const char *sub = topic + bl + 1;                      // past "<base>/"
  if (strncmp(sub, "reader/", 7) == 0) {
    const char *name = sub + 7;
    if      (!strcmp(name, "diag/set"))     { diagEnabled = on; persistDiag(); publishDiagDiscovery(diagEnabled); publishReaderControlStates(); Serial.printf("MQTT: diag=%d\n", on); }
    else if (!strcmp(name, "watchall/set")) { gWatchAll = on; persistWatch(); publishReaderControlStates(); Serial.printf("MQTT: watchall=%d\n", on); }
    else if (!strcmp(name, "setup/set"))    gSetupReq = true;
    else if (!strcmp(name, "reboot/set"))   gRebootReq = true;
    else if (!strcmp(name, "rescan/set"))   gRescanReq = true;
    return;
  }
  const char *slash = strchr(sub, '/');                  // per-meter: "<id>/watch/set"
  if (!slash || strcmp(slash, "/watch/set") != 0) return;
  uint32_t id = strtoul(sub, nullptr, 10);
  if (id == 0) return;
  int wi = watchIdx(id);
  if (on) {
    if (wi < 0 && gWatchN < MAX_WATCH) { gWatch[gWatchN].id = id; gWatch[gWatchN].nick[0] = 0; gWatchN++; persistWatch(); Serial.printf("MQTT: watch +%u\n", id); }
    else if (wi < 0) Serial.printf("MQTT: watch-list full (%d) — ignoring +%u\n", MAX_WATCH, id);
  } else if (wi >= 0) {
    for (int i = wi; i < gWatchN - 1; i++) gWatch[i] = gWatch[i + 1];
    gWatchN--; persistWatch(); Serial.printf("MQTT: watch -%u\n", id);
  }
  publishWatchState(id);                                 // echo (snaps HA back if a change was rejected)
}

// ---- onboard SSD1306 OLED status display ----
// reset = U8X8_PIN_NONE: do NOT drive GPIO16 (faults on the ESP32-PICO-D4 -> boot-loop). The panel
// powers up reset-free and ACKs on I2C, so no reset pulse is needed.
#ifdef BOARD_HELTEC_V4
U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, /*rst*/ 21, /*scl*/ 18, /*sda*/ 17);  // panel RST is wired on this board
#else
U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, /*rst*/ U8X8_PIN_NONE, /*scl*/ 22, /*sda*/ 21);
#endif
#define RX_ACTIVE_MS  600000UL        // "receiving" indicator on if any decode within 10 min
static bool     oledPresent = false;  // set true only if a panel ACKs at 0x3C (else run headless)
static uint32_t lastAnyMs = 0;        // millis() of ANY meter's last decode (RX-active indicator)

// ---- discovery table: every recently-heard meter (id + reading + signal). Drives the display
// rotation AND the config pick-list; persisted to NVS so the pick-list survives reboots. ----
#define MAX_METERS   8
#define METER_TTL_MS 900000UL         // 15 min: a meter not heard within this is pruned (stale removal)
#define ROT_MS       10000             // OLED dwells 10s on each shown meter before rotating to the next
#define ROT_BLINK_MS 100              // blank the meter label this long on each rotation (visual cue it changed)
struct MeterSlot { uint32_t id; R900 r; int rssi; uint32_t lastMs; };
static MeterSlot meters[MAX_METERS];
static int       nMeters = 0;
static int       rotPos  = 0;         // position within the VISIBLE (watched) subset
static uint32_t  rotAt   = 0;
static int       curMeterIdx = -1;    // index into meters[] currently in focus (-1 = none); drives OLED+LED
static int       gVisN   = 0;         // # of currently-visible (watched & heard) meters

static void saveDiscovered();         // defined later (needs Preferences)

// indices of meters that should be shown/reported: the watched ones, or ALL if the watch-list is empty.
// The preferred meter (if heard + watched) is ordered first so it leads the rotation.
static int visibleMeters(int *out) {
  int n = 0;
  if (gPreferred && isWatched(gPreferred))
    for (int i = 0; i < nMeters; i++) if (meters[i].id == gPreferred) { out[n++] = i; break; }
  for (int i = 0; i < nMeters; i++) {
    if (!isWatched(meters[i].id)) continue;
    if (gPreferred && meters[i].id == gPreferred) continue;   // already placed first
    out[n++] = i;
  }
  return n;
}
static void pruneMeters() {           // drop stale meters; persist if the set changed
  uint32_t now = millis(); int w = 0; bool changed = false;
  for (int i = 0; i < nMeters; i++) {
    if (now - meters[i].lastMs < METER_TTL_MS) meters[w++] = meters[i];
    else changed = true;
  }
  nMeters = w;
  if (changed) saveDiscovered();
}
static void upsertMeter(const R900 &r, int rssi) {   // add or refresh a meter; evict the oldest if full
  uint32_t now = millis();
  for (int i = 0; i < nMeters; i++)
    if (meters[i].id == r.id) { meters[i].r = r; meters[i].rssi = rssi; meters[i].lastMs = now; return; }
  int slot;
  if (nMeters < MAX_METERS) slot = nMeters++;
  else { slot = 0; for (int i = 1; i < nMeters; i++) if (meters[i].lastMs < meters[slot].lastMs) slot = i; }
  meters[slot].id = r.id; meters[slot].r = r; meters[slot].rssi = rssi; meters[slot].lastMs = now;
  saveDiscovered();                   // a new/replaced meter id -> persist the discovered set
  if (mqtt.connected()) publishWatchSwitchDiscovery(r.id);  // expose a HA "Watched" switch even for unwatched meters
}
// Re-advertise every known meter's watch switch — called on each (re)connect so switches survive a
// broker retained-wipe or a meter first heard during an MQTT outage (upsertMeter skips those).
static void republishMeterSwitches() {
  for (int i = 0; i < nMeters; i++) publishWatchSwitchDiscovery(meters[i].id);
}

// ids the RS corrector is allowed to repair toward (see r900_decode): configured or recently heard
static bool rsIdKnown(uint32_t id) {
  if ((gPreferred && id == gPreferred) || watchIdx(id) >= 0) return true;
  for (int i = 0; i < nMeters; i++) if (meters[i].id == id) return true;
  return false;
}

// A decreasing register on an RS-valid frame is a genuine anomaly (meter swap/rollover), not RF
// corruption — worth a log line, but not worth blocking the publish. (The former two-decode
// plausibility gate lived here; the RS(31,26) syndrome check in r900_decode superseded it.)
static void warnIfDecreasing(const R900 &r) {
  for (int i = 0; i < nMeters; i++)
    if (meters[i].id == r.id && meters[i].r.consumption && r.consumption < meters[i].r.consumption) {
      Serial.printf("  NOTE: consumption decreased on RS-valid frame (id=%u %u -> %u)\n",
                    (unsigned)r.id, (unsigned)meters[i].r.consumption, (unsigned)r.consumption);
      return;
    }
}
// advance rotation among the VISIBLE subset; record which meter is in focus (for the OLED + leak LED)
static void tickRotation() {
  pruneMeters();
  int idx[MAX_METERS]; gVisN = visibleMeters(idx);
  if (gVisN == 0) { curMeterIdx = -1; rotPos = 0; return; }
  if (rotPos >= gVisN) rotPos = 0;
  if (millis() - rotAt >= ROT_MS) { rotPos = (rotPos + 1) % gVisN; rotAt = millis(); }
  curMeterIdx = idx[rotPos];
}

// ---- watched frequency + auto-hop fallback ----
#define DECODE_TIMEOUT_MS   900000UL  // once a meter's been heard: 15 min silence -> hop. Covers the
                                      // ~12 min worst-case revisit (median ~2.3 min) without false-hopping.
#define DISCOVER_TIMEOUT_MS 180000UL  // hop every 3 min while actively discovering (no meter locked yet)
// How long to hold this channel before hopping:
//  - watch-all mode (nothing configured): keep sweeping every 3 min to surface EVERY meter around, even
//    after decodes — otherwise the first decode locks us on one window and we only see its traffic.
//  - a specific meter is watched: park & hold (15 min) once we've heard it, hop fast (3 min) until then.
static uint32_t hopTimeout() {
  if (watchAll()) return DISCOVER_TIMEOUT_MS;
  return (lastAnyMs == 0) ? DISCOVER_TIMEOUT_MS : DECODE_TIMEOUT_MS;
}
static float    watchFreq = 916.300f; // currently parked frequency (shown in the OLED header)
static float    goodFreq  = 0;        // last frequency that produced a decode (persisted in NVS)
static uint32_t lastDecodeRef = 0;    // millis() baseline for the decode-timeout (reset on boot/decode/hop)
static bool     gRadioFault = false;  // RSSI flatlined and re-init didn't recover (shown on OLED + diag)

// ---- channel productivity: survey ranking + runtime interferer detection ----
// The boot survey scores every window by duty; we hop in *cleanest-first* order (chanRank) instead of
// linearly, so discovery jumps to the productive ~916 region rather than crawling through the band's
// interferer zone (911-band survey flagged 913.5-914.5 as bursty-but-undecodable). Duty alone can't
// spot a *bursty* interferer (moderate average duty), so we also watch a runtime signal: bursts that
// keep arriving on a channel but never decode == interferer -> bail early and remember it.
#define N_WINDOWS 40
static float    chanRank[N_WINDOWS];  // survey windows, sorted ascending by duty (cleanest first)
static int      nRank = 0;
static uint32_t chanArriveMs = 0;     // millis() we parked on the current watchFreq
static int      chanNoDecode = 0;     // # bursts seen with NO decode since arriving on this channel
static int      chanContinuous = 0;   // subset of the above that were continuous-carrier (interferer sig)
static int      chanDecodes  = 0;     // # decodes since arriving (>0 => proven-good, never bail)
#ifdef BOARD_HELTEC_V4
// SX1262 is a marginal R900 front end: it decodes only ~1 in ~11 R900LIKE bursts (bench 2026-07-05),
// so 45s/3-bursts false-flags a REAL meter channel as an interferer before it can land a decode —
// the reader then roams forever and never marks any channel productive. Set the bail ABOVE the 3-min
// DISCOVER_TIMEOUT_MS so the discovery-hop (not the bail) bounds the dwell: 3 min at ~9%/burst is
// >99% likely to catch a decode on a genuine channel, and a pure interferer still gets left after
// that 3-min sweep tick. (On the SX1276 the fast 45s bail is right because it decodes near-instantly.)
#define BURST_BAIL_MS   240000UL
#define BURST_BAIL_MIN  30
#else
#define BURST_BAIL_MS   45000UL       // give a channel this long, and...
#define BURST_BAIL_MIN  3             // ...if >=3 bursts arrived but none decoded, it's an interferer -> hop
#endif
// short memory of recently-bailed (interferer) channels so the ranked hop doesn't re-park on them
#define BAIL_MEM     4
#define BAIL_TTL_MS  600000UL         // 10 min
static float    bailFreq[BAIL_MEM];
static uint32_t bailAt[BAIL_MEM];
static int      bailPos = 0;
static bool isBailed(float f) {
  for (int i = 0; i < BAIL_MEM; i++)
    if (bailAt[i] && fabsf(bailFreq[i] - f) < 0.01f && millis() - bailAt[i] < BAIL_TTL_MS) return true;
  return false;
}
static void markBailed(float f) { bailFreq[bailPos] = f; bailAt[bailPos] = millis(); bailPos = (bailPos + 1) % BAIL_MEM; }
static void resetChanStats() { chanArriveMs = millis(); chanNoDecode = 0; chanContinuous = 0; chanDecodes = 0; }
// soft memory of just-tried windows so hops sweep DIFFERENT clean windows (cover the productive core in
// rank order) instead of snapping back to the single best one; entries expire after ~2 revisit periods.
#define VISIT_MEM    6
#define VISIT_TTL_MS 300000UL         // 5 min (~2x the ~2.3 min median revisit)
static float    visitFreq[VISIT_MEM];
static uint32_t visitAt[VISIT_MEM];
static int      visitPos = 0;
static bool isRecent(float f) {
  for (int i = 0; i < VISIT_MEM; i++)
    if (visitAt[i] && fabsf(visitFreq[i] - f) < 0.01f && millis() - visitAt[i] < VISIT_TTL_MS) return true;
  return false;
}
static void markVisited(float f) { visitFreq[visitPos] = f; visitAt[visitPos] = millis(); visitPos = (visitPos + 1) % VISIT_MEM; }

// ---- leak LED (the board's one user LED, GPIO25; the red power LED is hardwired = power indicator) ----
#ifdef BOARD_HELTEC_V4
#define LEAK_LED_PIN  35              // Heltec V4 white LED; active-high
#else
#define LEAK_LED_PIN  25              // LED_BUILTIN on this board (ttgo-lora32-v21new); active-high (HIGH = lit)
#endif
static Ticker  leakTicker;
static void    leakToggle() { static bool on = false; on = !on; digitalWrite(LEAK_LED_PIN, on); }
// 0=none -> off, 1=intermittent -> slow flash, 2=continuous/now -> fast flash
static void    setLeakLed(int leaknow) {
  leakTicker.detach();
  if      (leaknow == 1) leakTicker.attach_ms(1500, leakToggle);  // slow flash (1.5s) = intermittent leak
  else if (leaknow == 2) leakTicker.attach_ms(500, leakToggle);   // fast flash (0.5s) = definite leak now
  else                   digitalWrite(LEAK_LED_PIN, LOW);         // no leak -> off
}
// drive the leak LED from the meter currently in focus on the display (curMeterIdx).
// Guarded so we only re-arm the flash ticker when the leak state actually changes.
static void updateLeakLed() {
  static int last = -1;
  int want = (curMeterIdx >= 0) ? meters[curMeterIdx].r.leaknow : 0;
  if (want != last) { setLeakLed(want); last = want; }
}

static const char *leakText(int l) {
  static const char *t[] = {"none", "1-2 days", "3-7 days", "8-14 days", "15-21 days", "22-34 days", "35+ days"};
  return (l >= 0 && l <= 6) ? t[l] : "?";
}
static const char *leaknowText(int n) { return n == 0 ? "None" : n == 1 ? "Intermittent" : n == 2 ? "Continuous" : "?"; }

// small WiFi glyph (stacked top-arcs) at left x; filled arcs = connected, dot+slash = not
static void drawWifi(int x, bool on) {
  if (on) {
    u8g2.drawCircle(x + 6, 10, 7, U8G2_DRAW_UPPER_RIGHT | U8G2_DRAW_UPPER_LEFT);
    u8g2.drawCircle(x + 6, 10, 4, U8G2_DRAW_UPPER_RIGHT | U8G2_DRAW_UPPER_LEFT);
    u8g2.drawDisc(x + 6, 10, 1);
  } else {
    u8g2.drawDisc(x + 6, 10, 1);
    u8g2.drawLine(x + 1, 2, x + 11, 10);   // slash = offline
  }
}
// a small labelled status box: filled = on, hollow = off
static void drawFlag(int x, const char *label, bool on) {
  u8g2.setFont(u8g2_font_5x7_tf);
  u8g2.drawStr(x, 9, label);
  int bx = x + (int)strlen(label) * 5 + 2;
  if (on) u8g2.drawBox(bx, 3, 7, 7); else u8g2.drawFrame(bx, 3, 7, 7);
}

// render one full OLED frame. showMeterTitle=false leaves the meter's id/nickname line blank
// (used for the brief rotation blink so the eye registers that the screen changed).
static void renderFrame(bool showMeterTitle) {
  if (!oledPresent) return;
  bool wifi = (WiFi.status() == WL_CONNECTED);
  bool mq   = mqtt.connected();
  bool rx   = (lastAnyMs != 0) && (millis() - lastAnyMs < RX_ACTIVE_MS);
  u8g2.clearBuffer();
  // top status bar: WiFi icon + MQTT + RX flags + watched frequency (right-aligned)
  drawWifi(0, wifi);
  drawFlag(18, "MQTT", mq);
  drawFlag(52, "RX", rx);
  char fb[10];
  if (gRadioFault) snprintf(fb, sizeof(fb), "RF FAULT");      // radio dead: replaces the freq readout
  else             snprintf(fb, sizeof(fb), "%.2f", watchFreq);   // e.g. 916.25
  u8g2.setFont(u8g2_font_5x7_tf);
  u8g2.drawStr(128 - (int)strlen(fb) * 5, 9, fb);
  u8g2.drawHLine(0, 13, 128);
  // body
  u8g2.setFont(u8g2_font_6x12_tf);
  if (curMeterIdx < 0) {
    // nothing in focus yet: listening (watch-all) or waiting for the watched meter(s)
    uint32_t el  = millis() - (watchAll() ? chanArriveMs : lastDecodeRef);  // countdown to the next channel hop
    uint32_t rem = (hopTimeout() > el) ? (hopTimeout() - el) / 1000 : 0;
    char c[26]; snprintf(c, sizeof(c), "New chan in %lu:%02lu",
                         (unsigned long)(rem / 60), (unsigned long)(rem % 60));
    if (watchAll()) {
      u8g2.drawStr(0, 30, "Listening for meters");
      u8g2.drawStr(0, 46, c);                                    // <-- countdown to the frequency change
      if (!wifi) u8g2.drawStr(0, 62, "2x RST = setup");          // OOBE discoverability hint
    } else {
      u8g2.drawStr(0, 27, gWatchN > 1 ? "Waiting for meters" : "Waiting for meter");
      char nm[20]; meterLabel(gPreferred ? gPreferred : gWatch[0].id, nm, sizeof(nm));
      u8g2.drawStr(0, 41, nm);
      u8g2.drawStr(0, 58, c);
    }
  } else {
    MeterSlot &m = meters[curMeterIdx];
    const char *nk = nickOf(m.id);
    // Static part (never blinks): the preferred '*' plus the "Meter: " label — shown for BOTH ids and
    // nicknames. Only the id/nickname VALUE blinks on rotation.
    char l[28];
    char stat[16]; snprintf(stat, sizeof(stat), "Meter: ");
    u8g2.drawStr(0, 26, stat);
    if (showMeterTitle) {
      char val[16];
      if (nk) snprintf(val, sizeof(val), "%s", nk);
      else    snprintf(val, sizeof(val), "%u", (unsigned)m.id);
      u8g2.drawStr(u8g2.getStrWidth(stat), 26, val);            // id/nickname — blanked during the rotation blink
    }
    char ix[8]; snprintf(ix, sizeof(ix), "%d/%d", rotPos + 1, gVisN);
    u8g2.drawStr(128 - (int)strlen(ix) * 6, 26, ix);             // compact "2/5" indicator, top-right
    snprintf(l, sizeof(l), "Leak: %s", leakText(m.r.leak));      u8g2.drawStr(0, 38, l);
    snprintf(l, sizeof(l), "Now: %s", leaknowText(m.r.leaknow)); u8g2.drawStr(0, 50, l);
    uint32_t ago = (millis() - m.lastMs) / 1000;
    if (ago < 60) snprintf(l, sizeof(l), "Updated: %lus ago", (unsigned long)ago);
    else          snprintf(l, sizeof(l), "Updated: %lum %lus ago", (unsigned long)(ago / 60), (unsigned long)(ago % 60));
    u8g2.drawStr(0, 62, l);
  }
  u8g2.sendBuffer();
}

// draw the OLED. When the rotation advances to a DIFFERENT meter, briefly blank the id/nickname line
// first (a short flash) so it's obvious the screen changed before the new meter is written.
static void drawDisplay() {
  if (!oledPresent) return;
  static uint32_t shownId = 0;
  uint32_t curId = (curMeterIdx >= 0) ? meters[curMeterIdx].id : 0;
  bool blink = (curId && shownId && curId != shownId);   // rotated to a new meter (not first appearance)
  shownId = curId;
  if (blink) { renderFrame(false); delay(ROT_BLINK_MS); } // flash the label blank, then draw the new one
  renderFrame(true);
}

#ifdef SCREENSHOT
// DEV/DOCS ONLY (build env:screenshot): whenever the OLED image changes, dump the raw 1024-byte
// U8g2 framebuffer as hex over serial so experiments/capture_screens.py can rebuild it as a PNG.
// Not compiled into the normal firmware. Call this from every loop; it self-throttles + de-dupes.
static void maybeDumpScreen() {
  if (!oledPresent) return;
  static uint32_t prevHash = 1; static uint32_t lastMs = 0;
  if (millis() - lastMs < 250) return;                 // throttle
  uint8_t *b = u8g2.getBufferPtr();
  const int N = u8g2.getBufferTileWidth() * u8g2.getBufferTileHeight() * 8;   // 16*8*8 = 1024
  uint32_t h = 2166136261u; for (int i = 0; i < N; i++) h = (h ^ b[i]) * 16777619u;  // FNV-1a
  if (h == prevHash) return;                           // screen unchanged since last dump
  prevHash = h; lastMs = millis();
  Serial.printf("---SCREEN %d %d---\n", 128, 64);
  for (int i = 0; i < N; i++) Serial.printf("%02x", b[i]);
  Serial.println("\n---ENDSCREEN---");
}
#endif

// shown on the OLED while the config portal is open (double-tap RST / FORCE_SETUP)
static void portalOnOLED() {
  if (!oledPresent) return;
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x12_tf);
  u8g2.drawStr(0, 12, "Setup mode");
  u8g2.drawHLine(0, 15, 128);
  u8g2.drawStr(0, 26, "Join WiFi:");
  u8g2.drawStr(6, 38, CFG_AP_NAME);
  u8g2.drawStr(0, 50, "Pass: " CFG_AP_PASS);
  u8g2.drawStr(0, 62, "open 192.168.4.1");
  u8g2.sendBuffer();
}

// Wipe all persisted config + data (NVS r900 + drd) and stored WiFi creds, then reboot to OOBE state.
static void factoryReset() {
  Serial.println("FACTORY RESET — clearing stored config + data, rebooting");
  if (oledPresent) {
    u8g2.clearBuffer(); u8g2.setFont(u8g2_font_6x12_tf);
    u8g2.drawStr(0, 32, "Factory reset...");
    u8g2.drawStr(0, 48, "erasing settings");
    u8g2.sendBuffer();
  }
  Preferences p;
  p.begin("r900", false); p.clear(); p.end();   // blank; loadConfig has no defaults to fall back to
  p.begin("drd",  false); p.clear(); p.end();
  WiFi.disconnect(true, true);     // also erase stored WiFi credentials from NVS
  delay(600);
  ESP.restart();
}

// Persist the discovered-meters table (id + signal) so the config pick-list survives reboots.
// Dirty-flag + throttled: the 15-min TTL prune/re-hear cycle would otherwise trickle NVS writes
// all day for convenience data.
#define DISC_SAVE_MS 300000UL
static bool     discDirty = false;
static uint32_t lastDiscSave = 0;
static void saveDiscovered() { discDirty = true; }
static void flushDiscovered(bool force) {
  if (!discDirty || (!force && millis() - lastDiscSave < DISC_SAVE_MS)) return;
  struct __attribute__((packed)) D { uint32_t id; uint8_t rssi; } blob[MAX_METERS];
  for (int i = 0; i < nMeters; i++) { blob[i].id = meters[i].id; blob[i].rssi = (uint8_t)meters[i].rssi; }
  Preferences p; p.begin("r900", false);
  if (nMeters) p.putBytes("disc", blob, nMeters * sizeof(D)); else p.remove("disc");
  p.end();
  discDirty = false; lastDiscSave = millis();
}
// Load the persisted discovered list into the live table so the setup pick-list shows prior
// discoveries immediately; live decodes during setup then refresh/extend it.
static void loadDiscovered() {
  struct __attribute__((packed)) D { uint32_t id; uint8_t rssi; } blob[MAX_METERS];
  Preferences p; p.begin("r900", true);
  size_t sz = p.getBytesLength("disc"); int n = 0;
  if (sz && sz <= sizeof(blob)) { p.getBytes("disc", blob, sz); n = sz / sizeof(D); }
  p.end();
  nMeters = 0;
  uint32_t now = millis();
  for (int i = 0; i < n && i < MAX_METERS; i++) {
    meters[i].id = blob[i].id; meters[i].rssi = blob[i].rssi; meters[i].lastMs = now;
    memset(&meters[i].r, 0, sizeof(meters[i].r)); meters[i].r.id = blob[i].id;
    nMeters++;
  }
}
// ===================================================================================================
// Custom config portal: serves a single-page app + JSON API from our own WebServer (replaces
// WiFiManager). Runs only in setup mode (double-tap RST / FORCE_SETUP). Save persists WITHOUT
// rebooting; Apply reboots. Reachable on the SoftAP (192.168.4.1) and the home IP if creds work.
// ===================================================================================================
static WebServer     webServer(80);
static DNSServer     dnsServer;
static volatile bool gApply = false, gFactory = false;
static bool          gApMode = false;   // true = serving the config AP (setup/offline); false = STA on the LAN

// Placeholder page (the polished SPA from experiments/ui/redesign-device.html gets embedded next).
#include "portal_page.h"   // PROGMEM PORTAL_PAGE, auto-generated from experiments/ui/redesign-device.html

// Nicknames are embedded into raw snprintf JSON payloads and topics into MQTT topic strings, so
// they must be kept JSON-safe ('"' '\' control chars) and topic-safe ('+' '#' spaces) at the source.
static void sanitizeNick(char *s) {
  char *w = s;
  for (char *rd = s; *rd; rd++) if (*rd >= 0x20 && *rd != '"' && *rd != '\\') *w++ = *rd;
  *w = 0;
}
static void sanitizeTopic(char *s) {
  char *w = s;
  for (char *rd = s; *rd; rd++)
    if (isalnum((unsigned char)*rd) || *rd == '_' || *rd == '-' || *rd == '/') *w++ = *rd;
  *w = 0;
}

// All config comes from NVS (set via the portal). No compile-time defaults: a fresh or factory-reset
// device is blank (empty WiFi/MQTT, watch-all) until the user configures it in the setup portal.
static void loadConfig() {
  prefs.begin("r900", false);
  prefs.getString("ssid",   "").toCharArray(cfgSsid,   sizeof(cfgSsid));
  prefs.getString("wpass",  "").toCharArray(cfgWpass,  sizeof(cfgWpass));
  prefs.getString("server", "").toCharArray(cfgServer, sizeof(cfgServer));
  cfgPort = prefs.getUShort("port", 1883);
  prefs.getString("user",   "").toCharArray(cfgUser,   sizeof(cfgUser));
  prefs.getString("pass",   "").toCharArray(cfgPass,   sizeof(cfgPass));
  prefs.getString("topic", "r900_meter").toCharArray(cfgTopic, sizeof(cfgTopic));
  sanitizeTopic(cfgTopic);
  if (cfgTopic[0] == '\0') strcpy(cfgTopic, "r900_meter");
  buildTopics();
  diagEnabled = prefs.getBool("diag", false);
  if (prefs.isKey("watchn")) {
    gWatchN = prefs.getInt("watchn", 0); if (gWatchN > MAX_WATCH) gWatchN = MAX_WATCH;
    if (gWatchN > 0) prefs.getBytes("watch", gWatch, gWatchN * sizeof(Watch));
    for (int i = 0; i < gWatchN; i++) { gWatch[i].nick[NICK_LEN] = 0; sanitizeNick(gWatch[i].nick); }
    gPreferred = prefs.getUInt("pref", 0);
  } else { gWatchN = 0; gPreferred = 0; }             // never configured -> watch all
  // Independently settable from HA; default preserves the legacy "empty list = watch all" meaning on upgrade.
  gWatchAll = prefs.getBool("watchall", gWatchN == 0 && gPreferred == 0);
  prefs.end();
}

// Connect STA with stored creds (standalone-first). Returns whether connected.
static bool connectWifi(uint32_t timeoutMs) {
  if (cfgSsid[0] == '\0') return false;
  WiFi.mode(WIFI_STA);
  WiFi.begin(cfgSsid, cfgWpass);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < timeoutMs) delay(150);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);   // keep the modem awake so ICMP echo (ping) answers reliably; negligible cost on USB power
  return WiFi.status() == WL_CONNECTED;
}

static void apJson(JsonArray &aps, int n) {
  struct AP { String ssid; int rssi; bool enc; } list[24]; int m = 0;
  for (int i = 0; i < n && m < 24; i++) {            // dedupe by SSID, keep the strongest signal
    String ss = WiFi.SSID(i); if (!ss.length()) continue;   // skip hidden networks
    int found = -1; for (int j = 0; j < m; j++) if (list[j].ssid == ss) { found = j; break; }
    if (found >= 0) { if (WiFi.RSSI(i) > list[found].rssi) list[found].rssi = WiFi.RSSI(i); continue; }
    list[m].ssid = ss; list[m].rssi = WiFi.RSSI(i); list[m].enc = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN); m++;
  }
  for (int i = 1; i < m; i++) {                       // insertion-sort strongest first
    AP k = list[i]; int j = i - 1;
    while (j >= 0 && list[j].rssi < k.rssi) { list[j + 1] = list[j]; j--; }
    list[j + 1] = k;
  }
  for (int i = 0; i < m && i < 16; i++) {
    JsonObject a = aps.createNestedObject();
    a["ssid"] = list[i].ssid; a["rssi"] = list[i].rssi; a["enc"] = list[i].enc;
  }
}
// GET /api/state — config + AP scan + discovered/watched meters (passwords as "set" flags only)
static void apiState() {
  DynamicJsonDocument d(8192);
  d["ap"]   = WiFi.isConnected() ? WiFi.SSID() : String("");
  d["ip"]   = WiFi.isConnected() ? WiFi.localIP().toString() : String("");
  d["ssid"] = cfgSsid;
  d["wifiPwSet"] = (cfgWpass[0] != '\0');
  d["server"] = cfgServer; d["port"] = cfgPort; d["user"] = cfgUser;
  d["mqttPwSet"] = (cfgPass[0] != '\0'); d["topic"] = cfgTopic; d["diag"] = diagEnabled;
  // live device-status block for the always-on status page (never carries any password)
  JsonObject dev = d.createNestedObject("device");
  dev["mode"] = gApMode ? "ap" : "sta";
  dev["wifi"] = WiFi.isConnected();
  dev["ssid"] = WiFi.isConnected() ? WiFi.SSID() : String("");
  dev["ip"]   = WiFi.isConnected() ? WiFi.localIP().toString()
                                   : (gApMode ? WiFi.softAPIP().toString() : String(""));
  dev["mqtt"] = mqtt.connected();
  dev["freq"] = watchFreq;
  if (lastAnyMs) dev["sinceDecode"] = (millis() - lastAnyMs) / 1000; else dev["sinceDecode"] = nullptr;
#ifdef FIXED_FREQ
  dev["nextHop"] = nullptr;                          // pinned channel: no auto-hop
#else
  uint32_t el = millis() - (watchAll() ? chanArriveMs : lastDecodeRef);   // same countdown the OLED shows
  dev["nextHop"] = (hopTimeout() > el) ? (hopTimeout() - el) / 1000 : 0;
#endif
  int n = WiFi.scanComplete();
  if (n < 0) WiFi.scanNetworks(true);          // kick async scan if none ready
  JsonArray aps = d.createNestedArray("aps");
  apJson(aps, n < 0 ? 0 : n);
  // meters: merge discovered (NVS) + watched
  // Meters come from the live table (meters[]): in setup mode it's seeded from NVS by loadDiscovered()
  // and refreshed by the live discovery loop, so the pick-list updates as new meters are heard.
  JsonArray ms = d.createNestedArray("meters");
  bool added[MAX_WATCH] = {false};
  for (int i = 0; i < nMeters; i++) {
    JsonObject m = ms.createNestedObject();
    m["id"] = meters[i].id; m["dbm"] = -(int)meters[i].rssi / 2;
    int wi = watchIdx(meters[i].id);
    m["nick"] = (wi >= 0) ? gWatch[wi].nick : ""; m["watched"] = (wi >= 0);
    m["preferred"] = (meters[i].id == gPreferred);
    m["cons"] = meters[i].r.consumption;             // raw 1/10-gallon count; UI divides by 10 for display
    m["leak"] = meters[i].r.leak; m["leaknow"] = meters[i].r.leaknow;
    m["age"]  = (millis() - meters[i].lastMs) / 1000;
    if (wi >= 0) added[wi] = true;
  }
  for (int i = 0; i < gWatchN; i++) {
    if (added[i]) continue;
    JsonObject m = ms.createNestedObject();
    m["id"] = gWatch[i].id; m["dbm"] = nullptr; m["nick"] = gWatch[i].nick;   // null = not heard yet
    m["watched"] = true; m["preferred"] = (gWatch[i].id == gPreferred);
    m["cons"] = nullptr; m["leak"] = 0; m["leaknow"] = 0; m["age"] = nullptr;
  }
  String out; serializeJson(d, out);
  webServer.send(200, "application/json", out);
}
// GET /api/scan — fresh Wi-Fi scan
static void apiScan() {
  WiFi.scanNetworks(true); delay(50);
  int n = WiFi.scanComplete();
  DynamicJsonDocument d(2048); JsonArray aps = d.createNestedArray("aps");
  apJson(aps, n < 0 ? 0 : n);
  String out; serializeJson(d, out);
  webServer.send(200, "application/json", out);
}
// POST /api/save — persist config; blank passwords keep the stored value; never reboots
static void apiSave() {
  DynamicJsonDocument d(3072);
  if (deserializeJson(d, webServer.arg("plain"))) { webServer.send(400, "application/json", "{\"ok\":false}"); return; }
  if (d.containsKey("ssid")) strncpy(cfgSsid, d["ssid"] | "", sizeof(cfgSsid) - 1);
  const char *wp = d["wifiPw"] | ""; if (wp[0]) strncpy(cfgWpass, wp, sizeof(cfgWpass) - 1);  // blank = keep
  strncpy(cfgServer, d["server"] | "", sizeof(cfgServer) - 1);
  cfgPort = d["port"] | 1883;
  strncpy(cfgUser, d["user"] | "", sizeof(cfgUser) - 1);
  const char *mp = d["mqttPw"] | ""; if (mp[0]) strncpy(cfgPass, mp, sizeof(cfgPass) - 1);     // blank = keep
  strncpy(cfgTopic, d["topic"] | "r900_meter", sizeof(cfgTopic) - 1);
  sanitizeTopic(cfgTopic);
  if (cfgTopic[0] == '\0') strcpy(cfgTopic, "r900_meter");
  diagEnabled = d["diag"] | false;
  // watch-list / nicknames / preferred are owned by POST /api/meters now — apiSave never touches them.
  Preferences p; p.begin("r900", false);
  p.putString("ssid", cfgSsid); p.putString("wpass", cfgWpass);
  p.putString("server", cfgServer); p.putUShort("port", cfgPort);
  p.putString("user", cfgUser); p.putString("pass", cfgPass);
  p.putString("topic", cfgTopic); p.putBool("diag", diagEnabled);
  p.end();
  buildTopics();
  webServer.send(200, "application/json", "{\"ok\":true}");
}
// POST /api/meters {meters:[{id,watched,nick,preferred}]} — owns the watch-list, nicknames and preferred
// meter, independent of WiFi/MQTT config. The status page auto-saves here on any watch/nick/star change.
static void apiMeters() {
  DynamicJsonDocument d(4096);
  if (deserializeJson(d, webServer.arg("plain"))) { webServer.send(400, "application/json", "{\"ok\":false}"); return; }
  gWatchN = 0; gPreferred = 0;
  for (JsonObject m : d["meters"].as<JsonArray>()) {
    uint32_t id = m["id"] | 0u; if (!id) continue;    // 0u: ids use all 32 bits
    if (m["preferred"] | false) gPreferred = id;
    if (!(m["watched"] | false)) continue;            // only checked meters enter the list
    if (gWatchN >= MAX_WATCH) continue;
    gWatch[gWatchN].id = id;
    strncpy(gWatch[gWatchN].nick, m["nick"] | "", NICK_LEN); gWatch[gWatchN].nick[NICK_LEN] = 0;
    sanitizeNick(gWatch[gWatchN].nick);
    gWatchN++;
  }
  if (gPreferred && watchIdx(gPreferred) < 0 && gWatchN < MAX_WATCH) {   // preferred implies watched
    gWatch[gWatchN].id = gPreferred; gWatch[gWatchN].nick[0] = 0; gWatchN++;
  }
  gWatchAll = (gWatchN == 0 && gPreferred == 0);       // same convention: an empty list means watch all
  persistWatch();                                      // persists watchn/watch/pref/watchall to NVS
  if (mqtt.connected()) republishMeterSwitches();      // keep HA per-meter switches in sync
  webServer.send(200, "application/json", "{\"ok\":true}");
}
static void apiApply()   { webServer.send(200, "application/json", "{\"ok\":true}"); gApply = true; }
static void apiFactory() { webServer.send(200, "application/json", "{\"ok\":true}"); gFactory = true; }
// POST /api/testwifi {ssid, wifiPw} — try the creds live (blank pw = test the stored one), report
// connected/failed WITHOUT rebooting, then drop STA so the portal stays AP-only.
static void apiTestWifi() {
  DynamicJsonDocument d(512);
  if (deserializeJson(d, webServer.arg("plain"))) { webServer.send(400, "application/json", "{\"ok\":false}"); return; }
  const char *ssid = d["ssid"] | "";
  const char *pw   = d["wifiPw"] | "";
  if (!ssid[0]) { webServer.send(200, "application/json", "{\"connected\":false,\"error\":\"no ssid\"}"); return; }
  const char *pass = pw[0] ? pw : cfgWpass;              // blank = test the stored password
  WiFi.begin(ssid, pass);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 10000) delay(150);
  bool ok = (WiFi.status() == WL_CONNECTED);
  String ip = ok ? WiFi.localIP().toString() : String("");
  WiFi.disconnect(false, false);                        // drop STA, keep the AP + portal up
  DynamicJsonDocument r(256);
  r["connected"] = ok; r["ip"] = ip;
  String out; serializeJson(r, out);
  webServer.send(200, "application/json", out);
}
// Captive-portal landing: possibly a single small screen that steers the user to a FULL browser, because the
// OS captive-portal mini-window is fixed/cramped and a poor fit for the rich config page.
static const char INTRO_PAGE[] PROGMEM = R"INTRO(<!doctype html><html><head><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1"><title>R900 Reader Setup</title>
<style>body{margin:0;background:#0f141b;color:#e6e9ef;font-family:-apple-system,Segoe UI,Roboto,sans-serif;
display:flex;min-height:100vh;align-items:center;justify-content:center;text-align:center;padding:24px;box-sizing:border-box}
.c{max-width:380px}h1{font-size:1.4em;margin:0 0 4px}.s{color:#8b94a7;margin:0 0 20px;font-size:.95em}
.u{display:block;background:#10b981;color:#04241b;border-radius:12px;padding:16px;font-family:ui-monospace,Menlo,monospace;
font-size:1.2em;font-weight:700;margin:16px 0;cursor:pointer;user-select:all}
.n{color:#8b94a7;font-size:.86em;line-height:1.55}a.x{color:#7aa2f7;font-size:.85em}</style></head><body><div class=c>
<h1>R900 Reader — Setup</h1><p class=s>Connected to the setup network.</p>
<p>If this pop-up is too small for setup, open this address in your phone or computer's <b>web browser</b>:</p>
<div class=u id=addr onclick="cp()">http://192.168.4.1/setup</div>
<p class=n>Tap the address to copy it, then paste it into your browser's address bar.</p>
<p class=n><a class=x href="http://192.168.4.1/setup">…or continue in this window anyway</a></p>
<script>function cp(){var t='http://192.168.4.1/setup',ta=document.createElement('textarea');
ta.value=t;ta.style.position='fixed';ta.style.opacity=0;document.body.appendChild(ta);ta.focus();ta.select();
try{document.execCommand('copy')}catch(x){}document.body.removeChild(ta);
var e=document.getElementById('addr'),o=e.textContent;e.textContent='Copied ✓';setTimeout(function(){e.textContent=o},1200);}</script>
</div></body></html>)INTRO";

static void handleIntro() { webServer.send_P(200, "text/html", INTRO_PAGE); }
static void handleRoot()  { webServer.send_P(200, "text/html", PORTAL_PAGE); }

// Register every HTTP route on the shared webServer. Called by BOTH the AP setup portal (gApMode) and
// the always-on STA server, so the same SPA + API is reachable in either mode. On the LAN, "/" is the
// status SPA; in AP mode "/" is the captive intro that steers the phone to a full browser at /setup.
static void registerRoutes() {
  webServer.on("/",             HTTP_GET,  []() { gApMode ? handleIntro() : handleRoot(); });
  webServer.on("/setup",        HTTP_GET,  handleRoot);
  webServer.on("/api/state",    HTTP_GET,  apiState);
  webServer.on("/api/scan",     HTTP_GET,  apiScan);
  webServer.on("/api/save",     HTTP_POST, apiSave);
  webServer.on("/api/meters",   HTTP_POST, apiMeters);
  webServer.on("/api/apply",    HTTP_POST, apiApply);
  webServer.on("/api/factory",  HTTP_POST, apiFactory);
  webServer.on("/api/testwifi", HTTP_POST, apiTestWifi);
  webServer.onNotFound([]() {
    if (gApMode) {                                    // captive probes -> 302 to the portal (triggers the sign-in banner)
      webServer.sendHeader("Location", "http://192.168.4.1/", true);
      webServer.send(302, "text/plain", "");
    } else {
      handleRoot();                                   // LAN: unknown path -> serve the SPA (refresh-safe)
    }
  });
}

// radio helpers (defined later) used by the setup-mode discovery loop
static void retune(float f);
static void measureNoise();
static void hopToNextFreq();
static void saveGoodFreq(float f);
static int  captureOnce(R900 *r, int *rssiOut, uint32_t maxIdleMs);
static void loadDiscovered();
#define SETUP_HOP_MS 120000UL     // setup mode: hop to another window if no meter heard for 2 min

// Blocking config portal (AP-only). ALSO discovers meters while open: the SX1276 (SPI) decode loop
// runs concurrently with the WiFi AP + web server (independent radios), so the meter pick-list
// populates live and the search hops frequencies to keep looking. Reboots on apply/factory.
static void runPortal() {
  portalOnOLED();
  watchFreq = (goodFreq >= 911.0f && goodFreq <= 920.0f) ? goodFreq : 916.0f;   // known-good, else productive default
  retune(watchFreq);
  measureNoise();
  loadDiscovered();                                 // show meters heard on earlier runs immediately
  WiFi.mode(WIFI_AP_STA);                            // AP for the portal; STA up only for the network scan
  WiFi.softAP(CFG_AP_NAME, CFG_AP_PASS);
  WiFi.scanNetworks(true);
  dnsServer.setErrorReplyCode(DNSReplyCode::NoError);  // EDNS0 queries fail the lib's one-question check; NXDOMAIN there kills Samsung captive detection
  dnsServer.start(53, "*", WiFi.softAPIP());
  gApMode = true;                                     // "/" serves the captive intro; /api/state reports mode=ap
  registerRoutes();
  webServer.begin();
  Serial.printf("config portal up @ 192.168.4.1 (setup: http://192.168.4.1/setup) — discovering on %.3f MHz\n", watchFreq);
  uint32_t start = millis(), lastHeard = millis();
  for (;;) {
    dnsServer.processNextRequest();
    webServer.handleClient();
#ifdef SCREENSHOT
    maybeDumpScreen();
#endif
    R900 r; int rssi;
    if (WiFi.softAPgetStationNum() > 0) {            // phone on the AP: pause discovery so DNS/HTTP answer captive probes promptly
      lastHeard = millis();                          // and don't hop channels while paused
      delay(2);
    } else if (captureOnce(&r, &rssi, 250) == 1) {   // short idle keeps the web server responsive
      upsertMeter(r, rssi); saveGoodFreq(watchFreq); lastHeard = millis();
    }
    if (millis() - lastHeard > SETUP_HOP_MS) { hopToNextFreq(); lastHeard = millis(); }  // keep searching
    flushDiscovered(false);                        // persist portal-time discoveries (throttled)
    if (gFactory) factoryReset();                  // never returns
    if (gApply) { flushDiscovered(true); delay(300); ESP.restart(); }
#ifndef FORCE_SETUP
    if (millis() - start > 600000UL) ESP.restart();  // 10-min safety: resume metering if abandoned
#endif
  }
}

// Load saved config from NVS, then either run the setup portal (forced) or connect with stored creds
// and run locally. Re-open the portal anytime via double-tap RST.
static void runProvisioning(bool forcePortal) {
  loadConfig();
  // forced (double-tap RST) OR never configured -> AP setup portal (never returns; reboots on apply/factory)
  if (forcePortal || cfgSsid[0] == '\0') { runPortal(); return; }
  bool ok = connectWifi(9000);                 // standalone-first: stored creds, else run local
  Serial.printf("WiFi %s  watch=%d pref=%u  mqtt=%s:%u\n",
                ok ? WiFi.localIP().toString().c_str() : "(offline)",
                gWatchN, (unsigned)gPreferred, cfgServer, cfgPort);
  // always-on status/config server on the LAN (reachable once WiFi is up; harmless if still connecting)
  gApMode = false;
  registerRoutes();
  webServer.begin();
}

static int noiseVal = 184;
static int trigVal  = 170;
static SPISettings spiSet(8000000, MSBFIRST, SPI_MODE0); // SX1276 max ~10MHz

// RadioLib's SPIgetRegValue measured ~45us/sample (per-call txn + masking overhead) — far too slow
// for R900's 30us chip. Raw SPI with CS via direct GPIO register is ~10x faster. Caller wraps the
// tight loop in one SPI.beginTransaction/endTransaction.
#ifdef BOARD_HELTEC_V4
// SX1262 has no flat register map: instantaneous RSSI is the GetRssiInst command (0x15) — opcode +
// status + value = 3 bytes/sample (vs the SX1276's 2), and BUSY must be low before NSS drops.
// Same encoding as the SX127x: dBm = -val/2, lower raw value = stronger. Whether this polls fast
// AND linearly enough to resolve 30us chips is THE open question for this board (wiki: "Would
// Option B port to a SX1262?"). REG_ macros because ESP32-S3's GPIO struct layout differs.
static inline uint8_t fastRssi() {
  while (REG_READ(GPIO_IN_REG) & (1u << BUSY_PIN)) {}  // fast commands: sub-us typical
  uint8_t b[3] = { 0x15, 0x00, 0x00 };                 // GetRssiInst, status, RssiInst
  REG_WRITE(GPIO_OUT_W1TC_REG, 1u << CS_PIN);          // CS low
  SPI.transfer(b, 3);                                  // one block txn (3x fewer per-call overheads)
  REG_WRITE(GPIO_OUT_W1TS_REG, 1u << CS_PIN);          // CS high
  return b[2];
}
#else
static inline uint8_t fastRssi() {
  GPIO.out_w1tc = (1u << CS_PIN); // CS low
  SPI.transfer(RSSI_REG & 0x7f);  // read address (MSB=0)
  uint8_t v = SPI.transfer(0x00);
  GPIO.out_w1ts = (1u << CS_PIN); // CS high
  return v;
}
#endif
static inline int readRssi() { // single read with its own transaction (trigger/setup use)
  SPI.beginTransaction(spiSet);
  uint8_t v = fastRssi();
  SPI.endTransaction();
  return v;
}

// ---- self-calibration: pick the cleanest R900 window with NO external oracle ----
// R900 meters hop uniformly over ~50 channels (911-920 MHz), so any window in the comb catches the
// meter ~1/50 of its bursts; the only thing that ruins a channel is a continuous interferer. So we
// sweep the band and park on the lowest-DUTY window (fraction of a dwell sitting below the noise
// floor): a continuous carrier reads high duty, a clean channel reads ~0% (just noise + rare bursts).
#define SCAN_LO    911.0f
#define SCAN_HI    920.0f
#define SCAN_STEP  0.25f     // MHz ~ one RxBw window
#define SCAN_DWELL 400       // ms per channel
#define PREF_FREQ  916.0f    // when the band is uniformly clean, bias toward this (R900 hop-set sweet spot)

#ifdef BOARD_HELTEC_V4
static void retune(float f) { radio.standby(); radio.setFrequency(f); radio.startReceive(); delayMicroseconds(800); }
#else
static void retune(float f) { radio.standby(); radio.setFrequency(f); radio.setOOK(true); radio.receiveDirect(); delayMicroseconds(800); }
#endif

static void surveyChannels() {
  Serial.println("=== channel survey (no oracle): find cleanest R900 window ===");
  float best = watchFreq; int bestDuty = 100000, bestNoise = 0;
  float rf[N_WINDOWS]; int rd[N_WINDOWS]; nRank = 0;                   // (freq,duty) pairs to rank
  for (float f = SCAN_LO; f <= SCAN_HI + 0.001f && nRank < N_WINDOWS; f += SCAN_STEP) {
    retune(f);
    SPI.beginTransaction(spiSet);
    long acc = 0; for (int i = 0; i < 1000; i++) acc += fastRssi();   // noise floor on this channel
    int nf = acc / 1000, trig = nf - 30;
    uint32_t below = 0, tot = 0, t0 = millis();                        // duty over the dwell
    while (millis() - t0 < SCAN_DWELL) { if (fastRssi() < trig) below++; tot++; }
    SPI.endTransaction();
    int dutyPM = (int)(below * 1000ULL / tot);                         // per-mille active
    Serial.printf("  %.3f MHz  noise=%d(%.0fdBm)  duty=%d.%d%%  %s\n",
                  f, nf, -nf / 2.0, dutyPM / 10, dutyPM % 10, dutyPM > 200 ? "<-- carrier/interferer" : "");
    rf[nRank] = f; rd[nRank] = dutyPM; nRank++;
    // lowest duty wins; on a tie prefer the window nearest PREF_FREQ (the meter's productive region,
    // so a uniformly-clean band parks near 916 MHz rather than the arbitrary band edge)
    if (dutyPM < bestDuty - 5 ||
        (abs(dutyPM - bestDuty) <= 5 && fabsf(f - PREF_FREQ) < fabsf(best - PREF_FREQ))) {
      bestDuty = dutyPM; bestNoise = nf; best = f;
    }
  }
  // rank windows cleanest-first (insertion sort by duty; tie -> nearer PREF_FREQ) for survey-ordered hopping
  for (int i = 0; i < nRank; i++) {
    int m = i;
    for (int j = i + 1; j < nRank; j++)
      if (rd[j] < rd[m] || (rd[j] == rd[m] && fabsf(rf[j] - PREF_FREQ) < fabsf(rf[m] - PREF_FREQ))) m = j;
    float tf = rf[i]; rf[i] = rf[m]; rf[m] = tf; int td = rd[i]; rd[i] = rd[m]; rd[m] = td;
    chanRank[i] = rf[i];
  }
  watchFreq = best;
  Serial.printf("=> watching %.3f MHz (duty=%d.%d%%, cleanest window); ranked %d windows\n",
                watchFreq, bestDuty / 10, bestDuty % 10, nRank);
  retune(watchFreq);
}

// full radio (re)initialisation; false = radio/SPI unreachable (status codes must not be ignored:
// a failed init would otherwise survey and capture garbage)
#ifdef BOARD_HELTEC_V4
static bool initRadio(float f) {
  // SX1262: no OOK mode and no direct-RX — irrelevant, Option B never uses the packet demod.
  // Plain GFSK RX keeps the front end tuned + GetRssiInst live. RxBw widest (467kHz): RSSI must
  // track R900's 30us carrier-off gaps. TCXO on DIO3 @1.8V, DIO2 drives the FEM TX/RX switch
  // (both values from the Meshtastic heltec_v4 variant).
  int st = radio.beginFSK(f, 4.8, 5.0, 467.0, 10, 16, 1.8); // freq,br,freqDev,rxBw,pwr,preamble,tcxo
  if (st != RADIOLIB_ERR_NONE) { Serial.printf("RADIO: beginFSK failed (%d)\n", st); return false; }
  radio.setDio2AsRfSwitch(true);
  radio.setRxBoostedGainMode(true);   // sensitivity over current draw (~2mA) — we're chasing -80dBm bursts
  st = radio.startReceive();
  if (st != RADIOLIB_ERR_NONE) { Serial.printf("RADIO: startReceive failed (%d)\n", st); return false; }
  return true;
}
#else
static bool initRadio(float f) {
  // RxBw WIDE (250kHz max): RSSI must track R900's 30us carrier-off gaps (narrower is too slow).
  int st = radio.beginFSK(f, 4.8, 5.0, 250.0, 10, 16); // freq,br,freqDev,rxBw,pwr,preamble
  if (st != RADIOLIB_ERR_NONE) { Serial.printf("RADIO: beginFSK failed (%d)\n", st); return false; }
  radio.setOOK(true);
  radio.setRSSIConfig(RADIOLIB_SX127X_RSSI_SMOOTHING_SAMPLES_2); // fastest tracking
  st = radio.receiveDirect();
  if (st != RADIOLIB_ERR_NONE) { Serial.printf("RADIO: receiveDirect failed (%d)\n", st); return false; }
  return true;
}
#endif

// measure the noise floor on the current channel and set the burst trigger threshold.
// A live front end always shows thermal-noise variance; a flatlined RSSI means the radio/SPI is dead
// (constant 0x00 would perma-trigger every channel, constant 0xFF would idle forever) -> re-init.
static uint32_t lastNoiseMs = 0;       // when the floor was last measured (refreshed during idle)
static void measureNoise() {
  for (int attempt = 0; ; attempt++) {
    SPI.beginTransaction(spiSet);
    long acc = 0; int mn = 255, mx = 0;
    for (int i = 0; i < 4000; i++) { int v = fastRssi(); acc += v; if (v < mn) mn = v; if (v > mx) mx = v; }
    SPI.endTransaction();
    noiseVal = acc / 4000;
    lastNoiseMs = millis();
    if (mx > mn) { gRadioFault = false; break; }
    Serial.printf("RADIO FAULT: RSSI flatlined at %d — reinitialising radio (attempt %d)\n", noiseVal, attempt + 1);
    if (attempt >= 3) { gRadioFault = true; break; }   // give up for now; the idle re-measure keeps retrying
    if (initRadio(watchFreq)) retune(watchFreq);
    delay(200);
  }
  trigVal  = noiseVal - 30;            // ~15 dB above floor (lower val = stronger) — strong bursts only
  // NOTE: a flatlined-at-0 radio leaves trigVal negative, flatlined-at-255 leaves it below 255 —
  // either way v < trigVal never fires, so a faulted radio idles safely instead of spinning.
  Serial.printf("noise_val=%d (%.1f dBm)  trigVal=%d (%.1f dBm)  on %.3f MHz%s\n",
                noiseVal, -noiseVal / 2.0, trigVal, -trigVal / 2.0, watchFreq,
                gRadioFault ? "  ** RADIO FAULT **" : "");
}

// Persist the survey ranking so a reboot (watchdog, power blip) resumes listening in seconds instead
// of re-running the ~20s band survey. The ranking is only a hint ordering — every hop live-checks
// duty before parking — so a stale ranking self-corrects; a full re-survey still runs whenever all
// ranked windows look dirty (see hopToNextFreq).
static void saveSurvey() {
  Preferences p; p.begin("r900", false);
  if (nRank) p.putBytes("rank", chanRank, nRank * sizeof(float)); else p.remove("rank");
  p.end();
}
static bool loadSurvey() {
  Preferences p; p.begin("r900", true);
  size_t sz = p.getBytesLength("rank");
  bool ok = sz && sz <= sizeof(chanRank) && (sz % sizeof(float)) == 0;
  if (ok) { p.getBytes("rank", chanRank, sz); nRank = sz / sizeof(float); }
  p.end();
  return ok;
}

// remember the frequency that just decoded a meter (persist to NVS for the next boot)
static void saveGoodFreq(float f) {
  if (f == goodFreq) return;
  goodFreq = f;
  Preferences p; p.begin("r900", false); p.putFloat("goodfreq", f); p.end();
  Serial.printf("saved last-known-good frequency %.3f MHz\n", f);
}

// quick live duty check on a candidate window (per-mille active over 200ms)
static int liveDuty(float f) {
  retune(f);
  SPI.beginTransaction(spiSet);
  long acc = 0; for (int i = 0; i < 1000; i++) acc += fastRssi();
  int nf = acc / 1000, trig = nf - 30;
  uint32_t below = 0, tot = 0, t0 = millis();
  while (millis() - t0 < 200) { if (fastRssi() < trig) below++; tot++; }
  SPI.endTransaction();
  return (int)(below * 1000ULL / tot);
}

// hop to the next window in survey-productivity order (cleanest first), skipping the current channel,
// recently-bailed interferers, and windows that fail a live duty check. Falls back to linear stepping
// if the survey ranking is unavailable. Chosen over linear stepping so discovery jumps to the productive
// region instead of crawling into the band's interferer zone.
static int gRankCursor = 0;   // persistent position in the ranked walk: successive hops PROGRESS
                              // through the whole ranking instead of restarting at the top. Restarting
                              // + short visit/bail memories confined the reader to the ~6 best-ranked
                              // windows forever — fatal when an interferer sits exactly there (the
                              // ranking's 916-proximity tie-break parks all of them in one zone).
static void hopToNextFreq() {
  int skipped = 0; float pick = -1;
  markVisited(watchFreq);                                 // don't snap straight back to the window we're leaving
  if (nRank > 0) {
    // walk ranked windows from the cursor onward; skip current, interferers, and just-tried windows
    for (int step = 1; step <= nRank; step++) {
      int i = (gRankCursor + step) % nRank;
      float f = chanRank[i];
      if (fabsf(f - watchFreq) < 0.01f) continue;
      if (isBailed(f)) { skipped++; continue; }
      if (isRecent(f)) continue;                          // tried lately — give the next window a turn
      if (liveDuty(f) <= 200) { pick = f; gRankCursor = i; break; }  // clean enough (<=20% duty) — park here
      skipped++;
    }
    if (pick < 0)                                         // all top windows tried/bailed: best clean non-bailer
      for (int i = 0; i < nRank; i++) {
        float f = chanRank[i];
        if (fabsf(f - watchFreq) < 0.01f || isBailed(f)) continue;
        if (liveDuty(f) <= 200) { pick = f; break; }
      }
    if (pick < 0) {                                       // everything dirty: the ranking is stale — redo it
      Serial.println("all ranked windows dirty — re-running band survey");
      surveyChannels(); saveSurvey();
      pick = watchFreq;
    }
  } else {                                                // no survey ranking: legacy linear step
    const int windows = (int)((SCAN_HI - SCAN_LO) / SCAN_STEP) + 1;
    float f = watchFreq;
    for (int tries = 0; tries < windows; tries++) {
      f += SCAN_STEP; if (f > SCAN_HI + 0.001f) f = SCAN_LO;
      if (liveDuty(f) <= 200) break;
    }
    pick = f;
  }
  watchFreq = pick;
  retune(watchFreq);
  measureNoise();
  lastDecodeRef = millis();
  resetChanStats();
  Serial.printf("=> hopped to %.3f MHz (ranked; skipped %d interferer/dirty)\n", watchFreq, skipped);
}

// Battery voltage via GPIO35 (VBAT/2 through 100K+100K divider). Average 16 samples for noise.
// Power source heuristic: TP4054 holds VBAT at ~4.2V while charging from USB; below 4100mV = battery only.
static void publishBatt() {
  if (!mqtt.connected()) return;
  uint32_t sum = 0;
#ifdef BOARD_HELTEC_V4
  pinMode(BATT_ADC_CTRL, OUTPUT); digitalWrite(BATT_ADC_CTRL, HIGH); delay(5);  // enable the divider
  for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(BATT_PIN);
  digitalWrite(BATT_ADC_CTRL, LOW);
  uint32_t vbat_mv = (uint32_t)(sum / 16 * 5.12f);   // ~1/4.9 divider + cal (Meshtastic heltec_v4 value)
#else
  for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(BATT_PIN);
  uint32_t half_mv = sum / 16;
  uint32_t vbat_mv = half_mv * 2;
#endif
  int pct = constrain((int)((vbat_mv - 3300) * 100 / (4200 - 3300)), 0, 100);
  const char *src = (vbat_mv > 4100) ? "usb" : "batt";
  char p[64];
  snprintf(p, sizeof(p), "{\"pct\":%d,\"mv\":%lu,\"src\":\"%s\"}", pct, (unsigned long)vbat_mv, src);
  mqtt.publish(battTopic, p, true);
}

// publish the diagnostic JSON (watched freq, last-known-good, seconds since last decode)
static void publishDiag() {
  if (!diagEnabled || !mqtt.connected()) return;
  char p[160];
  snprintf(p, sizeof(p), "{\"freq\":%.3f,\"good\":%.3f,\"since_s\":%lu,\"fault\":%d}",
           watchFreq, goodFreq, (unsigned long)((millis() - lastDecodeRef) / 1000), gRadioFault ? 1 : 0);
  mqtt.publish(diagTopic, p, true);
}

void setup() {
  Serial.begin(115200);
  delay(800);
  Serial.println();
  Serial.println("=== R900 reader (" BOARD_NAME " RSSI-envelope capture) ===");
  gfInit();                          // GF(32) tables for the RS integrity check (before any decode)
  pinMode(LEAK_LED_PIN, OUTPUT); digitalWrite(LEAK_LED_PIN, LOW);   // leak LED off until we have a reading

#ifdef BOARD_HELTEC_V4
  // Power rails before any peripheral talk: Vext (active LOW) feeds the OLED; the RF front-end
  // module needs its LDO + chip-enable or the SX1262 hears nothing through the antenna path.
  pinMode(36, OUTPUT); digitalWrite(36, LOW);   // Vext ON -> OLED powered
  pinMode(7,  OUTPUT); digitalWrite(7,  HIGH);  // Vfem LDO: power the FEM (GC1109 / KCT8103L)
  pinMode(2,  OUTPUT); digitalWrite(2,  HIGH);  // FEM CSD chip-enable
  pinMode(46, OUTPUT); digitalWrite(46, LOW);   // V4.2 GC1109 CPS: PA bypass (we never transmit)
  pinMode(5,  OUTPUT); digitalWrite(5,  LOW);   // V4.3 KCT8103L CTX: RX LNA path
  delay(50);
#endif

  // OLED is OPTIONAL — probe at 0x3C first with a short timeout so a missing/mis-wired panel
  // can't stall the I2C bus and watchdog-reset the boot (root cause of the earlier boot loop).
#ifdef BOARD_HELTEC_V4
  Wire.begin(17, 18);
#else
  Wire.begin(21, 22);
#endif
  Wire.setClock(400000);
  Wire.setTimeOut(50);
  Wire.beginTransmission(0x3C);
  oledPresent = (Wire.endTransmission() == 0);
  Serial.printf("OLED %s\n", oledPresent ? "found @0x3C" : "absent — running headless");
  if (oledPresent) {
    u8g2.begin();
    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_6x12_tf);
    u8g2.drawStr(0, 26, "R900 reader");
    u8g2.drawStr(0, 42, "scanning band...");
    u8g2.sendBuffer();
  }

  // Radio up early so BOTH normal metering AND the setup portal can decode/discover meters.
  SPI.begin(SPI_PINS);
  while (!initRadio(916.300f)) {       // surface a dead radio at boot instead of capturing garbage
    if (oledPresent) {
      u8g2.clearBuffer(); u8g2.setFont(u8g2_font_6x12_tf);
      u8g2.drawStr(0, 26, "Radio init FAILED");
      u8g2.drawStr(0, 42, "check radio - retrying");
      u8g2.sendBuffer();
    }
    delay(5000);
  }
  Serial.println(BOARD_NAME " up (RSSI capture ready)");
  { Preferences p; p.begin("r900", true); goodFreq = p.getFloat("goodfreq", 0.0f); p.end(); }

  // Double-tap-RST detector (flag in NVS so it survives the EN-pin reset). A 2nd reset within
  // DRD_WINDOW_MS leaves the flag armed -> this boot forces the WiFi/MQTT setup portal.
  Preferences drd;
  drd.begin("drd", false);
  bool forcePortal = drd.getBool("armed", false);
#ifdef FORCE_SETUP
  forcePortal = true;   // dev aid: force the setup portal every boot (for autonomous browser testing)
#endif
  if (forcePortal) {
    drd.putBool("armed", false);               // consume the trigger
    drd.end();
    Serial.println("setup mode -> config portal (with live meter discovery)");
    runProvisioning(true);                      // -> runPortal(); never returns (reboots on apply/factory)
  } else {
    drd.putBool("armed", true);                // arm; commits to flash immediately
    drd.end();
    if (oledPresent) {
      u8g2.clearBuffer();
      u8g2.setFont(u8g2_font_6x12_tf);
      u8g2.drawStr(0, 11, PRODUCT_NAME);
      u8g2.drawHLine(0, 14, 128);
      u8g2.drawStr(0, 34, "Press RST again now");
      u8g2.drawStr(0, 50, "to enter setup");
      u8g2.sendBuffer();
    }
    uint32_t w = millis();                      // hold the arm window so a 2nd tap can be caught
    while (millis() - w < DRD_WINDOW_MS) delay(10);
    drd.begin("drd", false);
    drd.putBool("armed", false);                // disarm: window passed, a later lone reset won't trigger
    drd.end();
    if (oledPresent) {                          // restore the boot screen for the upcoming survey
      u8g2.clearBuffer();
      u8g2.setFont(u8g2_font_6x12_tf);
      u8g2.drawStr(0, 26, PRODUCT_NAME);
      u8g2.drawStr(0, 42, "scanning band...");
      u8g2.sendBuffer();
    }
  }

  // (radio already initialised above, before the portal branch)
  if (loadSurvey()) {                  // reuse the persisted ranking: boot-to-listening in ~2s
    watchFreq = chanRank[0];
    retune(watchFreq);
    Serial.printf("=> loaded %d ranked windows from NVS — skipping boot survey; parking on %.3f MHz\n",
                  nRank, watchFreq);
  } else {
    surveyChannels(); // self-calibrate: pick the cleanest window in the R900 band (portable to any site)
    saveSurvey();
  }

  // prefer the last frequency that actually decoded a meter, if we have one (faster reacquisition)
  if (goodFreq >= SCAN_LO && goodFreq <= SCAN_HI) {
    watchFreq = goodFreq;
    retune(watchFreq);
    Serial.printf("=> parking on last-known-good %.3f MHz\n", watchFreq);
  }

#ifdef FIXED_FREQ
  // Bench test (oracle correlation): pin ONE channel, never hop/bail — so every V4 burst is on the
  // same channel as a co-parked RTL-SDR, making time-coincidence mean same-signal.
  watchFreq = FIXED_FREQ;
  retune(watchFreq);
  Serial.printf("=> FIXED_FREQ test: pinned to %.3f MHz (hop/bail disabled)\n", watchFreq);
#endif

  measureNoise();                  // noise floor + trigger threshold on the chosen channel
  lastDecodeRef = millis();        // start the decode-timeout clock
  resetChanStats();                // start per-channel interferer-bail stats

  // WiFi + MQTT last (keeps survey/noise timing clean). Captive-portal provisioning: connects with
  // saved/seed creds, or opens the "R900-Reader-Setup" AP (double-tap RST to force it).
  runProvisioning(forcePortal);
  mqtt.setServer(cfgServer, cfgPort);
  mqtt.setCallback(onMqtt);   // HA writable controls (switches/buttons) — see onMqtt / publishControlsDiscovery
  mqtt.setBufferSize(640);
  mqtt.setKeepAlive(300);   // > the longest blocking stretch (band survey ~20s, hop probing ~8s, capture ~3s) so LWT won't false-fire
  mqttEnsure();             // connect now -> publishes birth "online" + reader-online discovery at boot

  // Watchdog LAST (the portal branch above never reaches here, so setup mode stays exempt): a wedge
  // anywhere in the capture/MQTT loop reboots after 120s instead of hanging until a power-cycle.
  esp_task_wdt_init(120, true);
  esp_task_wdt_add(NULL);

  drawDisplay();            // status bar + "waiting for meter"
  Serial.println("waiting for bursts (RSSI val drops below trigVal)...");
}

#define PRE 700   // samples kept BEFORE the trigger (~2.7ms) so the preamble onset is captured

#define MQTT_DEAD_MS (15UL * 60000UL)  // MQTT down this long -> reboot. The loop WDT can't see this case:
static uint32_t lastMqttUp = 0;        // the loop keeps running while WiFi auto-reconnect silently never succeeds.
static void serviceMqtt() {
  mqttEnsure();                        // connect/maintain (publishes birth + reader discovery on connect)
  // ponytail: blunt reboot instead of a WiFi.reconnect() ladder; costs one band survey (~20s) per recovery.
  if (mqtt.connected()) lastMqttUp = millis();
  else if (cfgServer[0] && millis() - lastMqttUp > MQTT_DEAD_MS) {
    Serial.printf("MQTT down %lus (wifi=%d) -> reboot\n", (millis() - lastMqttUp) / 1000, WiFi.status());
    delay(150); ESP.restart();
  }
  if (mqtt.connected()) {
    mqtt.loop();                       // services keepalive PINGs
    if (millis() - lastBeat > 300000) { mqtt.publish(availTopic, "online", true); lastBeat = millis(); }   // 5-min heartbeat
    if (diagEnabled && millis() - lastDiag > 30000) { publishDiag(); lastDiag = millis(); }                // 30s diagnostics
    if (millis() - lastBatt > BATT_MS) { publishBatt(); lastBatt = millis(); }                            // 5-min battery
  }
  // deferred HA button actions (set in onMqtt; run here, off the MQTT callback stack)
  if (gRebootReq) { Serial.println("MQTT: reboot"); delay(150); ESP.restart(); }
  if (gSetupReq)  { Serial.println("MQTT: enter setup portal");
    Preferences d; d.begin("drd", false); d.putBool("armed", true); d.end(); delay(150); ESP.restart(); }  // arm the double-reset flag, then reboot into the portal
  if (gRescanReq) { gRescanReq = false; Serial.println("MQTT: rescan channels");
    esp_task_wdt_reset(); surveyChannels(); measureNoise(); resetChanStats(); }
}

// Capture one burst on the current channel and try to decode it. Pure capture + DSP + decode; the
// caller decides what to do with the result (publish / hop / tally). Returns:
//   -1 = idle (no trigger within maxIdleMs)   0 = burst seen, no valid decode   1 = decoded (fills *r)
static int captureOnce(R900 *r, int *rssiOut, uint32_t maxIdleMs) {
  // Continuous ring-buffer fill with uniform per-sample work, so the pre-trigger preamble is
  // captured at the same dt as the rest. Trigger = 5 consecutive strong samples.
  uint32_t n = 0; long trigN = -1; int consec = 0; uint32_t tTrig = 0, tEnd = 0;
  uint32_t waitStart = millis();
  SPI.beginTransaction(spiSet);
  for (;;) {
    uint8_t v = fastRssi();
    cap[n % CAP_N] = v;
    if (trigN < 0) {
      if (v < trigVal) { if (++consec >= 5) { trigN = n; tTrig = micros(); } }
      else consec = 0;
      if ((n & 0x7FFF) == 0 && millis() - waitStart > maxIdleMs) { SPI.endTransaction(); return -1; }  // ~130ms check granularity (keeps the setup portal responsive at short maxIdle)
    } else if ((long)n - trigN >= CAP_N - PRE) { tEnd = micros(); break; }
    n++;
  }
  SPI.endTransaction();

  float dt = (float)(tEnd - tTrig) / (n - trigN);     // uniform post-trigger sample period
  long start = trigN - PRE;                            // first sample (chronological) to keep

  // Linearise the ring into chronological order, then median-3 (kills single-sample glitches).
  int mn = 255, above = 0;
  for (long k = 0; k < CAP_N; k++) {
    uint8_t x = cap[(start + k) % CAP_N];
    lin[k] = x;
    if (x < mn) mn = x; if (x < trigVal) above++;
  }
  *rssiOut = mn;
  bool r900like = (above >= 700 && above <= 9000);     // bursty packet, not a continuous carrier
  Serial.printf("BURST dt=%.3fus/sample N=%d min=%d(%.1fdBm) samples_in_burst=%d %s\n",
                dt, CAP_N, mn, -mn / 2.0, above, r900like ? "R900LIKE" : "skip-continuous");
  if (!r900like) return 2;   // 2 = continuous-carrier (interferer signature); distinct from 0 (R900LIKE, failed)

#ifdef DUMP_RAW
  for (long k = 0; k < CAP_N; k++) sprintf(hexbuf + k * 2, "%02x", lin[k]);
  Serial.print("CAP:"); Serial.println(hexbuf);
#endif

  // median-3 in place (keep the original previous sample so neighbours aren't corrupted)
  uint8_t prevOrig = lin[0];
  for (int i = 1; i < CAP_N - 1; i++) {
    uint8_t a = prevOrig, bb = lin[i], c = lin[i + 1];
    prevOrig = lin[i];
    lin[i] = a + bb + c - max(a, max(bb, c)) - min(a, min(bb, c));
  }

  // Burst-local on/off levels: RSSI slow-decay leaves the in-burst "off" level far below the
  // global noise floor, so threshold within the burst's own band (not the global floor).
  int hist[256]; memset(hist, 0, sizeof(hist));
  for (long k = 0; k < CAP_N; k++) hist[lin[k]]++;
  int acc = 0, noise = mn; for (int v = 0; v < 256; v++) { acc += hist[v]; if (acc >= (int)(CAP_N * 0.90)) { noise = v; break; } }
  int globMid = (mn + noise) / 2;
  long lo = -1, hi = -1;
  for (long k = 0; k < CAP_N; k++) if (lin[k] < globMid) { if (lo < 0) lo = k; hi = k; }
  if (lo < 0) return 0;
  int rmn = 255, rhist[256]; memset(rhist, 0, sizeof(rhist));
  for (long k = lo; k <= hi; k++) { if (lin[k] < rmn) rmn = lin[k]; rhist[lin[k]]++; }
  int racc = 0, roff = noise, rcount = hi - lo + 1;
  for (int v = 0; v < 256; v++) { racc += rhist[v]; if (racc >= (int)(rcount * 0.75)) { roff = v; break; } }

  // Sweep threshold / clock / phase; first valid R900 frame wins. Consecutive bursts from the same
  // meter on the same channel decode with near-identical (frac, mul), so the last winning combo is
  // tried first — the common case collapses to one phase scan instead of the full 7x5 grid.
  float spb0 = BIT_US / dt;
  static const float fracs[] = {0.30f, 0.40f, 0.45f, 0.50f, 0.55f, 0.60f, 0.70f};
  static const float muls[]  = {0.98f, 0.99f, 1.0f, 1.01f, 1.02f};
  static int winFi = -1, winMi = -1;   // last winning combo (phase is per-burst; not cacheable)
  gRsRejects = 0; gRsUnknownId = 0;    // per-burst: near-miss recoveries RS turned away / distrusted
  uint32_t t0 = millis();
  auto tryCombo = [&](int fi, int mi) -> bool {
    int thresh = rmn + (int)(fracs[fi] * (roff - rmn));
    float spb = spb0 * muls[mi];
    for (float ph = 0; ph <= 2 * spb; ph += 0.5f) {
      recover(thresh, spb, ph);
      if (gnbits < 240) continue;
      if (r900_decode(r)) {
        Serial.printf("*** R900 DECODE  id=%u consumption=%u backflow=%d leak=%d leaknow=%d "
                      "(frac=%.2f spb=%.2f phase=%.1f fixed=%d) %ums ***\n",
                      r->id, r->consumption, r->backflow, r->leak, r->leaknow,
                      fracs[fi], spb, ph, gLastFixed, (unsigned)(millis() - t0));
        winFi = fi; winMi = mi;
        return true;
      }
    }
    return false;
  };
  if (winFi >= 0 && tryCombo(winFi, winMi)) return 1;
  for (int fi = 0; fi < 7; fi++)
    for (int mi = 0; mi < 5; mi++) {
      if (fi == winFi && mi == winMi) continue;   // already tried above
      if (tryCombo(fi, mi)) return 1;
    }
  Serial.printf("no decode (%ums sweep, %u uncorrectable, %u corrected-but-unknown-id)\n",
                (unsigned)(millis() - t0), (unsigned)gRsRejects, (unsigned)gRsUnknownId);
  return 0;
}

#ifdef FREQ_COVERAGE_TEST
// ===== one-off coverage test: park each band window for COV_DWELL_MS, log every decode to serial =====
// Build: pio run -e coverage -t upload. Capture serial to a file; analyse the COV-* lines in post.
#define COV_DWELL_MS 900000UL     // 15 min per window (~1.5 R900 hop cycles) -> full 911-920 sweep in ~9h

void loop() {
  static bool announced = false;
  if (!announced) {
    Serial.printf("=== COVERAGE TEST: %.0f-%.0f MHz step %.2f, %.1f min/window, sweeps repeat ===\n",
                  SCAN_LO, SCAN_HI, SCAN_STEP, COV_DWELL_MS / 60000.0);
    announced = true;
  }
  for (float f = SCAN_LO; f <= SCAN_HI + 0.001f; f += SCAN_STEP) {
    watchFreq = f;
    retune(f);
    measureNoise();
    Serial.printf("COV-WIN-START f=%.3f noise=%d t=%lu\n", f, noiseVal, (unsigned long)millis());
    int decodes = 0, bursts = 0;
    uint32_t winStart = millis();
    while (millis() - winStart < COV_DWELL_MS) {
      esp_task_wdt_reset();                   // each window dwells >> the WDT timeout
      serviceMqtt();
      flushDiscovered(false);
      R900 r; int rssi;
      int res = captureOnce(&r, &rssi, 5000);
      if (res >= 0) bursts++;                 // a burst triggered (decoded or not)
      if (res == 1) {
        decodes++;
        Serial.printf("COV-DEC f=%.3f id=%u cons=%u rssi=%d leak=%d leaknow=%d t=%lu\n",
                      f, r.id, r.consumption, rssi, r.leak, r.leaknow, (unsigned long)millis());
        publishReading(r, rssi);              // keep HA fed so the meter doesn't look offline mid-test
      }
    }
    Serial.printf("COV-WIN-DONE f=%.3f decodes=%d bursts=%d noise=%d t=%lu\n",
                  f, decodes, bursts, noiseVal, (unsigned long)millis());
  }
  Serial.printf("COV-SWEEP-DONE t=%lu — starting next pass\n", (unsigned long)millis());
}

#else
void loop() {
  esp_task_wdt_reset();
  serviceMqtt();
  webServer.handleClient();                   // always-on status/config server (LAN)
  if (gApply)   { flushDiscovered(true); delay(300); ESP.restart(); }   // config saved + Apply -> reboot to rejoin
  if (gFactory) factoryReset();               // never returns
  flushDiscovered(false);
#ifdef SCREENSHOT
  maybeDumpScreen();
#endif
  R900 r; int rssi;
  int res = captureOnce(&r, &rssi, 400);      // short idle keeps the web server responsive between bursts
  if (res == 0 || res == 2) chanNoDecode++;   // any non-decoding burst (R900LIKE-failed or continuous)
  if (res == 2) chanContinuous++;             // continuous-carrier specifically
  // interferer bail: if this channel keeps producing bursts that never decode, it's an interferer (not
  // a meter mid-revisit-gap) — hop early and remember it, instead of dwelling the full hop timeout.
#ifndef FIXED_FREQ
#ifdef BOARD_HELTEC_V4
  // Fast-escape a continuous-carrier interferer even on the marginal SX1262: its signature is many
  // skip-continuous detections with almost no R900LIKE bursts, which is unambiguous within ~45s and
  // must NOT wait the long BURST_BAIL_MS (that slack exists only for real-but-marginal channels).
  if (chanDecodes == 0 && chanContinuous >= 40 && (chanNoDecode - chanContinuous) <= 3 &&
      millis() - chanArriveMs >= 45000UL) {
    Serial.printf("interferer(carrier): %d continuous / %d bursts in %lus on %.3f MHz — bailing\n",
                  chanContinuous, chanNoDecode, (unsigned long)((millis() - chanArriveMs) / 1000), watchFreq);
    markBailed(watchFreq); hopToNextFreq();
    tickRotation(); updateLeakLed(); drawDisplay();
    return;
  }
#endif
  if (chanDecodes == 0 && chanNoDecode >= BURST_BAIL_MIN && millis() - chanArriveMs >= BURST_BAIL_MS) {
    Serial.printf("interferer: %d bursts, 0 decodes in %lus on %.3f MHz — bailing\n",
                  chanNoDecode, (unsigned long)((millis() - chanArriveMs) / 1000), watchFreq);
    markBailed(watchFreq); hopToNextFreq();
    tickRotation(); updateLeakLed(); drawDisplay();
    return;
  }
#endif
  if (res < 0) {                              // idle: refresh display, check the hop timer
    // periodic floor refresh (16ms): a parked productive channel never hops, so trigVal would
    // otherwise track drift forever; this also keeps retrying a faulted radio.
    if (millis() - lastNoiseMs > 300000UL) measureNoise();
    tickRotation(); updateLeakLed();
    static uint32_t lastDraw = 0;
    if (millis() - lastDraw >= 10000) { drawDisplay(); lastDraw = millis(); }
    // watch-all: measure time PARKED (chanArriveMs) so continuous decodes don't pin us to one window;
    // watching a specific meter: measure time since its last decode (lastDecodeRef) to park & hold.
#ifndef FIXED_FREQ
    uint32_t held = millis() - (watchAll() ? chanArriveMs : lastDecodeRef);
    if (held > hopTimeout()) {
      Serial.printf("%s %lu min on %.3f — hopping to sweep for more meters\n",
                    watchAll() ? "discovery:" : "no decode for", hopTimeout() / 60000, watchFreq);
      hopToNextFreq();
    }
#endif
    return;
  }
  if (res == 1) {
    chanDecodes++;                            // this channel is productive — never interferer-bail it
    lastAnyMs = millis();                     // any decode -> RX-active indicator
    warnIfDecreasing(r);                      // RS-valid frames publish immediately; decreases just log
    upsertMeter(r, rssi);                     // discovery: record EVERY meter (before the watch filter)
    publishReading(r, rssi);                  // reports watched meters only (all if the watch-list is empty)
    // The hop / good-freq clock tracks the PREFERRED meter (or any decode if none is set): if the
    // preferred meter isn't heard on this channel, we time out and hop even while others still decode.
    if (gPreferred == 0 || r.id == gPreferred) { lastDecodeRef = millis(); saveGoodFreq(watchFreq); }
    tickRotation(); updateLeakLed(); drawDisplay();
  } else {
    delay(800);                               // burst seen but no decode -> brief backoff
  }
}
#endif
