// cheap-mac-monitor receiver firmware for the ESP32-2432S028 (CYD).
//
// Receives the v1 metrics POST (see docs/protocol.md), keeps the latest
// sample and a 300-slot history in MetricsStore, and shows a minimal
// receiver-state screen built with LVGL 9.6 and lvgl_theme_shadcn.
//
// HTTP API, port 80, JSON replies unless noted:
//   POST /metrics       raw JSON body, at most 1024 bytes
//   GET  /              receiver status as plain-text key=value lines
//   GET  /debug         receiver state and the last accepted payload, JSON
//   GET  /stats         timings and LVGL counters, plain text
//   GET  /screen.bmp    the screen read back from the display, 24-bit BMP
//   GET  /api/settings  {"theme":"dark"|"light"}
//   POST /api/settings  theme=dark|light (form or query)
//
// Wi-Fi credentials are read from the first of:
//   1. preferences namespace "cmm", keys wifi_ssid and wifi_pass (saved by Improv)
//   2. preferences namespace "crd", keys wifi_ssid and wifi_pass (older firmware)
//   3. WIFI_SSID and WIFI_PASSWORD from an optional secrets.h next to this file
//   4. none: the screen and HTTP server still run, and Improv over serial can
//      provide a network.
// The board answers as crd.local. A saved network is never printed on Serial.

#include <WiFi.h>
#include <ESPmDNS.h>
#include <WebServer.h>
#include <Preferences.h>
#include <SPI.h>
#include <lvgl.h>
#include <lv_theme_shadcn.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>
#if __has_include("secrets.h")
#include "secrets.h"
#endif
#include "improv_serial.h"
#include "metrics.h"

#define HOSTNAME "crd"
#define FIRMWARE_NAME "cheap-mac-monitor"
#define FIRMWARE_VERSION "0.1.0"

#define SETTINGS_NS "cmm"
#define LEGACY_NS "crd"
#define KEY_WIFI_SSID "wifi_ssid"
#define KEY_WIFI_PASS "wifi_pass"
#define KEY_THEME "theme"

#define SCREEN_W 320
#define SCREEN_H 240
#define HEADER_H 32
#define DRAW_LINES 24
#define UI_REFRESH_MS 250
#define WIFI_RETRY_MS 20000
#define BOOT_JOIN_MS 12000
#define IMPROV_JOIN_MS 20000

// RGB LED, active low (off = HIGH).
#define LED_RED 4
#define LED_GREEN 16
#define LED_BLUE 17

// Touch controller, on its own SPI bus.
#define TOUCH_IRQ 36
#define TOUCH_MOSI 32
#define TOUCH_MISO 39
#define TOUCH_CLK 25
#define TOUCH_CS 33
// Raw touch range measured on this board, rotation 1.
#define TOUCH_X_MIN 275
#define TOUCH_X_MAX 3630
#define TOUCH_Y_MIN 380
#define TOUCH_Y_MAX 3730
// The first readings of a press drift while the finger lands.
#define TOUCH_SETTLE_MS 30
// A press has ended once no touch was seen for this long.
#define TOUCH_RELEASE_MS 60

// LVGL partial render mode: 24 lines of RGB565, 4-byte aligned (uint32_t).
static uint32_t draw_buf[SCREEN_W * DRAW_LINES / 2];

static TFT_eSPI tft = TFT_eSPI();
static SPIClass touchSPI = SPIClass(VSPI);
static XPT2046_Touchscreen touch(TOUCH_CS, TOUCH_IRQ);
static WebServer server(80);
static lv_display_t *disp;
static cmm::MetricsStore store;

// ---------------------------------------------------------------- instrumentation
static uint32_t flushCount = 0;
static uint64_t flushTotalUs = 0;
static uint32_t flushMaxUs = 0;
static uint32_t lastRealFlushCount = 0;
static uint32_t lastFrameUs = 0;
static uint32_t frameCount = 0;
static uint32_t framePeriodUs = 0;
static uint32_t framePeriodMaxUs = 0;
static uint64_t handlerTotalUs = 0;
static uint32_t handlerMaxUs = 0;
static uint32_t handlerCount = 0;
static uint32_t renderCount = 0;
static uint64_t renderTotalUs = 0;
static uint32_t renderMaxUs = 0;
static uint32_t uiRefreshes = 0;

// ---------------------------------------------------------------- state
static bool themeLight = false;          // false: zinc dark (default), true: zinc light
static volatile bool pendingTheme = false;
static volatile bool uiDirty = true;
static char lastTap[40] = "none";
static char lastAction[40] = "boot";

static lv_obj_t *statusLabel;
static lv_obj_t *themeBtnLabel;
static lv_obj_t *latestCard;
static lv_obj_t *offlinePanel;
static lv_obj_t *cpuValue;
static lv_obj_t *memValue;
static lv_obj_t *diskValue;
static lv_obj_t *netValue;
static lv_obj_t *netIfLabel;
static lv_obj_t *offlineDetail;
static lv_obj_t *offlineSeq;

// Last accepted raw body, for /debug.
static char lastRaw[cmm::kMaxBody + 1];
static size_t lastRawLen = 0;
static bool lastRawValid = false;

// Body of the POST /metrics request being received.
static char bodyBuf[cmm::kMaxBody + 1];
static size_t bodyLen = 0;
static bool bodyOverflow = false;

// Metrics UI refresh bookkeeping.
static uint32_t lastUiRefresh = 0;
static int uiState = -1;  // 0 waiting, 1 online, 2 offline
static uint32_t uiAccepted = 0;
static bool uiHasSeq = false;
static int64_t uiSeq = 0;
static uint32_t uiAgeS = 0xFFFFFFFFu;

// ---------------------------------------------------------------- Wi-Fi state
static String wifiSsid;
static String wifiPassword;
static bool haveWifi = false;
static bool wifiWasUp = false;
static uint32_t nextWifiCheck = 0;
static uint32_t lastRejoin = 0;

// ---------------------------------------------------------------- display flush
static uint32_t tickCb(void) { return (uint32_t)millis(); }

static void dispFlush(lv_display_t *d, const lv_area_t *area, uint8_t *px_map) {
  uint32_t t0 = micros();
  uint32_t w = (uint32_t)lv_area_get_width(area);
  uint32_t h = (uint32_t)lv_area_get_height(area);
  tft.startWrite();
  tft.setAddrWindow(area->x1, area->y1, w, h);
  tft.pushColors((uint16_t *)px_map, w * h, true);
  tft.endWrite();
  lv_display_flush_ready(d);
  uint32_t dt = micros() - t0;
  flushCount++;
  flushTotalUs += dt;
  if (dt > flushMaxUs) flushMaxUs = dt;
}

static void dispEventCb(lv_event_t *e) {
  if (lv_event_get_code(e) != LV_EVENT_REFR_READY) return;
  uint32_t now = micros();
  if (flushCount != lastRealFlushCount) {
    lastRealFlushCount = flushCount;
    frameCount++;
    if (lastFrameUs != 0) {
      uint32_t per = now - lastFrameUs;
      framePeriodUs = per;
      if (per > framePeriodMaxUs) framePeriodMaxUs = per;
    }
    lastFrameUs = now;
  }
}

// ---------------------------------------------------------------- touch input
static bool tDown = false;     // raw contact active
static bool tPressed = false;  // reported to LVGL as PRESSED
static uint32_t tPressStart = 0, tLastSeen = 0;
static int32_t tSumX = 0, tSumY = 0, tReads = 0;
static int32_t tX = 0, tY = 0;  // last reported point (held on release)

static void touchReadCb(lv_indev_t *indev, lv_indev_data_t *data) {
  LV_UNUSED(indev);
  uint32_t now = millis();
  bool raw = touch.touched();
  if (raw) {
    TS_Point p = touch.getPoint();
    if (p.z > 0) {
      tLastSeen = now;
      if (!tDown) {
        tDown = true;
        tPressStart = now;
        tSumX = tSumY = 0;
        tReads = 0;
        Serial.printf("touch down raw=%d,%d z=%d\n", (int)p.x, (int)p.y, (int)p.z);
      }
      if (now - tPressStart >= TOUCH_SETTLE_MS) {
        tSumX += p.x;
        tSumY += p.y;
        tReads++;
        int rx = (int)(tSumX / tReads);
        int ry = (int)(tSumY / tReads);
        tX = constrain(map(rx, TOUCH_X_MIN, TOUCH_X_MAX, 0, SCREEN_W - 1), 0, SCREEN_W - 1);
        tY = constrain(map(ry, TOUCH_Y_MIN, TOUCH_Y_MAX, 0, SCREEN_H - 1), 0, SCREEN_H - 1);
        if (!tPressed) {
          tPressed = true;
          Serial.printf("touch pressed x=%d y=%d\n", (int)tX, (int)tY);
        }
      }
    }
  } else if (tDown && now - tLastSeen >= TOUCH_RELEASE_MS) {
    tDown = false;
    if (tPressed) {
      tPressed = false;
      snprintf(lastTap, sizeof lastTap, "x=%d y=%d @%lus", (int)tX, (int)tY,
               (unsigned long)(now / 1000));
      Serial.printf("touch released x=%d y=%d\n", (int)tX, (int)tY);
    } else {
      Serial.println("touch ignored (no settled reading)");
    }
  }
  data->point.x = (int32_t)tX;
  data->point.y = (int32_t)tY;
  data->state = tPressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

// ---------------------------------------------------------------- theme
static void setLastAction(const char *s) {
  snprintf(lastAction, sizeof lastAction, "%s", s);
}

static void saveTheme(void) {
  Preferences p;
  p.begin(SETTINGS_NS, false);
  p.putString(KEY_THEME, themeLight ? "light" : "dark");
  p.end();
}

static void loadTheme(void) {
  Preferences p;
  if (!p.begin(SETTINGS_NS, true)) return;
  if (p.isKey(KEY_THEME)) {
    String v = p.getString(KEY_THEME);
    if (v == "light") themeLight = true;
  }
  p.end();
}

// Applies the palette for themeLight and logs it. LVGL only, so runs on the loop task.
static void applyTheme(void) {
  const lv_theme_shadcn_palette_t *pal =
      themeLight ? lv_theme_shadcn_palette_zinc_light() : lv_theme_shadcn_palette_zinc_dark();
  lv_theme_shadcn_set_palette(disp, pal);
  if (themeBtnLabel) lv_label_set_text(themeBtnLabel, themeLight ? "Dark" : "Light");
  Serial.printf("theme %s\n", themeLight ? "light" : "dark");
  uiDirty = true;
}

static void themeBtnCb(lv_event_t *e) {
  if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
  themeLight = !themeLight;
  saveTheme();
  applyTheme();
  setLastAction(themeLight ? "theme light" : "theme dark");
}

// ---------------------------------------------------------------- UI helpers
static lv_obj_t *makeLabel(lv_obj_t *parent, lv_theme_shadcn_text_t role, int x, int y,
                           const char *text) {
  lv_obj_t *l = lv_label_create(parent);
  lv_label_set_text(l, text);
  if (role != LV_THEME_SHADCN_TEXT_DEFAULT) lv_theme_shadcn_set_text_role(l, role);
  lv_obj_set_pos(l, x, y);
  return l;
}

static void buildUI(void) {
  lv_obj_t *scr = lv_screen_active();
  lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_pad_all(scr, 0, 0);

  lv_obj_t *header = lv_obj_create(scr);
  lv_theme_shadcn_set_surface(header, LV_THEME_SHADCN_SURFACE_BACKGROUND);
  lv_obj_set_pos(header, 0, 0);
  lv_obj_set_size(header, SCREEN_W, HEADER_H);
  lv_obj_set_style_pad_all(header, 0, 0);
  lv_obj_set_style_radius(header, 0, 0);
  lv_obj_set_style_border_width(header, 0, 0);
  lv_obj_remove_flag(header, LV_OBJ_FLAG_SCROLLABLE);

  makeLabel(header, LV_THEME_SHADCN_TEXT_H3, 8, 5, "macOS metrics");
  statusLabel = makeLabel(header, LV_THEME_SHADCN_TEXT_MUTED, 142, 9, "No data");

  lv_obj_t *themeBtn = lv_button_create(header);
  lv_theme_shadcn_set_variant(themeBtn, LV_THEME_SHADCN_VARIANT_DEFAULT);
  lv_theme_shadcn_set_size(themeBtn, LV_THEME_SHADCN_SIZE_SM);
  lv_obj_set_pos(themeBtn, 244, 4);
  lv_obj_set_size(themeBtn, 70, 24);
  lv_obj_add_event_cb(themeBtn, themeBtnCb, LV_EVENT_CLICKED, NULL);
  themeBtnLabel = lv_label_create(themeBtn);
  lv_label_set_text(themeBtnLabel, themeLight ? "Dark" : "Light");
  lv_obj_center(themeBtnLabel);

  // Latest-values card, shown while online.
  latestCard = lv_obj_create(scr);
  lv_theme_shadcn_set_surface(latestCard, LV_THEME_SHADCN_SURFACE_CARD);
  lv_obj_set_pos(latestCard, 8, 38);
  lv_obj_set_size(latestCard, 304, 194);
  lv_obj_remove_flag(latestCard, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_remove_flag(latestCard, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(latestCard, LV_OBJ_FLAG_HIDDEN);  // hidden until online

  static const char *rowNames[4] = {"CPU", "MEM", "DISK", "NET"};
  lv_obj_t **rowValues[4] = {&cpuValue, &memValue, &diskValue, &netValue};
  for (int i = 0; i < 4; i++) {
    makeLabel(latestCard, LV_THEME_SHADCN_TEXT_MUTED, 12, 8 + i * 38, rowNames[i]);
    *rowValues[i] = makeLabel(latestCard, LV_THEME_SHADCN_TEXT_DEFAULT, 64, 8 + i * 38, "-");
  }
  // Interface name from the sample, on its own line under the NET row.
  netIfLabel = makeLabel(latestCard, LV_THEME_SHADCN_TEXT_MUTED, 64, 146, "");
  lv_obj_add_flag(netIfLabel, LV_OBJ_FLAG_HIDDEN);

  // Offline overlay: same body rect, opaque CARD surface, drawn over the card.
  offlinePanel = lv_obj_create(scr);
  lv_theme_shadcn_set_surface(offlinePanel, LV_THEME_SHADCN_SURFACE_CARD);
  lv_obj_set_pos(offlinePanel, 8, 38);
  lv_obj_set_size(offlinePanel, 304, 194);
  lv_obj_remove_flag(offlinePanel, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_remove_flag(offlinePanel, LV_OBJ_FLAG_CLICKABLE);
  makeLabel(offlinePanel, LV_THEME_SHADCN_TEXT_H1, 14, 14, "Offline");
  offlineDetail = makeLabel(offlinePanel, LV_THEME_SHADCN_TEXT_DEFAULT, 14, 56,
                            "No samples yet. Waiting for the host.");
  lv_label_set_long_mode(offlineDetail, LV_LABEL_LONG_MODE_WRAP);
  lv_obj_set_width(offlineDetail, 276);
  offlineSeq = makeLabel(offlinePanel, LV_THEME_SHADCN_TEXT_MUTED, 14, 96, "");
  lv_obj_add_flag(offlineSeq, LV_OBJ_FLAG_HIDDEN);
  // The CARD surface is opaque and the overlay is visible while offline.
}

// ---------------------------------------------------------------- metrics UI
// Formats a byte rate in SI units (1000-based): "0 B/s", "999 B/s",
// "1.2 KB/s", "3.4 MB/s", "5.6 GB/s".
static void formatRate(char *out, size_t n, uint64_t bps) {
  if (bps < 1000) {
    snprintf(out, n, "%llu B/s", (unsigned long long)bps);
    return;
  }
  uint64_t div;
  const char *unit;
  if (bps < 1000000ULL) {
    div = 1000ULL;
    unit = "KB/s";
  } else if (bps < 1000000000ULL) {
    div = 1000000ULL;
    unit = "MB/s";
  } else {
    div = 1000000000ULL;
    unit = "GB/s";
  }
  uint64_t x10 = bps * 10ULL / div;
  snprintf(out, n, "%llu.%llu %s", (unsigned long long)(x10 / 10ULL),
           (unsigned long long)(x10 % 10ULL), unit);
}

static void updateLatestLabels(const cmm::MetricsSample &s) {
  const uint32_t f = s.flags;
  char a[32], b[32], buf[96];

  // CPU: "10.3%" and optional " | N cores".
  if (f & cmm::kCpuTotal) {
    snprintf(buf, sizeof buf, "%u.%u%%", (unsigned)(s.cpu_total_x10 / 10),
             (unsigned)(s.cpu_total_x10 % 10));
  } else {
    snprintf(buf, sizeof buf, "-");
  }
  if ((f & cmm::kCpuCores) && s.core_count > 0) {
    size_t len = strlen(buf);
    snprintf(buf + len, sizeof buf - len, " | %u cores", (unsigned)s.core_count);
  }
  lv_label_set_text(cpuValue, buf);

  // MEM: "40%" and optional " | level L".
  if (f & cmm::kMemPct) {
    snprintf(buf, sizeof buf, "%u%%", (unsigned)s.mem_pct);
  } else {
    snprintf(buf, sizeof buf, "-");
  }
  if (f & cmm::kMemLevel) {
    size_t len = strlen(buf);
    snprintf(buf + len, sizeof buf - len, " | level %u", (unsigned)s.mem_level);
  }
  lv_label_set_text(memValue, buf);

  // DISK: "R 1.2 MB/s | W 2.3 MB/s", each side "-" when unavailable.
  if (f & cmm::kDiskR) {
    formatRate(a, sizeof a, s.disk_r);
  } else {
    snprintf(a, sizeof a, "-");
  }
  if (f & cmm::kDiskW) {
    formatRate(b, sizeof b, s.disk_w);
  } else {
    snprintf(b, sizeof b, "-");
  }
  snprintf(buf, sizeof buf, "R %s | W %s", a, b);
  lv_label_set_text(diskValue, buf);

  // NET: "RX 123 KB/s | TX 235 KB/s"; the interface name gets its own
  // muted line below the row.
  if (f & cmm::kNetRx) {
    formatRate(a, sizeof a, s.net_rx);
  } else {
    snprintf(a, sizeof a, "-");
  }
  if (f & cmm::kNetTx) {
    formatRate(b, sizeof b, s.net_tx);
  } else {
    snprintf(b, sizeof b, "-");
  }
  snprintf(buf, sizeof buf, "RX %s | TX %s", a, b);
  lv_label_set_text(netValue, buf);
  if (f & cmm::kNetIf) {
    snprintf(buf, sizeof buf, "interface %s", s.net_if);
    lv_label_set_text(netIfLabel, buf);
    lv_obj_remove_flag(netIfLabel, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(netIfLabel, LV_OBJ_FLAG_HIDDEN);
  }
}

// Refreshes the metrics screen at most every 250 ms: computes the receiver
// state (0 waiting, 1 online, 2 offline) and updates labels only when
// something they show changed.
static void refreshMetricsUi(uint32_t now) {
  if ((uint32_t)(now - lastUiRefresh) < UI_REFRESH_MS) return;
  lastUiRefresh = now;

  bool online = store.online(now);
  bool recvd = store.received();
  int state = online ? 1 : (recvd ? 2 : 0);
  uint32_t accepted = store.accepted();
  const cmm::MetricsSample &s = store.latest();
  bool hasSeq = (s.flags & cmm::kSeq) != 0;
  int64_t seq = hasSeq ? s.seq : 0;
  uint32_t age = recvd ? store.last_seen_age_ms(now) : 0;
  uint32_t ageS = age / 1000;

  if (!pendingTheme && !uiDirty && state == uiState && accepted == uiAccepted &&
      hasSeq == uiHasSeq && seq == uiSeq && ageS == uiAgeS) {
    return;
  }

  if (state != uiState) {
    if (state == 1) {
      Serial.println("metrics: online");
    } else if (state == 2) {
      Serial.printf("metrics: offline (%lu ms)\n", (unsigned long)age);
    }
  }
  uiState = state;
  uiAccepted = accepted;
  uiHasSeq = hasSeq;
  uiSeq = seq;
  uiAgeS = ageS;
  uiDirty = false;
  pendingTheme = false;

  lv_label_set_text(statusLabel, state == 1 ? "Online" : (state == 2 ? "Offline" : "No data"));
  if (state == 1) {
    lv_obj_remove_flag(latestCard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(offlinePanel, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(latestCard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(offlinePanel, LV_OBJ_FLAG_HIDDEN);
  }

  updateLatestLabels(s);

  if (state == 0) {
    lv_label_set_text(offlineDetail, "No samples yet. Waiting for the host.");
  } else {
    char b[48];
    snprintf(b, sizeof b, "No metrics for %lu s.", (unsigned long)ageS);
    lv_label_set_text(offlineDetail, b);
  }
  if (hasSeq) {
    char b[48];
    snprintf(b, sizeof b, "last sample seq %lld", (long long)seq);
    lv_label_set_text(offlineSeq, b);
    lv_obj_remove_flag(offlineSeq, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(offlineSeq, LV_OBJ_FLAG_HIDDEN);
  }
  uiRefreshes++;
}

// ---------------------------------------------------------------- HTTP helpers
static void sendSettings(void) {
  String out = String("{\"theme\":\"") + (themeLight ? "light" : "dark") + "\"}\n";
  server.send(200, "application/json", out);
}

static void handleSettingsGet(void) { sendSettings(); }

static void handleSettingsPost(void) {
  if (server.hasArg("theme")) {
    String v = server.arg("theme");
    if (v != "dark" && v != "light") {
      server.send(400, "text/plain", "theme is dark or light");
      return;
    }
    themeLight = (v == "light");
    saveTheme();
    pendingTheme = true;
  }
  sendSettings();
}

static void appendMs(String &s, uint64_t us) {
  uint32_t ms = (uint32_t)(us / 1000);
  uint32_t frac = (uint32_t)((us - (uint64_t)ms * 1000) / 10);
  s += ms;
  s += '.';
  if (frac < 10) s += '0';
  s += frac;
}

static const char *boolStr(bool v) { return v ? "true" : "false"; }

static void handleRoot(void) {
  uint32_t now = millis();
  bool recvd = store.received();
  bool up = WiFi.status() == WL_CONNECTED;
  String out;
  out.reserve(512);
  out += "uptime_s=" + String((uint32_t)(now / 1000)) + "\n";
  out += "online=" + String(boolStr(store.online(now))) + "\n";
  out += "received=" + String(boolStr(recvd)) + "\n";
  out += "last_age_ms=" +
         (recvd ? String((unsigned long)store.last_seen_age_ms(now)) : String("none")) + "\n";
  out += "accepted=" + String((unsigned long)store.accepted()) + "\n";
  out += "rejected_400=" + String((unsigned long)store.rejected_400()) + "\n";
  out += "rejected_413=" + String((unsigned long)store.rejected_413()) + "\n";
  out += "last_status=" + String(store.last_status()) + "\n";
  out += "history_slots=" + String((unsigned)store.filled_slots()) + "\n";
  out += "history_capacity=" + String((unsigned)cmm::kHistorySlots) + "\n";
  out += "theme=" + String(themeLight ? "light" : "dark") + "\n";
  out += "wifi=" + String(up ? "up" : "down") + "\n";
  out += "ip=" + (up ? WiFi.localIP().toString() : String("none")) + "\n";
  out += "rssi=" + (up ? String(WiFi.RSSI()) : String("none")) + "\n";
  out += "heap_free=" + String((uint32_t)ESP.getFreeHeap()) + "\n";
  server.send(200, "text/plain", out);
}

static void handleStats(void) {
  lv_mem_monitor_t mon;
  lv_mem_monitor(&mon);
  uint32_t now = millis();
  bool recvd = store.received();
  bool up = WiFi.status() == WL_CONNECTED;
  String out;
  out.reserve(900);
  out += "uptime_s=" + String((uint32_t)(now / 1000)) + "\n";
  out += "heap_free=" + String((uint32_t)ESP.getFreeHeap()) + "\n";
  out += "heap_min=" + String((uint32_t)ESP.getMinFreeHeap()) + "\n";
  out += "heap_max_block=" + String((uint32_t)ESP.getMaxAllocHeap()) + "\n";
  out += "lv_mem_total=" + String((uint32_t)mon.total_size) + "\n";
  out += "lv_mem_free=" + String((uint32_t)mon.free_size) + "\n";
  out += "lv_mem_free_biggest=" + String((uint32_t)mon.free_biggest_size) + "\n";
  out += "lv_mem_max_used=" + String((uint32_t)mon.max_used) + "\n";
  out += "lv_mem_used_pct=" + String((int)mon.used_pct) + "\n";
  out += "lv_mem_frag_pct=" + String((int)mon.frag_pct) + "\n";
  out += "flush_count=" + String((unsigned long)flushCount) + "\n";
  out += "flush_avg_ms=";
  appendMs(out, flushCount ? flushTotalUs / flushCount : 0);
  out += "\n";
  out += "flush_max_ms=";
  appendMs(out, flushMaxUs);
  out += "\n";
  out += "frame_count=" + String((unsigned long)frameCount) + "\n";
  out += "frame_period_ms=";
  appendMs(out, framePeriodUs);
  out += "\n";
  out += "frame_period_max_ms=";
  appendMs(out, framePeriodMaxUs);
  out += "\n";
  out += "render_count=" + String((unsigned long)renderCount) + "\n";
  out += "render_avg_ms=";
  appendMs(out, renderCount ? renderTotalUs / renderCount : 0);
  out += "\n";
  out += "render_max_ms=";
  appendMs(out, renderMaxUs);
  out += "\n";
  out += "handler_calls=" + String((unsigned long)handlerCount) + "\n";
  out += "handler_avg_ms=";
  appendMs(out, handlerCount ? handlerTotalUs / handlerCount : 0);
  out += "\n";
  out += "handler_max_ms=";
  appendMs(out, handlerMaxUs);
  out += "\n";
  out += "ui_refreshes=" + String((unsigned long)uiRefreshes) + "\n";
  out += "online=" + String(boolStr(store.online(now))) + "\n";
  out += "received=" + String(boolStr(recvd)) + "\n";
  out += "last_age_ms=" +
         (recvd ? String((unsigned long)store.last_seen_age_ms(now)) : String("none")) + "\n";
  out += "accepted=" + String((unsigned long)store.accepted()) + "\n";
  out += "rejected_400=" + String((unsigned long)store.rejected_400()) + "\n";
  out += "rejected_413=" + String((unsigned long)store.rejected_413()) + "\n";
  out += "last_status=" + String(store.last_status()) + "\n";
  out += "history_slots=" + String((unsigned)store.filled_slots()) + "\n";
  out += "history_capacity=" + String((unsigned)cmm::kHistorySlots) + "\n";
  out += "history_bytes=" + String((unsigned long)store.history_bytes()) + "\n";
  out += "theme=" + String(themeLight ? "light" : "dark") + "\n";
  out += "last_tap=" + String(lastTap) + "\n";
  out += "last_action=" + String(lastAction) + "\n";
  out += "wifi_status=" + String((int)WiFi.status()) + "\n";
  out += "rssi=" + (up ? String(WiFi.RSSI()) : String("none")) + "\n";
  server.send(200, "text/plain", out);
}

// ---------------------------------------------------------------- /debug JSON
static void jsonU64(String &out, uint64_t v) {
  char b[24];
  snprintf(b, sizeof b, "%llu", (unsigned long long)v);
  out += b;
}

static void appendU64(String &out, uint64_t v) { jsonU64(out, v); }

static void appendU64OrNull(String &out, bool avail, uint64_t v) {
  if (!avail) {
    out += "null";
    return;
  }
  jsonU64(out, v);
}

static void appendU32OrNull(String &out, bool avail, uint32_t v) {
  if (!avail) {
    out += "null";
    return;
  }
  jsonU64(out, (uint64_t)v);
}

static void appendI64OrNull(String &out, bool avail, int64_t v) {
  if (!avail) {
    out += "null";
    return;
  }
  char b[24];
  snprintf(b, sizeof b, "%lld", (long long)v);
  out += b;
}

// Escapes a byte range for a JSON string: quote, backslash and control bytes.
static void appendJsonEscaped(String &out, const char *s, size_t len) {
  out += '"';
  for (size_t i = 0; i < len; i++) {
    uint8_t c = (uint8_t)s[i];
    if (c == '"') {
      out += "\\\"";
    } else if (c == '\\') {
      out += "\\\\";
    } else if (c < 0x20) {
      char b[8];
      snprintf(b, sizeof b, "\\u%04x", (unsigned)c);
      out += b;
    } else {
      out += (char)c;
    }
  }
  out += '"';
}

static void appendJsonString(String &out, const char *s) {
  appendJsonEscaped(out, s, strlen(s));
}

static void appendSampleJson(String &out, const cmm::MetricsSample &s) {
  const uint32_t f = s.flags;

  out += "{\"ts\":";
  appendI64OrNull(out, (f & cmm::kTs) != 0, s.ts);
  out += ",\"seq\":";
  appendI64OrNull(out, (f & cmm::kSeq) != 0, s.seq);

  // cpu {total, cores}
  const bool cpuTotal = (f & cmm::kCpuTotal) != 0;
  const bool cpuCores = (f & cmm::kCpuCores) != 0;
  out += ",\"cpu\":";
  if (!cpuTotal && !cpuCores) {
    out += "null";
  } else {
    out += "{\"total\":";
    if (cpuTotal) {
      char b[16];
      snprintf(b, sizeof b, "%u.%u", (unsigned)(s.cpu_total_x10 / 10),
               (unsigned)(s.cpu_total_x10 % 10));
      out += b;
    } else {
      out += "null";
    }
    out += ",\"cores\":";
    if (!cpuCores) {
      out += "null";
    } else {
      out += '[';
      for (uint8_t i = 0; i < s.core_count && i < cmm::kMaxCores; i++) {
        if (i) out += ',';
        uint8_t c = s.cores[i];
        if (c == cmm::kCoreUnavailable) {
          out += "null";
        } else {
          jsonU64(out, (uint64_t)c);
        }
      }
      out += ']';
    }
    out += '}';
  }

  // mem {pct, level, app, wired, compressed, swap_used, swap_total}
  const uint32_t memMask = cmm::kMemPct | cmm::kMemLevel | cmm::kMemApp | cmm::kMemWired |
                           cmm::kMemCompressed | cmm::kMemSwapUsed | cmm::kMemSwapTotal;
  out += ",\"mem\":";
  if ((f & memMask) == 0) {
    out += "null";
  } else {
    out += "{\"pct\":";
    appendU32OrNull(out, (f & cmm::kMemPct) != 0, s.mem_pct);
    out += ",\"level\":";
    appendU32OrNull(out, (f & cmm::kMemLevel) != 0, s.mem_level);
    out += ",\"app\":";
    appendU64OrNull(out, (f & cmm::kMemApp) != 0, s.mem_app);
    out += ",\"wired\":";
    appendU64OrNull(out, (f & cmm::kMemWired) != 0, s.mem_wired);
    out += ",\"compressed\":";
    appendU64OrNull(out, (f & cmm::kMemCompressed) != 0, s.mem_compressed);
    out += ",\"swap_used\":";
    appendU64OrNull(out, (f & cmm::kMemSwapUsed) != 0, s.mem_swap_used);
    out += ",\"swap_total\":";
    appendU64OrNull(out, (f & cmm::kMemSwapTotal) != 0, s.mem_swap_total);
    out += '}';
  }

  // disk {r, w, rops, wops, free, total}
  const uint32_t diskMask = cmm::kDiskR | cmm::kDiskW | cmm::kDiskRops | cmm::kDiskWops |
                            cmm::kDiskFree | cmm::kDiskTotal;
  out += ",\"disk\":";
  if ((f & diskMask) == 0) {
    out += "null";
  } else {
    out += "{\"r\":";
    appendU64OrNull(out, (f & cmm::kDiskR) != 0, s.disk_r);
    out += ",\"w\":";
    appendU64OrNull(out, (f & cmm::kDiskW) != 0, s.disk_w);
    out += ",\"rops\":";
    appendU32OrNull(out, (f & cmm::kDiskRops) != 0, s.disk_rops);
    out += ",\"wops\":";
    appendU32OrNull(out, (f & cmm::kDiskWops) != 0, s.disk_wops);
    out += ",\"free\":";
    appendU64OrNull(out, (f & cmm::kDiskFree) != 0, s.disk_free);
    out += ",\"total\":";
    appendU64OrNull(out, (f & cmm::kDiskTotal) != 0, s.disk_total);
    out += '}';
  }

  // net {if, rx, tx, rpk, tpk}
  const uint32_t netMask = cmm::kNetIf | cmm::kNetRx | cmm::kNetTx | cmm::kNetRpk | cmm::kNetTpk;
  out += ",\"net\":";
  if ((f & netMask) == 0) {
    out += "null";
  } else {
    out += "{\"if\":";
    if (f & cmm::kNetIf) {
      appendJsonString(out, s.net_if);
    } else {
      out += "null";
    }
    out += ",\"rx\":";
    appendU64OrNull(out, (f & cmm::kNetRx) != 0, s.net_rx);
    out += ",\"tx\":";
    appendU64OrNull(out, (f & cmm::kNetTx) != 0, s.net_tx);
    out += ",\"rpk\":";
    appendU32OrNull(out, (f & cmm::kNetRpk) != 0, s.net_rpk);
    out += ",\"tpk\":";
    appendU32OrNull(out, (f & cmm::kNetTpk) != 0, s.net_tpk);
    out += '}';
  }

  out += '}';
}

static void handleDebug(void) {
  uint32_t now = millis();
  bool recvd = store.received();
  String out;
  out.reserve(1400);
  out += "{\"online\":";
  out += boolStr(store.online(now));
  out += ",\"received\":";
  out += boolStr(recvd);
  out += ",\"elapsed_ms\":";
  if (recvd) {
    appendU64(out, (uint64_t)store.last_seen_age_ms(now));
  } else {
    out += "null";
  }
  out += ",\"accepted\":";
  appendU64(out, (uint64_t)store.accepted());
  out += ",\"rejected_400\":";
  appendU64(out, (uint64_t)store.rejected_400());
  out += ",\"rejected_413\":";
  appendU64(out, (uint64_t)store.rejected_413());
  out += ",\"last_status\":";
  appendU64(out, (uint64_t)store.last_status());
  out += ",\"history_slots\":";
  appendU64(out, (uint64_t)store.filled_slots());
  out += ",\"history_capacity\":";
  appendU64(out, (uint64_t)cmm::kHistorySlots);
  out += ",\"history_bytes\":";
  appendU64(out, (uint64_t)store.history_bytes());
  out += ",\"last\":";
  if (recvd) {
    appendSampleJson(out, store.latest());
  } else {
    out += "null";
  }
  out += ",\"raw\":";
  if (lastRawValid) {
    appendJsonEscaped(out, lastRaw, lastRawLen);
  } else {
    out += "null";
  }
  out += "}\n";
  server.send(200, "application/json", out);
}

// ---------------------------------------------------------------- POST /metrics
// Raw body callback: WebServer hands the body over in chunks (RAW_START,
// RAW_WRITE..., RAW_END). Only at most kMaxBody bytes are copied; anything
// longer sets bodyOverflow and is rejected with 413 in handleMetrics.
static void handleMetricsRaw(void) {
  HTTPRaw &raw = server.raw();
  if (raw.status == RAW_START) {
    bodyLen = 0;
    bodyOverflow = false;
    bodyBuf[0] = '\0';
  } else if (raw.status == RAW_WRITE) {
    size_t space = cmm::kMaxBody - bodyLen;
    size_t take = raw.currentSize < space ? raw.currentSize : space;
    if (take > 0) {
      memcpy(bodyBuf + bodyLen, raw.buf, take);
      bodyLen += take;
      bodyBuf[bodyLen] = '\0';
    }
    if (raw.currentSize > take || raw.totalSize > cmm::kMaxBody) {
      bodyOverflow = true;
    }
  }
  // RAW_END and RAW_ABORTED need no action here.
}

static void sendMetricsError(cmm::ParseResult r) {
  char body[160];
  snprintf(body, sizeof body, "{\"ok\":false,\"err\":\"%s\"}", cmm::parse_result_error(r));
  server.send(cmm::parse_result_status(r), "application/json", body);
}

static void handleMetrics(void) {
  if (bodyOverflow) {
    store.note_reject(cmm::ParseResult::BodyTooLarge);
    bodyLen = 0;
    bodyOverflow = false;
    server.send(413, "application/json", "{\"ok\":false,\"err\":\"body too large\"}");
    return;
  }

  cmm::MetricsSample sample;
  cmm::ParseResult r = cmm::parse_metrics(bodyBuf, bodyLen, sample);
  if (r == cmm::ParseResult::Ok) {
    store.accept(millis(), sample);
    memcpy(lastRaw, bodyBuf, bodyLen);
    lastRaw[bodyLen] = '\0';
    lastRawLen = bodyLen;
    lastRawValid = true;
    bodyLen = 0;
    bodyOverflow = false;
    server.send(200, "application/json", "{\"ok\":true}");
    return;
  }
  store.note_reject(r);
  bodyLen = 0;
  bodyOverflow = false;
  sendMetricsError(r);
}

// ---------------------------------------------------------------- /screen.bmp
static void putLE(uint8_t *p, uint32_t v, int bytes) {
  for (int i = 0; i < bytes; i++) p[i] = v >> (8 * i);
}

// Reads the screen back from the display, one line at a time, so no
// framebuffer is needed. BMP stores the bottom line first, in BGR order.
static void handleScreen(void) {
  const uint32_t lineBytes = SCREEN_W * 3;  // 960, already a multiple of 4
  const uint32_t pixelBytes = lineBytes * SCREEN_H;
  uint8_t header[54] = {'B', 'M'};
  putLE(header + 2, 54 + pixelBytes, 4);
  putLE(header + 10, 54, 4);  // pixel data offset
  putLE(header + 14, 40, 4);  // BITMAPINFOHEADER size
  putLE(header + 18, SCREEN_W, 4);
  putLE(header + 22, SCREEN_H, 4);
  putLE(header + 26, 1, 2);  // planes
  putLE(header + 28, 24, 2);  // bits per pixel
  putLE(header + 34, pixelBytes, 4);

  server.setContentLength(sizeof(header) + pixelBytes);
  server.send(200, "image/bmp", "");
  server.sendContent((const char *)header, sizeof(header));

  static uint8_t line[SCREEN_W * 3];
  for (int y = SCREEN_H - 1; y >= 0; y--) {
    tft.readRectRGB(0, y, SCREEN_W, 1, line);
    for (int x = 0; x < SCREEN_W; x++) {
      uint8_t r = line[x * 3];
      line[x * 3] = line[x * 3 + 2];
      line[x * 3 + 2] = r;
    }
    server.sendContent((const char *)line, lineBytes);
  }
}

// ---------------------------------------------------------------- Wi-Fi
static bool loadWifiNamespace(const char *ns) {
  Preferences p;
  if (!p.begin(ns, true)) return false;
  String ssid = p.isKey(KEY_WIFI_SSID) ? p.getString(KEY_WIFI_SSID) : String();
  String pass = p.isKey(KEY_WIFI_PASS) ? p.getString(KEY_WIFI_PASS) : String();
  p.end();
  if (ssid.isEmpty()) return false;
  wifiSsid = ssid;
  wifiPassword = pass;
  return true;
}

static void saveWifi(const String &ssid, const String &pass) {
  Preferences p;
  p.begin(SETTINGS_NS, false);
  p.putString(KEY_WIFI_SSID, ssid);
  p.putString(KEY_WIFI_PASS, pass);
  p.end();
}

// Picks the network to use, in the order at the top of this file.
static void chooseWifi(void) {
  if (loadWifiNamespace(SETTINGS_NS)) {
    haveWifi = true;
    return;
  }
  if (loadWifiNamespace(LEGACY_NS)) {
    haveWifi = true;
    return;
  }
#if defined(WIFI_SSID) && defined(WIFI_PASSWORD)
  wifiSsid = WIFI_SSID;
  wifiPassword = WIFI_PASSWORD;
  haveWifi = true;
#endif
}

static void startMdns(void) {
  MDNS.end();
  if (MDNS.begin(HOSTNAME)) {
    MDNS.addService("http", "tcp", 80);
    Serial.println("mDNS: crd.local");
  } else {
    Serial.println("mDNS: begin failed");
  }
}

static void wifiBeginBoot(void) {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  WiFi.setAutoReconnect(true);
  // The reason codes tell a weak signal from a wrong password on Serial.
  WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) {
    Serial.printf("Wi-Fi lost, reason %d\n", info.wifi_sta_disconnected.reason);
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);

  chooseWifi();
  if (!haveWifi) {
    Serial.println("Wi-Fi: no credentials, waiting for Improv");
    return;
  }
  Serial.println("Wi-Fi: joining");
  WiFi.begin(wifiSsid.c_str(), wifiPassword.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < BOOT_JOIN_MS) delay(100);
  if (WiFi.status() == WL_CONNECTED) {
    wifiWasUp = true;
    Serial.printf("Wi-Fi: up, RSSI %d dBm\n", WiFi.RSSI());
    startMdns();
  } else {
    Serial.printf("Wi-Fi: join failed, status %d\n", (int)WiFi.status());
  }
}

// Every second: notice connection changes (log, mDNS), and while down with a
// saved network, start the join over every WIFI_RETRY_MS.
static void updateWifi(uint32_t now) {
  if ((int32_t)(now - nextWifiCheck) < 0) return;
  nextWifiCheck = now + 1000;
  bool up = WiFi.status() == WL_CONNECTED;
  if (up != wifiWasUp) {
    wifiWasUp = up;
    if (up) {
      Serial.printf("Wi-Fi: up, RSSI %d dBm\n", WiFi.RSSI());
      startMdns();
    } else {
      lastRejoin = now;
      Serial.printf("Wi-Fi: down, status %d\n", (int)WiFi.status());
    }
  }
  if (!up && haveWifi && now - lastRejoin >= WIFI_RETRY_MS) {
    lastRejoin = now;
    Serial.printf("Wi-Fi: retry, status %d\n", (int)WiFi.status());
    WiFi.disconnect();
    WiFi.begin(wifiSsid.c_str(), wifiPassword.c_str());
  }
}

// ---------------------------------------------------------------- Improv
static bool improvOnlineCb() { return WiFi.status() == WL_CONNECTED; }

static String improvUrlCb() { return String("http://") + WiFi.localIP().toString() + "/"; }

// Joins the network sent by the installer, blocking up to IMPROV_JOIN_MS,
// and saves it on success. On failure, returns to the previous network.
static bool improvJoinCb(const String &ssid, const String &password) {
  Serial.println("Wi-Fi: joining network from Improv");
  WiFi.disconnect();
  WiFi.begin(ssid.c_str(), password.c_str());
  uint32_t start = millis(), lastBegin = start;
  while (WiFi.status() != WL_CONNECTED && millis() - start < IMPROV_JOIN_MS) {
    wl_status_t st = WiFi.status();
    if ((st == WL_CONNECT_FAILED || st == WL_NO_SSID_AVAIL) && millis() - lastBegin > 5000) {
      lastBegin = millis();
      WiFi.begin(ssid.c_str(), password.c_str());
    }
    delay(100);
  }
  if (WiFi.status() == WL_CONNECTED) {
    saveWifi(ssid, password);
    wifiSsid = ssid;
    wifiPassword = password;
    haveWifi = true;
    return true;
  }
  Serial.println("Wi-Fi: Improv join failed");
  WiFi.disconnect();
  if (haveWifi) {
    lastRejoin = millis();
    WiFi.begin(wifiSsid.c_str(), wifiPassword.c_str());
  }
  return false;
}

// Never returns.
static void restartBoard() {
  Serial.println("Restarting");
  Serial.flush();
  delay(500);
  ESP.restart();
}

const ImprovDevice improvDevice = {
    FIRMWARE_NAME, FIRMWARE_VERSION, "ESP32", "cheap-mac-monitor",
    improvOnlineCb, improvUrlCb, improvJoinCb, restartBoard,
};

// ---------------------------------------------------------------- setup / loop
void setup() {
  Serial.begin(115200);
  delay(80);
  Serial.println();
  Serial.println("cheap-mac-monitor starting");
  improvBegin(improvDevice);

  // RGB LED off (active low).
  pinMode(LED_RED, OUTPUT);
  pinMode(LED_GREEN, OUTPUT);
  pinMode(LED_BLUE, OUTPUT);
  digitalWrite(LED_RED, HIGH);
  digitalWrite(LED_GREEN, HIGH);
  digitalWrite(LED_BLUE, HIGH);

  tft.init();
  tft.setRotation(1);
  tft.fillScreen(TFT_BLACK);

  touchSPI.begin(TOUCH_CLK, TOUCH_MISO, TOUCH_MOSI, TOUCH_CS);
  touch.begin(touchSPI);
  touch.setRotation(1);
  {
    uint32_t t0 = millis();
    while (touch.touched() && millis() - t0 < 2000) delay(10);
  }

  loadTheme();

  lv_init();
  lv_tick_set_cb(tickCb);
  disp = lv_display_create(SCREEN_W, SCREEN_H);
  lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
  lv_display_set_buffers(disp, draw_buf, NULL, sizeof(draw_buf), LV_DISPLAY_RENDER_MODE_PARTIAL);
  lv_display_set_flush_cb(disp, dispFlush);
  lv_display_add_event_cb(disp, dispEventCb, LV_EVENT_REFR_READY, NULL);

  static const lv_theme_shadcn_fonts_t fonts = {
      .small = &lv_font_montserrat_12,
      .normal = &lv_font_montserrat_14,
      .large = &lv_font_montserrat_16,
      .mono = NULL,
      .h1 = &lv_font_montserrat_24,
      .h2 = &lv_font_montserrat_20,
      .h3 = &lv_font_montserrat_16,
      .medium = &lv_font_montserrat_14,
  };
  lv_theme_t *th = lv_theme_shadcn_init(
      disp, themeLight ? lv_theme_shadcn_palette_zinc_light() : lv_theme_shadcn_palette_zinc_dark(),
      &fonts, LV_THEME_SHADCN_FLAG_COMPACT);
  if (th == NULL) Serial.println("theme init failed");

  lv_indev_t *indev = lv_indev_create();
  lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
  lv_indev_set_read_cb(indev, touchReadCb);

  if (!store.begin()) Serial.println("history: allocation failed");

  buildUI();
  lv_timer_handler();

  wifiBeginBoot();

  server.on("/", HTTP_GET, handleRoot);
  server.on("/debug", HTTP_GET, handleDebug);
  server.on("/stats", HTTP_GET, handleStats);
  server.on("/screen.bmp", HTTP_GET, handleScreen);
  server.on("/api/settings", HTTP_GET, handleSettingsGet);
  server.on("/api/settings", HTTP_POST, handleSettingsPost);
  server.on("/metrics", HTTP_POST, handleMetrics, handleMetricsRaw);
  server.begin();

  uint32_t now = millis();
  lastUiRefresh = now;
  nextWifiCheck = now + 1000;
  lastRejoin = now;
  Serial.printf("ready: heap %u, history %u bytes\n", (unsigned)ESP.getFreeHeap(),
                (unsigned)store.history_bytes());
}

void loop() {
  server.handleClient();
  improvPoll();

  if (pendingTheme) {
    pendingTheme = false;
    applyTheme();
    setLastAction(themeLight ? "theme light" : "theme dark");
  }

  uint32_t before = flushCount;
  uint32_t t0 = micros();
  lv_timer_handler();
  uint32_t dt = micros() - t0;
  handlerCount++;
  handlerTotalUs += dt;
  if (dt > handlerMaxUs) handlerMaxUs = dt;
  if (flushCount != before) {
    renderCount++;
    renderTotalUs += dt;
    if (dt > renderMaxUs) renderMaxUs = dt;
  }

  uint32_t now = millis();
  refreshMetricsUi(now);
  updateWifi(now);
  delay(3);
}
