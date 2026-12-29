// cheap-mac-monitor receiver firmware for the ESP32-2432S028 (CYD).
//
// Receives the v1 metrics POST (see docs/protocol.md), keeps the latest
// sample and a 300-slot history in MetricsStore, and shows a single
// overview dashboard (CPU, MEM, DISK, NET) built with LVGL 9.6 and
// lvgl_theme_shadcn.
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
// Port 81 is a separate non-blocking HTTP/1.1 keep-alive listener that serves
// only POST /metrics, with the same statuses, bodies and 1024-byte body limit
// as port 80. It handles sequential requests on persistent connections (up to
// 4 clients, 10 s idle timeout); port 80 and its endpoints above are unchanged.
//
// Wi-Fi credentials are read from the first of:
//   1. preferences namespace "cmm", keys wifi_ssid and wifi_pass (saved by Improv)
//   2. WIFI_SSID and WIFI_PASSWORD from an optional secrets.h next to this file
//   3. none: the screen and HTTP server still run, and Improv over serial can
//      provide a network.
// The board answers as cheap-mac-monitor.local. A saved network is never printed on Serial.

#include <WiFi.h>
#include <lwip/sockets.h>  // send(MSG_DONTWAIT) for the non-blocking /screen.bmp stream
#include <errno.h>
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

#define HOSTNAME "cheap-mac-monitor"
#define FIRMWARE_NAME "cheap-mac-monitor"
#define FIRMWARE_VERSION "0.1.0"

#define SETTINGS_NS "cmm"
#define KEY_WIFI_SSID "wifi_ssid"
#define KEY_WIFI_PASS "wifi_pass"
#define KEY_THEME "theme"

#define SCREEN_W 320
#define SCREEN_H 240
#define HEADER_H 20
#define DRAW_LINES 24
#define UI_REFRESH_MS 250
#define WIFI_RETRY_MS 20000
#define BOOT_JOIN_MS 12000
#define IMPROV_JOIN_MS 20000

// Glance layout (320x240): 20 px header, 2x2 cards under it.
#define CARD_X1 4
#define CARD_X2 162
#define CARD_W 154
#define CARD_TOP_Y 24
#define CARD_TOP_H 108
#define CARD_BOT_Y 136
#define CARD_BOT_H 100
#define CARD_PAD 4
#define CARD_CONTENT_W 144  // 154 - 2 * (1 px border + 4 px pad)

// Header geometry (Glance): title 14 px at (8, 1), right-aligned status whose
// right edge is at x=286 (LV_ALIGN_TOP_RIGHT offset -34), 20x20 icon button at
// (296, 0). The label boxes sit a little higher than the CSS top because the
// LVGL Montserrat fonts carry 3 px of top leading.
#define STATUS_RIGHT_OFS (-34)
#define STATUS_LIVE_Y 2
#define STATUS_HELD_Y 1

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

// Port 81 keep-alive listener state. The types live here so the prototypes
// the Arduino build generates near the top of the file can see KaClient.
#define KA_PORT 81
#define KA_MAX_CLIENTS 4
#define KA_HDR_MAX 1024  // request header limit; the buffer is reused for the body
#define KA_RESP_MAX 320
#define KA_IDLE_MS 10000

enum KaState : uint8_t { KA_FREE = 0, KA_HEADER, KA_BODY, KA_SEND };

struct KaClient {
  int fd;  // -1 when the slot is free
  uint8_t state;
  bool keepAlive;  // keep the connection after the current response
  uint32_t lastActive;
  uint16_t len;      // bytes in buf (header, then body)
  uint16_t bodyLen;  // expected body length in KA_BODY
  uint16_t respLen;
  uint16_t respSent;
  char buf[KA_HDR_MAX];
  char resp[KA_RESP_MAX];
};

// Zinc base with blue accent, dark and light; built once in setup().
static lv_theme_shadcn_palette_t palDark;
static lv_theme_shadcn_palette_t palLight;

static const lv_theme_shadcn_palette_t *activePalette(void) {
  return themeLight ? &palLight : &palDark;
}

// Quiet (Dusk) copies of the active palette for the held/frozen state. The
// global theme always stays on activePalette(); only the custom-drawn charts,
// MEM segments and bar fills read the quiet chart series and quiet primary.
static lv_theme_shadcn_palette_t palQuietDark;
static lv_theme_shadcn_palette_t palQuietLight;

static const lv_theme_shadcn_palette_t *quietPalette(void) {
  return themeLight ? &palQuietLight : &palQuietDark;
}

static lv_color_t amberSolid(void) {
  return themeLight ? lv_color_hex(0xb45309) : lv_color_hex(0xfbbf24);
}

static lv_color_t amberOn(void) {
  return themeLight ? lv_color_hex(0xffffff) : lv_color_hex(0x09090b);
}

static lv_color_t frozenValueDim(void) {
  return themeLight ? lv_color_hex(0x3f3f46) : lv_color_hex(0xd4d4d8);
}

// Flood semantic state tones: 1 = warning (amber), 2 = critical (red).
// Normal data keeps the active blue palette; held data keeps the quiet zinc one.
static lv_color_t stateInk(int level) {
  if (level == 1) return amberSolid();
  if (level == 2) return themeLight ? lv_color_hex(0xe7000b) : lv_color_hex(0xff6467);
  return activePalette()->foreground;
}

static lv_color_t stateRampColor(int level, int i) {
  if (level == 1) {
    if (themeLight) {
      return i == 0 ? lv_color_hex(0xf59e0b)
                    : (i == 1 ? lv_color_hex(0xd97706) : lv_color_hex(0xb45309));
    }
    return i == 0 ? lv_color_hex(0xfde68a)
                  : (i == 1 ? lv_color_hex(0xfbbf24) : lv_color_hex(0xd97706));
  }
  if (level == 2) {
    if (themeLight) {
      return i == 0 ? lv_color_hex(0xff6467)
                    : (i == 1 ? lv_color_hex(0xe7000b) : lv_color_hex(0xc10007));
    }
    return i == 0 ? lv_color_hex(0xffa2a2)
                  : (i == 1 ? lv_color_hex(0xff6467) : lv_color_hex(0xe7000b));
  }
  int k = i & 1;
  if (k == 0) return activePalette()->chart[0];
  if (k == 1) return activePalette()->chart[1];
  return activePalette()->chart[2];
}

static lv_color_t stateBarColor(int level) {
  if (level == 1) return themeLight ? lv_color_hex(0xd97706) : lv_color_hex(0xf59e0b);
  if (level == 2) return themeLight ? lv_color_hex(0xe7000b) : lv_color_hex(0xef4444);
  return activePalette()->primary;
}

// Header
static lv_obj_t *statusLabel;
static lv_obj_t *themeBtnIcon;
// Held/frozen frame (overlay above the cards, created last on the screen)
static lv_obj_t *holdFrame;
// Offline overlay
static lv_obj_t *offlinePanel;
static lv_obj_t *offlineDetail;
static lv_obj_t *offlineSeq;
// Cards
static lv_obj_t *cpuCard;
static lv_obj_t *memCard;
static lv_obj_t *diskCard;
static lv_obj_t *netCard;
// Custom-drawn sparkline ids and current Y maxima (plot units).
enum { CHART_CPU = 0, CHART_MEM, CHART_DISK, CHART_NET, CHART_COUNT };
static int32_t chartYMax[CHART_COUNT] = {1000, 100, 1000, 1000};
// CPU card
static lv_obj_t *cpuValueLabel;
static lv_obj_t *cpuStateLabel;
static lv_obj_t *cpuChart;
static lv_obj_t *coreBars[cmm::kMaxCores];
// MEM card
static lv_obj_t *memValueLabel;
static lv_obj_t *memLevelLabel;
static lv_obj_t *memChart;
static lv_obj_t *memBar;
static lv_obj_t *memSeg[3];
static int uiMemLevel = -1;
// DISK card
static lv_obj_t *diskValueLabel;
static lv_obj_t *diskWLabel;
static lv_obj_t *diskStateLabel;
static lv_obj_t *diskChart;
static lv_obj_t *diskFreeBar;
static lv_obj_t *diskFreeLabel;
// Flood live state levels per card: 0 normal, 1 warning, 2 critical.
static int uiCpuLevel = 0;
static int uiDiskLevel = 0;
// NET card
static lv_obj_t *netValueLabel;
static lv_obj_t *netTxLabel;
static lv_obj_t *netChart;

// External chart arrays, 6 x 300 int32 (7200 B), malloc'd in setup().
enum {
  HIST_CPU,
  HIST_MEM,
  HIST_DISK_R,
  HIST_DISK_W,
  HIST_NET_RX,
  HIST_NET_TX,
  HIST_COUNT
};
static int32_t *hist[HIST_COUNT];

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
static int uiState = -1;  // 0 waiting, 1 online, 2 held (frozen)
static bool uiFrozen = false;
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

// Colour that is not theme-styled (chart series, bar fills, stacked segments,
// labels, heroes) is set locally, so it must be re-applied on every theme or
// live/held change. MEM level label: warning amber, critical red, else muted.
static void setLevelLabelColor(int level) {
  if (!memLevelLabel) return;
  lv_color_t c = (level == 1 || level == 2) ? stateInk(level) : activePalette()->muted_fg;
  lv_obj_set_style_text_color(memLevelLabel, c, 0);
}

// Bar indicators (per-core cells, disk free space): blue primary normal, the
// state bar colour when that card is warning/critical live, and quiet zinc
// while frozen. Normal live removes the local override so the theme primary
// applies again.
static void applyBarFill(lv_obj_t *bar, int level) {
  if (!bar) return;
  if (uiFrozen) {
    lv_obj_set_style_bg_color(bar, quietPalette()->primary, LV_PART_INDICATOR);
  } else if (level == 1 || level == 2) {
    lv_obj_set_style_bg_color(bar, stateBarColor(level), LV_PART_INDICATOR);
  } else {
    lv_obj_remove_local_style_prop(bar, LV_STYLE_BG_COLOR, LV_PART_INDICATOR);
  }
}

// The header status label doubles as the solid amber HELD pill while frozen
// and returns to the plain muted label on recovery. Both are right-aligned to
// the same right edge (x=286): live at y=2, pill at y=1 with height 18.
static void styleStatusChip(bool frozen) {
  if (!statusLabel) return;
  if (frozen) {
    lv_obj_set_height(statusLabel, 18);
    lv_obj_set_style_radius(statusLabel, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(statusLabel, amberSolid(), 0);
    lv_obj_set_style_bg_opa(statusLabel, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(statusLabel, amberOn(), 0);
    lv_obj_set_style_pad_left(statusLabel, 8, 0);
    lv_obj_set_style_pad_right(statusLabel, 8, 0);
    lv_obj_set_style_pad_top(statusLabel, 2, 0);
    lv_obj_set_style_pad_bottom(statusLabel, 0, 0);
    lv_obj_align(statusLabel, LV_ALIGN_TOP_RIGHT, STATUS_RIGHT_OFS, STATUS_HELD_Y);
  } else {
    lv_obj_remove_local_style_prop(statusLabel, LV_STYLE_RADIUS, 0);
    lv_obj_remove_local_style_prop(statusLabel, LV_STYLE_BG_COLOR, 0);
    lv_obj_remove_local_style_prop(statusLabel, LV_STYLE_BG_OPA, 0);
    lv_obj_remove_local_style_prop(statusLabel, LV_STYLE_TEXT_COLOR, 0);
    lv_obj_remove_local_style_prop(statusLabel, LV_STYLE_PAD_LEFT, 0);
    lv_obj_remove_local_style_prop(statusLabel, LV_STYLE_PAD_RIGHT, 0);
    lv_obj_remove_local_style_prop(statusLabel, LV_STYLE_PAD_TOP, 0);
    lv_obj_remove_local_style_prop(statusLabel, LV_STYLE_PAD_BOTTOM, 0);
    lv_obj_remove_local_style_prop(statusLabel, LV_STYLE_HEIGHT, 0);
    lv_obj_align(statusLabel, LV_ALIGN_TOP_RIGHT, STATUS_RIGHT_OFS, STATUS_LIVE_Y);
  }
}

// One-shot 320 ms frame flash on entering frozen (online -> held only):
// opacity 0 -> cover, scale 1.012 -> 1.0, cubic-bezier(0.23, 1, 0.32, 1).
static void frameFlashExecCb(void *var, int32_t v) {
  lv_obj_t *o = (lv_obj_t *)var;
  if (!o) return;
  int32_t opa = (v * 255 + 500) / 1000;
  int32_t scale = 259 - (3 * v + 500) / 1000;  // 259 = 1.012, 256 = 1.0
  if (opa < 0) opa = 0;
  if (opa > 255) opa = 255;
  lv_obj_set_style_opa(o, (lv_opa_t)opa, 0);
  lv_obj_set_style_transform_scale(o, scale, 0);
}

static void resetFrameFlash(void) {
  if (!holdFrame) return;
  lv_anim_delete(holdFrame, frameFlashExecCb);
  lv_obj_set_style_opa(holdFrame, LV_OPA_COVER, 0);
  lv_obj_set_style_transform_scale(holdFrame, 256, 0);
}

static void startFrameFlash(void) {
  if (!holdFrame) return;
  lv_anim_delete(holdFrame, frameFlashExecCb);
  lv_obj_set_style_opa(holdFrame, LV_OPA_TRANSP, 0);
  lv_obj_set_style_transform_scale(holdFrame, 259, 0);
  lv_anim_t a;
  lv_anim_init(&a);
  lv_anim_set_var(&a, holdFrame);
  lv_anim_set_exec_cb(&a, frameFlashExecCb);
  lv_anim_set_values(&a, 0, 1000);
  lv_anim_set_duration(&a, 320);
  lv_anim_set_path_cb(&a, lv_anim_path_custom_bezier3);
  lv_anim_set_bezier3_param(&a, (int16_t)LV_BEZIER_VAL_FLOAT(0.23),
                            (int16_t)LV_BEZIER_VAL_FLOAT(1.0),
                            (int16_t)LV_BEZIER_VAL_FLOAT(0.32),
                            (int16_t)LV_BEZIER_VAL_FLOAT(1.0));
  lv_anim_start(&a);
}

// Theme button icon: a 10x10 half-filled circle, ring in primary-fg with the
// left half filled (the right half stays the button's primary background).
static void themeIconDrawCb(lv_event_t *e) {
  if (lv_event_get_code(e) != LV_EVENT_DRAW_MAIN) return;
  lv_obj_t *obj = lv_event_get_current_target_obj(e);
  lv_layer_t *layer = lv_event_get_layer(e);
  if (!obj || !layer) return;
  const lv_theme_shadcn_palette_t *pal = activePalette();
  lv_area_t c;
  lv_obj_get_coords(obj, &c);

  lv_draw_rect_dsc_t rd;
  lv_draw_rect_dsc_init(&rd);
  rd.base.layer = layer;
  rd.radius = LV_RADIUS_CIRCLE;
  rd.bg_color = pal->primary_fg;
  rd.bg_opa = LV_OPA_COVER;
  lv_draw_rect(layer, &rd, &c);

  rd.bg_color = pal->primary;
  rd.radius = 0;
  lv_area_t half = c;
  half.x1 = c.x1 + (c.x2 - c.x1 + 1) / 2;
  lv_draw_rect(layer, &rd, &half);

  rd.bg_opa = LV_OPA_TRANSP;
  rd.border_color = pal->primary_fg;
  rd.border_opa = LV_OPA_COVER;
  rd.border_width = 2;
  rd.radius = LV_RADIUS_CIRCLE;
  lv_draw_rect(layer, &rd, &c);
}

// Applies Flood's per-card state colours to every widget whose colour is set
// locally (not by the global theme): MEM segments, bar fills, heroes, DISK
// lines/caption and state words. Safe to call on each sample refresh and on
// theme/frozen transitions; it does not invalidate the sparklines.
static void applyCardToneStyles(void) {
  const lv_theme_shadcn_palette_t *pal = activePalette();

  // MEM stacked bar: blue ramp normal, state ramp live, quiet zinc held.
  for (int i = 0; i < 3; i++) {
    if (!memSeg[i]) continue;
    lv_color_t c;
    if (uiFrozen) {
      c = quietPalette()->chart[i];
    } else if (uiMemLevel == 1 || uiMemLevel == 2) {
      c = stateRampColor(uiMemLevel, i);
    } else {
      c = pal->chart[i];
    }
    lv_obj_set_style_bg_color(memSeg[i], c, 0);
  }

  // Bars: CPU cores follow the CPU state; the DISK free bar follows DISK.
  for (int i = 0; i < cmm::kMaxCores; i++) applyBarFill(coreBars[i], uiCpuLevel);
  applyBarFill(diskFreeBar, uiDiskLevel);

  // 24 px heroes: state ink live, value-dim held, foreground normal.
  lv_obj_t *heroes[2] = {cpuValueLabel, memValueLabel};
  int heroLevels[2] = {uiCpuLevel, (uiMemLevel == 1 || uiMemLevel == 2) ? uiMemLevel : 0};
  for (int i = 0; i < 2; i++) {
    if (!heroes[i]) continue;
    if (uiFrozen) {
      lv_obj_set_style_text_color(heroes[i], frozenValueDim(), 0);
    } else if (heroLevels[i] > 0) {
      lv_obj_set_style_text_color(heroes[i], stateInk(heroLevels[i]), 0);
    } else {
      lv_obj_remove_local_style_prop(heroes[i], LV_STYLE_TEXT_COLOR, 0);
    }
  }

  // DISK R/W lines: state ink live only; held returns to the card foreground.
  lv_obj_t *diskRates[2] = {diskValueLabel, diskWLabel};
  for (int i = 0; i < 2; i++) {
    if (!diskRates[i]) continue;
    if (!uiFrozen && uiDiskLevel > 0) {
      lv_obj_set_style_text_color(diskRates[i], stateInk(uiDiskLevel), 0);
    } else {
      lv_obj_remove_local_style_prop(diskRates[i], LV_STYLE_TEXT_COLOR, 0);
    }
  }

  // Free caption keeps its state hue while held (small label rule).
  if (diskFreeLabel) {
    if (uiDiskLevel > 0) {
      lv_obj_set_style_text_color(diskFreeLabel, stateInk(uiDiskLevel), 0);
    } else {
      lv_obj_remove_local_style_prop(diskFreeLabel, LV_STYLE_TEXT_COLOR, 0);
    }
  }

  // State words keep their hue while held; normal state hides them in the
  // update functions and leaves their local colour unused.
  if (cpuStateLabel && uiCpuLevel > 0) {
    lv_obj_set_style_text_color(cpuStateLabel, stateInk(uiCpuLevel), 0);
  }
  if (diskStateLabel && uiDiskLevel > 0) {
    lv_obj_set_style_text_color(diskStateLabel, stateInk(uiDiskLevel), 0);
  }
  setLevelLabelColor(uiMemLevel);
}

static void applyPaletteToWidgets(const lv_theme_shadcn_palette_t *pal) {
  // Sparklines read the active/quiet palette and the card state levels at draw
  // time; redraw them now so a theme or live/held change shows immediately.
  if (cpuChart) lv_obj_invalidate(cpuChart);
  if (memChart) lv_obj_invalidate(memChart);
  if (diskChart) lv_obj_invalidate(diskChart);
  if (netChart) lv_obj_invalidate(netChart);
  if (themeBtnIcon) lv_obj_invalidate(themeBtnIcon);
  if (memBar) lv_obj_set_style_bg_color(memBar, pal->muted, 0);
  applyCardToneStyles();
  if (holdFrame) lv_obj_set_style_border_color(holdFrame, amberSolid(), 0);
  styleStatusChip(uiFrozen);
}

// Applies the palette for themeLight and logs it. LVGL only, so runs on the loop task.
static void applyTheme(void) {
  const lv_theme_shadcn_palette_t *pal = activePalette();
  lv_theme_shadcn_set_palette(disp, pal);
  applyPaletteToWidgets(pal);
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

// Label spanning the card content width, text aligned to the right edge.
static lv_obj_t *makeRightLabel(lv_obj_t *parent, lv_theme_shadcn_text_t role, int y,
                                const char *text) {
  lv_obj_t *l = makeLabel(parent, role, 0, y, text);
  lv_obj_set_width(l, CARD_CONTENT_W);
  lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_RIGHT, 0);
  return l;
}

// Flat, borderless, unscrollable box for the memory stacked bar.
static lv_obj_t *makeFlatBox(lv_obj_t *parent, int x, int y, int w, int h, lv_color_t color,
                             int radius) {
  lv_obj_t *o = lv_obj_create(parent);
  lv_obj_set_pos(o, x, y);
  lv_obj_set_size(o, w, h);
  lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_pad_all(o, 0, 0);
  lv_obj_set_style_border_width(o, 0, 0);
  lv_obj_set_style_radius(o, radius, 0);
  lv_obj_set_style_bg_color(o, color, 0);
  return o;
}

static lv_obj_t *makeCard(lv_obj_t *scr, int x, int y, int w, int h) {
  lv_obj_t *card = lv_obj_create(scr);
  lv_theme_shadcn_set_surface(card, LV_THEME_SHADCN_SURFACE_CARD);
  lv_obj_set_pos(card, x, y);
  lv_obj_set_size(card, w, h);
  lv_obj_set_style_pad_all(card, CARD_PAD, 0);
  lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(card, LV_OBJ_FLAG_HIDDEN);  // hidden until online
  return card;
}

// Live Flood state for a chart's card: CPU/MEM/DISK follow their card state,
// NET is always normal. Zero while frozen so the quiet palette applies.
static int chartLevel(int id) {
  if (uiFrozen) return 0;
  switch (id) {
    case CHART_CPU:
      return uiCpuLevel;
    case CHART_MEM:
      return (uiMemLevel == 1 || uiMemLevel == 2) ? uiMemLevel : 0;
    case CHART_DISK:
      return uiDiskLevel;
    default:
      return 0;
  }
}

// Draws one sparkline: faint grid, then a 2 px line per series. The 300
// slots are mapped to the widget width so each pixel column holds 2-3
// contiguous slots and is drawn at their maximum; columns with no value are
// gaps (the line breaks), and a value with no adjacent predecessor (first
// value or after a gap) gets a 3x3 dot so single samples and zeros show.
static void sparkDrawCb(lv_event_t *e) {
  if (lv_event_get_code(e) != LV_EVENT_DRAW_MAIN) return;
  lv_obj_t *obj = lv_event_get_current_target_obj(e);
  lv_layer_t *layer = lv_event_get_layer(e);
  int id = (int)(intptr_t)lv_event_get_user_data(e);
  if (!obj || !layer || id < 0 || id >= CHART_COUNT) return;

  const lv_theme_shadcn_palette_t *pal = uiFrozen ? quietPalette() : activePalette();
  const int level = chartLevel(id);
  const int32_t *ser[2] = {NULL, NULL};
  int nSeries = 1;
  switch (id) {
    case CHART_CPU:
      ser[0] = hist[HIST_CPU];
      break;
    case CHART_MEM:
      ser[0] = hist[HIST_MEM];
      break;
    case CHART_DISK:
      ser[0] = hist[HIST_DISK_R];
      ser[1] = hist[HIST_DISK_W];
      nSeries = 2;
      break;
    default:
      ser[0] = hist[HIST_NET_RX];
      ser[1] = hist[HIST_NET_TX];
      nSeries = 2;
      break;
  }
  int32_t yMax = chartYMax[id];
  if (yMax <= 0) yMax = 1;

  lv_area_t coords;
  lv_obj_get_coords(obj, &coords);
  const int32_t top = coords.y1;
  const int32_t bottom = coords.y2;
  const int32_t span = bottom - top;
  const int32_t W = coords.x2 - coords.x1 + 1;
  if (W <= 0 || span < 0) return;
  const int32_t S = (int32_t)cmm::kHistorySlots;

  lv_draw_line_dsc_t gd;
  lv_draw_line_dsc_init(&gd);
  gd.base.layer = layer;
  gd.color = pal->border;
  gd.width = 1;
  gd.opa = LV_OPA_COVER;
  gd.round_start = 0;
  gd.round_end = 0;
  int32_t gy[3] = {top, top + span / 2, bottom};
  for (int g = 0; g < 3; g++) {
    gd.p1.x = coords.x1;
    gd.p1.y = gy[g];
    gd.p2.x = coords.x2;
    gd.p2.y = gy[g];
    lv_draw_line(layer, &gd);
  }

  for (int s = 0; s < nSeries; s++) {
    const int32_t *a = ser[s];
    if (!a) continue;
    lv_color_t color;
    if (uiFrozen) {
      color = pal->chart[s & 1];
    } else if (level > 0) {
      color = stateRampColor(level, s);
    } else {
      color = activePalette()->chart[s & 1];
    }
    lv_draw_line_dsc_t ld;
    lv_draw_line_dsc_init(&ld);
    ld.base.layer = layer;
    ld.color = color;
    ld.width = 2;
    ld.opa = LV_OPA_COVER;
    ld.round_start = 1;
    ld.round_end = 1;
    lv_draw_rect_dsc_t rd;
    lv_draw_rect_dsc_init(&rd);
    rd.base.layer = layer;
    rd.bg_color = color;
    rd.bg_opa = LV_OPA_COVER;
    rd.border_width = 0;
    rd.radius = 0;

    bool havePrev = false;
    int32_t prevX = 0;
    int32_t prevY = 0;
    for (int32_t x = 0; x < W; x++) {
      int32_t iStart = (int32_t)(((int64_t)x * S + (W - 1)) / W);
      int32_t iEnd = (int32_t)(((int64_t)(x + 1) * S + (W - 1)) / W) - 1;
      if (iStart < 0) iStart = 0;
      if (iEnd > S - 1) iEnd = S - 1;
      bool any = false;
      int32_t best = 0;
      for (int32_t i = iStart; i <= iEnd; i++) {
        int32_t v = a[i];
        if (v == LV_CHART_POINT_NONE) continue;
        if (!any || v > best) {
          best = v;
          any = true;
        }
      }
      if (!any) {
        havePrev = false;
        continue;
      }
      if (best < 0) best = 0;
      if (best > yMax) best = yMax;
      int32_t y = bottom - (int32_t)(((int64_t)best * span + yMax / 2) / yMax);
      if (y < top) y = top;
      if (y > bottom) y = bottom;
      int32_t absX = coords.x1 + x;
      if (havePrev && prevX == x - 1) {
        ld.p1.x = coords.x1 + prevX;
        ld.p1.y = prevY;
        ld.p2.x = absX;
        ld.p2.y = y;
        lv_draw_line(layer, &ld);
      } else {
        lv_area_t da;
        da.x1 = (absX - 1 < coords.x1) ? coords.x1 : absX - 1;
        da.x2 = (absX + 1 > coords.x2) ? coords.x2 : absX + 1;
        da.y1 = (y - 1 < top) ? top : y - 1;
        da.y2 = (y + 1 > bottom) ? bottom : y + 1;
        lv_draw_rect(layer, &rd, &da);
      }
      havePrev = true;
      prevX = x;
      prevY = y;
    }
  }
}

// A transparent, non-clickable sparkline object for one history chart.
static lv_obj_t *makeSpark(lv_obj_t *parent, int x, int y, int w, int h, int id) {
  lv_obj_t *o = lv_obj_create(parent);
  lv_theme_shadcn_set_surface(o, LV_THEME_SHADCN_SURFACE_TRANSPARENT);
  lv_obj_set_pos(o, x, y);
  lv_obj_set_size(o, w, h);
  lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(o, sparkDrawCb, LV_EVENT_DRAW_MAIN, (void *)(intptr_t)id);
  return o;
}

// Bar cells use the theme's bar styles (muted track, primary fill), so they
// restyle with the palette and need no per-object local style properties.
static lv_obj_t *makeBar(lv_obj_t *parent, int x, int y, int w, int h) {
  lv_obj_t *b = lv_bar_create(parent);
  lv_obj_set_pos(b, x, y);
  lv_obj_set_size(b, w, h);
  lv_bar_set_range(b, 0, 100);
  lv_bar_set_value(b, 0, LV_ANIM_OFF);
  lv_obj_remove_flag(b, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
  return b;
}

static lv_obj_t *makeCoreBar(lv_obj_t *parent, int i) {
  lv_obj_t *b = makeBar(parent, i * 14, 83, 12, 12);
  lv_bar_set_orientation(b, LV_BAR_ORIENTATION_VERTICAL);
  lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);
  return b;
}

static void buildUI(void) {
  const lv_theme_shadcn_palette_t *pal = activePalette();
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

  // Default role: Montserrat 14 in the theme foreground colour.
  makeLabel(header, LV_THEME_SHADCN_TEXT_DEFAULT, 8, 1, "macOS metrics");
  statusLabel = makeLabel(header, LV_THEME_SHADCN_TEXT_MUTED, 0, 0, "No data");
  lv_obj_align(statusLabel, LV_ALIGN_TOP_RIGHT, STATUS_RIGHT_OFS, STATUS_LIVE_Y);

  // Icon-only 20x20 theme button at (296, 0): a 10x10 half-filled circle.
  lv_obj_t *themeBtn = lv_button_create(header);
  lv_theme_shadcn_set_variant(themeBtn, LV_THEME_SHADCN_VARIANT_DEFAULT);
  lv_theme_shadcn_set_size(themeBtn, LV_THEME_SHADCN_SIZE_SM);
  lv_obj_set_pos(themeBtn, 296, 0);
  lv_obj_set_size(themeBtn, 20, 20);
  lv_obj_set_style_pad_all(themeBtn, 0, 0);
  lv_obj_set_style_radius(themeBtn, 6, 0);
  lv_obj_add_event_cb(themeBtn, themeBtnCb, LV_EVENT_CLICKED, NULL);
  themeBtnIcon = lv_obj_create(themeBtn);
  lv_theme_shadcn_set_surface(themeBtnIcon, LV_THEME_SHADCN_SURFACE_TRANSPARENT);
  lv_obj_set_size(themeBtnIcon, 10, 10);
  lv_obj_remove_flag(themeBtnIcon, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_remove_flag(themeBtnIcon, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(themeBtnIcon, themeIconDrawCb, LV_EVENT_DRAW_MAIN, NULL);

  // ---- CPU card (top-left)
  cpuCard = makeCard(scr, CARD_X1, CARD_TOP_Y, CARD_W, CARD_TOP_H);
  makeLabel(cpuCard, LV_THEME_SHADCN_TEXT_MUTED, 0, 0, "CPU");
  cpuStateLabel = makeRightLabel(cpuCard, LV_THEME_SHADCN_TEXT_MUTED, 0, "");
  lv_obj_add_flag(cpuStateLabel, LV_OBJ_FLAG_HIDDEN);
  cpuValueLabel = makeLabel(cpuCard, LV_THEME_SHADCN_TEXT_H1, 0, 13, "-");
  cpuChart = makeSpark(cpuCard, 0, 41, CARD_CONTENT_W, 36, CHART_CPU);
  for (int i = 0; i < cmm::kMaxCores; i++) coreBars[i] = makeCoreBar(cpuCard, i);

  // ---- MEM card (top-right)
  memCard = makeCard(scr, CARD_X2, CARD_TOP_Y, CARD_W, CARD_TOP_H);
  makeLabel(memCard, LV_THEME_SHADCN_TEXT_MUTED, 0, 0, "MEM");
  memValueLabel = makeLabel(memCard, LV_THEME_SHADCN_TEXT_H1, 0, 13, "-");
  memLevelLabel = makeRightLabel(memCard, LV_THEME_SHADCN_TEXT_MUTED, 19, "-");
  memChart = makeSpark(memCard, 0, 41, CARD_CONTENT_W, 28, CHART_MEM);
  memBar = makeFlatBox(memCard, 0, 74, CARD_CONTENT_W, 10, pal->muted, 2);
  for (int i = 0; i < 3; i++) {
    memSeg[i] = makeFlatBox(memBar, 0, 0, 0, 10, pal->chart[i], 0);
    lv_obj_add_flag(memSeg[i], LV_OBJ_FLAG_HIDDEN);
  }

  // ---- DISK card (bottom-left)
  diskCard = makeCard(scr, CARD_X1, CARD_BOT_Y, CARD_W, CARD_BOT_H);
  makeLabel(diskCard, LV_THEME_SHADCN_TEXT_MUTED, 0, 0, "DISK");
  diskStateLabel = makeRightLabel(diskCard, LV_THEME_SHADCN_TEXT_MUTED, 0, "");
  lv_obj_add_flag(diskStateLabel, LV_OBJ_FLAG_HIDDEN);
  diskValueLabel = makeLabel(diskCard, LV_THEME_SHADCN_TEXT_H4, 0, 12, "R -");
  diskWLabel = makeLabel(diskCard, LV_THEME_SHADCN_TEXT_SMALL, 0, 29, "W -");
  diskChart = makeSpark(diskCard, 0, 44, CARD_CONTENT_W, 24, CHART_DISK);
  diskFreeBar = makeBar(diskCard, 0, 71, CARD_CONTENT_W, 6);
  diskFreeLabel = makeLabel(diskCard, LV_THEME_SHADCN_TEXT_SMALL, 0, 78, "free -");

  // ---- NET card (bottom-right)
  netCard = makeCard(scr, CARD_X2, CARD_BOT_Y, CARD_W, CARD_BOT_H);
  makeLabel(netCard, LV_THEME_SHADCN_TEXT_MUTED, 0, 0, "NET");
  netValueLabel = makeLabel(netCard, LV_THEME_SHADCN_TEXT_H4, 0, 12, "RX -");
  netTxLabel = makeLabel(netCard, LV_THEME_SHADCN_TEXT_SMALL, 0, 29, "TX -");
  netChart = makeSpark(netCard, 0, 44, CARD_CONTENT_W, 34, CHART_NET);

  // Waiting overlay: covers the whole 2x2 card area, opaque CARD surface.
  offlinePanel = lv_obj_create(scr);
  lv_theme_shadcn_set_surface(offlinePanel, LV_THEME_SHADCN_SURFACE_CARD);
  lv_obj_set_pos(offlinePanel, CARD_X1, CARD_TOP_Y);
  lv_obj_set_size(offlinePanel, CARD_X2 + CARD_W - CARD_X1, CARD_BOT_Y + CARD_BOT_H - CARD_TOP_Y);
  lv_obj_set_style_pad_all(offlinePanel, 0, 0);
  lv_obj_remove_flag(offlinePanel, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_remove_flag(offlinePanel, LV_OBJ_FLAG_CLICKABLE);
  makeLabel(offlinePanel, LV_THEME_SHADCN_TEXT_H1, 14, 18, "Offline");
  offlineDetail = makeLabel(offlinePanel, LV_THEME_SHADCN_TEXT_DEFAULT, 14, 62,
                            "No samples yet. Waiting for the host.");
  lv_label_set_long_mode(offlineDetail, LV_LABEL_LONG_MODE_WRAP);
  lv_obj_set_width(offlineDetail, 284);
  offlineSeq = makeLabel(offlinePanel, LV_THEME_SHADCN_TEXT_MUTED, 14, 104, "");
  lv_obj_add_flag(offlineSeq, LV_OBJ_FLAG_HIDDEN);

  // Held/frozen frame: non-interactive amber outline around the 2x2 card area
  // (x=2..317, y=22..237), created last so it draws above the cards.
  holdFrame = lv_obj_create(scr);
  lv_theme_shadcn_set_surface(holdFrame, LV_THEME_SHADCN_SURFACE_TRANSPARENT);
  lv_obj_set_pos(holdFrame, 2, 22);
  lv_obj_set_size(holdFrame, 316, 216);
  lv_obj_remove_flag(holdFrame, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_remove_flag(holdFrame, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_pad_all(holdFrame, 0, 0);
  lv_obj_set_style_bg_opa(holdFrame, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(holdFrame, 2, 0);
  lv_obj_set_style_border_color(holdFrame, amberSolid(), 0);
  lv_obj_set_style_border_opa(holdFrame, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(holdFrame, 12, 0);
  lv_obj_set_style_shadow_width(holdFrame, 0, 0);
  lv_obj_set_style_outline_width(holdFrame, 0, 0);
  lv_obj_set_style_transform_pivot_x(holdFrame, lv_pct(50), 0);
  lv_obj_set_style_transform_pivot_y(holdFrame, lv_pct(50), 0);
  lv_obj_set_style_transform_scale(holdFrame, 256, 0);
  lv_obj_set_style_opa(holdFrame, LV_OPA_COVER, 0);
  lv_obj_add_flag(holdFrame, LV_OBJ_FLAG_HIDDEN);
}

// ---------------------------------------------------------------- metrics UI
// Formats a byte rate in SI units (1000-based), rounding half-up and carrying
// into the next unit at 1000: "0 B/s", "999 B/s", "1.2 KB/s", "3.4 MB/s",
// "1.0 GB/s", "1.0 TB/s". 999960 B/s -> "1.0 MB/s".
static void formatRate(char *out, size_t n, uint64_t bps) {
  if (bps < 1000ULL) {
    snprintf(out, n, "%llu B/s", (unsigned long long)bps);
    return;
  }
  static const char *const units[4] = {"KB/s", "MB/s", "GB/s", "TB/s"};
  uint64_t div = 1000ULL;
  int u = 0;
  while (u < 3 && bps >= div * 1000ULL) {
    div *= 1000ULL;
    u++;
  }
  uint64_t q = bps / div;
  uint64_t rem = bps % div;
  uint64_t tenths = q * 10ULL + (rem * 10ULL + div / 2ULL) / div;
  if (tenths >= 10000ULL && u < 3) {
    tenths /= 1000ULL;
    u++;
  }
  snprintf(out, n, "%llu.%llu %s", (unsigned long long)(tenths / 10ULL),
           (unsigned long long)(tenths % 10ULL), units[u]);
}

// Compact SI byte count for captions, rounded half-up with carry to the next
// unit: "0B", "512B", "1.2K", "12K", "123K", "1.2G", "9.0P". Values below 10
// in the chosen unit get one decimal, 10 and above are integers.
static void formatCompactBytes(char *out, size_t n, uint64_t v) {
  if (v < 1000ULL) {
    snprintf(out, n, "%lluB", (unsigned long long)v);
    return;
  }
  static const char units[5] = {'K', 'M', 'G', 'T', 'P'};
  uint64_t div = 1000ULL;
  int u = 0;
  while (u < 4 && v >= div * 1000ULL) {
    div *= 1000ULL;
    u++;
  }
  for (int guard = 0; guard < 5; guard++) {
    uint64_t q = v / div;
    uint64_t rem = v % div;
    if (q < 10ULL) {
      uint64_t tenths = q * 10ULL + (rem * 10ULL + div / 2ULL) / div;
      if (tenths < 100ULL) {
        snprintf(out, n, "%llu.%llu%c", (unsigned long long)(tenths / 10ULL),
                 (unsigned long long)(tenths % 10ULL), units[u]);
        return;
      }
    }
    uint64_t whole = q + (rem + div / 2ULL) / div;
    if (whole >= 1000ULL && u < 4) {
      div *= 1000ULL;
      u++;
      continue;
    }
    snprintf(out, n, "%llu%c", (unsigned long long)whole, units[u]);
    return;
  }
  snprintf(out, n, "%lluB", (unsigned long long)v);
}

static void formatRateOrDash(char *out, size_t n, bool avail, uint64_t v) {
  if (avail) {
    formatRate(out, n, v);
  } else {
    snprintf(out, n, "-");
  }
}

static void formatCompactOrDash(char *out, size_t n, bool avail, uint64_t v) {
  if (avail) {
    formatCompactBytes(out, n, v);
  } else {
    snprintf(out, n, "-");
  }
}

// Smallest value of {1,2,5} x 10^n that is >= mx, minimum 1000.
static uint64_t niceCeiling(uint64_t mx) {
  if (mx <= 1000ULL) return 1000ULL;
  uint64_t p = 1ULL;
  while (p <= mx / 10ULL) p *= 10ULL;
  uint64_t c1 = p;
  uint64_t c2 = p * 2ULL;
  uint64_t c5 = p * 5ULL;
  uint64_t c10 = p * 10ULL;
  if (c1 >= mx) return c1;
  if (c2 >= mx) return c2;
  if (c5 >= mx) return c5;
  return c10;
}

static bool allocHist(void) {
  bool ok = true;
  for (int i = 0; i < HIST_COUNT; i++) {
    hist[i] = (int32_t *)malloc(cmm::kHistorySlots * sizeof(int32_t));
    if (!hist[i]) {
      ok = false;
    } else {
      for (uint16_t j = 0; j < cmm::kHistorySlots; j++) hist[i][j] = LV_CHART_POINT_NONE;
    }
  }
  if (!ok) {
    for (int i = 0; i < HIST_COUNT; i++) {
      if (hist[i]) {
        free(hist[i]);
        hist[i] = NULL;
      }
    }
  }
  return ok;
}

static void updateCpuCard(const cmm::MetricsSample &s) {
  const uint32_t f = s.flags;
  char buf[32];
  int level = 0;
  if (f & cmm::kCpuTotal) {
    snprintf(buf, sizeof buf, "%u.%u%%", (unsigned)(s.cpu_total_x10 / 10),
             (unsigned)(s.cpu_total_x10 % 10));
    if (s.cpu_total_x10 >= 950) {
      level = 2;
    } else if (s.cpu_total_x10 >= 800) {
      level = 1;
    }
  } else {
    snprintf(buf, sizeof buf, "-");
  }
  lv_label_set_text(cpuValueLabel, buf);
  uiCpuLevel = level;
  if (cpuStateLabel) {
    if (level == 0) {
      lv_label_set_text(cpuStateLabel, "");
      lv_obj_add_flag(cpuStateLabel, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_label_set_text(cpuStateLabel, level == 1 ? "warning" : "critical");
      lv_obj_remove_flag(cpuStateLabel, LV_OBJ_FLAG_HIDDEN);
    }
  }

  // Per-core strip: single row of up to 32 cells. cellW = min(12, floor((144 -
  // (n-1)*2) / n)) so 10 cores give 12x12 cells 14 px apart and more cores
  // shrink to fit; unavailable cores are hidden, and a measured 0 shows only
  // the track.
  bool avail = ((f & cmm::kCpuCores) != 0) && s.core_count > 0;
  int n = (int)s.core_count;
  if (n > (int)cmm::kMaxCores) n = (int)cmm::kMaxCores;
  int cellW = 12;
  if (n > 0) {
    cellW = (CARD_CONTENT_W - (n - 1) * 2) / n;
    if (cellW > 12) cellW = 12;
    if (cellW < 1) cellW = 1;
  }
  for (int i = 0; i < (int)cmm::kMaxCores; i++) {
    lv_obj_t *bar = coreBars[i];
    if (!bar) continue;
    if (!avail || i >= n || s.cores[i] == cmm::kCoreUnavailable) {
      lv_obj_add_flag(bar, LV_OBJ_FLAG_HIDDEN);
      continue;
    }
    lv_obj_set_pos(bar, i * (cellW + 2), 83);
    lv_obj_set_size(bar, cellW, 12);
    lv_bar_set_value(bar, (int32_t)s.cores[i], LV_ANIM_OFF);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_HIDDEN);
  }
}

static void updateMemCard(const cmm::MetricsSample &s) {
  const uint32_t f = s.flags;
  char buf[32];

  if (f & cmm::kMemPct) {
    snprintf(buf, sizeof buf, "%u%%", (unsigned)s.mem_pct);
  } else {
    snprintf(buf, sizeof buf, "-");
  }
  lv_label_set_text(memValueLabel, buf);

  int level = -1;
  if (f & cmm::kMemLevel) {
    if (s.mem_level == 0) {
      snprintf(buf, sizeof buf, "normal");
      level = 0;
    } else if (s.mem_level == 1) {
      snprintf(buf, sizeof buf, "warning");
      level = 1;
    } else if (s.mem_level == 2) {
      snprintf(buf, sizeof buf, "critical");
      level = 2;
    } else {
      snprintf(buf, sizeof buf, "-");
    }
  } else {
    snprintf(buf, sizeof buf, "-");
  }
  lv_label_set_text(memLevelLabel, buf);
  uiMemLevel = level;

  bool appOk = (f & cmm::kMemApp) != 0;
  bool wiredOk = (f & cmm::kMemWired) != 0;
  bool compOk = (f & cmm::kMemCompressed) != 0;

  // Stacked bar: available fields only, normalized by their sum; a missing
  // field or all-zero sum leaves the bar empty.
  uint64_t vals[3] = {s.mem_app, s.mem_wired, s.mem_compressed};
  bool av[3] = {appOk, wiredOk, compOk};
  uint64_t sum = 0;
  for (int i = 0; i < 3; i++) {
    if (av[i]) sum += vals[i];
  }
  uint64_t acc = 0;
  int prevX = 0;
  for (int i = 0; i < 3; i++) {
    int endX = prevX;
    if (av[i] && sum > 0) {
      acc += vals[i];
      endX = (int)((acc * (uint64_t)CARD_CONTENT_W) / sum);
    }
    int w = endX - prevX;
    if (w > 0) {
      lv_obj_set_pos(memSeg[i], prevX, 0);
      lv_obj_set_width(memSeg[i], w);
      lv_obj_remove_flag(memSeg[i], LV_OBJ_FLAG_HIDDEN);
      prevX = endX;
    } else {
      lv_obj_add_flag(memSeg[i], LV_OBJ_FLAG_HIDDEN);
    }
  }
}

static void updateDiskCard(const cmm::MetricsSample &s) {
  const uint32_t f = s.flags;
  char buf[72], a[24], b[24];

  bool rOk = (f & cmm::kDiskR) != 0;
  bool wOk = (f & cmm::kDiskW) != 0;
  formatRateOrDash(a, sizeof a, rOk, s.disk_r);
  snprintf(buf, sizeof buf, "R %s", a);
  lv_label_set_text(diskValueLabel, buf);
  formatRateOrDash(b, sizeof b, wOk, s.disk_w);
  snprintf(buf, sizeof buf, "W %s", b);
  lv_label_set_text(diskWLabel, buf);

  bool freeOk = (f & cmm::kDiskFree) != 0;
  bool totOk = (f & cmm::kDiskTotal) != 0;
  int level = 0;
  uint32_t pct = 0;
  if (freeOk && totOk && s.disk_total > 0) {
    // Flood thresholds: free < 5% critical, < 10% warning (exact fractions).
    if (s.disk_free * 20ULL < s.disk_total) {
      level = 2;
    } else if (s.disk_free * 10ULL < s.disk_total) {
      level = 1;
    }
    if (s.disk_free >= s.disk_total) {
      pct = 100;
    } else {
      pct = (uint32_t)((s.disk_free * 100ULL) / s.disk_total);
    }
    if (pct > 100) pct = 100;
  }
  uiDiskLevel = level;
  if (diskStateLabel) {
    if (level == 0) {
      lv_label_set_text(diskStateLabel, "");
      lv_obj_add_flag(diskStateLabel, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_label_set_text(diskStateLabel, level == 1 ? "warning" : "critical");
      lv_obj_remove_flag(diskStateLabel, LV_OBJ_FLAG_HIDDEN);
    }
  }
  lv_bar_set_value(diskFreeBar, (int32_t)pct, LV_ANIM_OFF);

  if (totOk && s.disk_total > 0) {
    formatCompactOrDash(a, sizeof a, freeOk, s.disk_free);
    formatCompactBytes(b, sizeof b, s.disk_total);
    snprintf(buf, sizeof buf, "free %s of %s", a, b);
  } else if (freeOk) {
    formatCompactBytes(a, sizeof a, s.disk_free);
    snprintf(buf, sizeof buf, "free %s", a);
  } else {
    snprintf(buf, sizeof buf, "free -");
  }
  lv_label_set_text(diskFreeLabel, buf);
}

static void updateNetCard(const cmm::MetricsSample &s) {
  const uint32_t f = s.flags;
  char buf[72], a[24], b[24];

  bool rxOk = (f & cmm::kNetRx) != 0;
  bool txOk = (f & cmm::kNetTx) != 0;
  formatRateOrDash(a, sizeof a, rxOk, s.net_rx);
  snprintf(buf, sizeof buf, "RX %s", a);
  lv_label_set_text(netValueLabel, buf);
  formatRateOrDash(b, sizeof b, txOk, s.net_tx);
  snprintf(buf, sizeof buf, "TX %s", b);
  lv_label_set_text(netTxLabel, buf);
}

static void updateOverviewLabels(const cmm::MetricsSample &s) {
  updateCpuCard(s);
  updateMemCard(s);
  updateDiskCard(s);
  updateNetCard(s);
  applyCardToneStyles();
}

// Refills all 6 external 300-point arrays from the last 5 minutes of the
// history ring (index 0 oldest, 299 newest), computes the adaptive DISK/NET
// ceilings and ranges, and refreshes every chart. The ceilings scale the
// charts only; nothing on screen shows a scale label.
static void fillHistoryCharts(uint32_t now) {
  for (int i = 0; i < (int)cmm::kHistorySlots; i++) {
    const cmm::MetricsSample *p = store.slot_at_offset(now, (uint16_t)((int)cmm::kHistorySlots - 1 - i));
    if (hist[HIST_CPU]) {
      hist[HIST_CPU][i] =
          (p && (p->flags & cmm::kCpuTotal)) ? (int32_t)p->cpu_total_x10 : LV_CHART_POINT_NONE;
    }
    if (hist[HIST_MEM]) {
      hist[HIST_MEM][i] =
          (p && (p->flags & cmm::kMemPct)) ? (int32_t)p->mem_pct : LV_CHART_POINT_NONE;
    }
  }

  uint64_t diskMax = 0, netMax = 0;
  bool anyDisk = false, anyNet = false;
  for (int i = 0; i < (int)cmm::kHistorySlots; i++) {
    const cmm::MetricsSample *p = store.slot_at_offset(now, (uint16_t)((int)cmm::kHistorySlots - 1 - i));
    if (!p) continue;
    if (p->flags & cmm::kDiskR) {
      anyDisk = true;
      if (p->disk_r > diskMax) diskMax = p->disk_r;
    }
    if (p->flags & cmm::kDiskW) {
      anyDisk = true;
      if (p->disk_w > diskMax) diskMax = p->disk_w;
    }
    if (p->flags & cmm::kNetRx) {
      anyNet = true;
      if (p->net_rx > netMax) netMax = p->net_rx;
    }
    if (p->flags & cmm::kNetTx) {
      anyNet = true;
      if (p->net_tx > netMax) netMax = p->net_tx;
    }
  }

  uint64_t diskCeil = anyDisk ? niceCeiling(diskMax) : 1000ULL;
  uint64_t netCeil = anyNet ? niceCeiling(netMax) : 1000ULL;
  uint32_t diskFactor = (diskCeil > 1000000000ULL) ? 1000u : 1u;
  uint32_t netFactor = (netCeil > 1000000000ULL) ? 1000u : 1u;

  for (int i = 0; i < (int)cmm::kHistorySlots; i++) {
    const cmm::MetricsSample *p = store.slot_at_offset(now, (uint16_t)((int)cmm::kHistorySlots - 1 - i));
    if (hist[HIST_DISK_R]) {
      hist[HIST_DISK_R][i] = (p && (p->flags & cmm::kDiskR))
                                 ? (int32_t)(p->disk_r / diskFactor)
                                 : LV_CHART_POINT_NONE;
    }
    if (hist[HIST_DISK_W]) {
      hist[HIST_DISK_W][i] = (p && (p->flags & cmm::kDiskW))
                                 ? (int32_t)(p->disk_w / diskFactor)
                                 : LV_CHART_POINT_NONE;
    }
    if (hist[HIST_NET_RX]) {
      hist[HIST_NET_RX][i] = (p && (p->flags & cmm::kNetRx))
                                 ? (int32_t)(p->net_rx / netFactor)
                                 : LV_CHART_POINT_NONE;
    }
    if (hist[HIST_NET_TX]) {
      hist[HIST_NET_TX][i] = (p && (p->flags & cmm::kNetTx))
                                 ? (int32_t)(p->net_tx / netFactor)
                                 : LV_CHART_POINT_NONE;
    }
  }

  chartYMax[CHART_DISK] = (int32_t)(diskCeil / diskFactor);
  chartYMax[CHART_NET] = (int32_t)(netCeil / netFactor);

  if (cpuChart) lv_obj_invalidate(cpuChart);
  if (memChart) lv_obj_invalidate(memChart);
  if (diskChart) lv_obj_invalidate(diskChart);
  if (netChart) lv_obj_invalidate(netChart);
}

// Prototype ageLabel(): seconds under 100 s, minutes under 6000 s, else hours.
static void formatAgeLabel(char *out, size_t n, uint32_t s) {
  if (s < 100) {
    snprintf(out, n, "%lus", (unsigned long)s);
  } else if (s < 6000) {
    snprintf(out, n, "%lum", (unsigned long)(s / 60));
  } else {
    snprintf(out, n, "%luh", (unsigned long)(s / 3600));
  }
}

// Refreshes the metrics screen at most every 250 ms: computes the receiver
// state (0 waiting, 1 online, 2 held/frozen) and updates labels and charts
// only when a sample, state, theme or displayed age second changes.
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

  bool stateChanged = (state != uiState);
  bool acceptedChanged = (accepted != uiAccepted);
  bool themeChanged = pendingTheme || uiDirty;
  int prevState = uiState;

  if (stateChanged) {
    if (state == 1) {
      Serial.println("metrics: online");
    } else if (state == 2) {
      Serial.printf("metrics: held (%lu ms)\n", (unsigned long)age);
    }
  }
  uiState = state;
  uiAccepted = accepted;
  uiHasSeq = hasSeq;
  uiSeq = seq;
  uiAgeS = ageS;
  uiDirty = false;
  pendingTheme = false;

  if (state == 2) {
    char ageTxt[16], chip[32];
    formatAgeLabel(ageTxt, sizeof ageTxt, ageS);
    snprintf(chip, sizeof chip, "HELD \xE2\x80\xA2 %s", ageTxt);
    lv_label_set_text(statusLabel, chip);
  } else {
    lv_label_set_text(statusLabel, state == 1 ? "Online" : "No data");
  }
  if (state == 0) {
    lv_obj_add_flag(cpuCard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(memCard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(diskCard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(netCard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(offlinePanel, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_remove_flag(cpuCard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(memCard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(diskCard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(netCard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(offlinePanel, LV_OBJ_FLAG_HIDDEN);
  }

  bool frozen = (state == 2);
  if (frozen != uiFrozen) {
    uiFrozen = frozen;
    if (frozen) {
      if (holdFrame) lv_obj_remove_flag(holdFrame, LV_OBJ_FLAG_HIDDEN);
      // One-shot flash only when entering from online, never on age ticks.
      if (prevState == 1) {
        startFrameFlash();
      } else {
        resetFrameFlash();
      }
    } else {
      resetFrameFlash();
      if (holdFrame) lv_obj_add_flag(holdFrame, LV_OBJ_FLAG_HIDDEN);
    }
    applyPaletteToWidgets(activePalette());
  }

  updateOverviewLabels(s);
  if (state == 1 && (stateChanged || acceptedChanged || themeChanged)) {
    fillHistoryCharts(now);
  }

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

// Shared by port 80 (WebServer) and port 81 (keep-alive listener): validates
// and stores one metrics body, updates lastRaw and the counters, writes the
// JSON reply into resp (at least 160 bytes) and returns the HTTP status.
static int processMetricsBody(const char *body, size_t len, bool overflow, char *resp,
                              size_t respCap) {
  if (overflow) {
    store.note_reject(cmm::ParseResult::BodyTooLarge);
    snprintf(resp, respCap, "{\"ok\":false,\"err\":\"%s\"}",
             cmm::parse_result_error(cmm::ParseResult::BodyTooLarge));
    return 413;
  }

  cmm::MetricsSample sample;
  cmm::ParseResult r = cmm::parse_metrics(body, len, sample);
  if (r == cmm::ParseResult::Ok) {
    store.accept(millis(), sample);
    memcpy(lastRaw, body, len);
    lastRaw[len] = '\0';
    lastRawLen = len;
    lastRawValid = true;
    snprintf(resp, respCap, "{\"ok\":true}");
    return 200;
  }
  store.note_reject(r);
  snprintf(resp, respCap, "{\"ok\":false,\"err\":\"%s\"}", cmm::parse_result_error(r));
  return cmm::parse_result_status(r);
}

static void handleMetrics(void) {
  char resp[160];
  int status = processMetricsBody(bodyBuf, bodyLen, bodyOverflow, resp, sizeof resp);
  bodyLen = 0;
  bodyOverflow = false;
  server.send(status, "application/json", resp);
}

// ---------------------------------------------------------------- port 81 keep-alive
// Non-blocking HTTP/1.1 listener serving only POST /metrics, so the collector
// can reuse one TCP connection at 1 Hz instead of opening a new one per sample.
// Up to 4 clients, one request in flight per connection (no pipelining); idle
// connections are closed after 10 s. HTTP/1.1 connections persist unless the
// request asks for close; HTTP/1.0, framing errors, oversize bodies, other
// paths and non-POST requests close after the reply. Requests other than POST
// /metrics get 404 text "not found"; malformed framing gets 400 text "bad
// request". Port 80 above is unchanged.
static KaClient *kaClients = NULL;  // 4 fixed slots, allocated once in kaInit()
static int kaListenFd = -1;
static uint32_t kaNextOpenTry = 0;

static void kaClose(KaClient &c) {
  if (c.fd >= 0) lwip_close(c.fd);
  c.fd = -1;
  c.state = KA_FREE;
  c.keepAlive = false;
  c.len = 0;
  c.bodyLen = 0;
  c.respLen = 0;
  c.respSent = 0;
}

// Builds one complete HTTP response in c.resp and moves to KA_SEND.
static void kaRespond(KaClient &c, int status, const char *reason, const char *contentType,
                      const char *body, bool keepAlive) {
  c.keepAlive = keepAlive;
  int n = snprintf(c.resp, sizeof c.resp,
                   "HTTP/1.1 %d %s\r\n"
                   "Content-Type: %s\r\n"
                   "Content-Length: %u\r\n"
                   "Connection: %s\r\n"
                   "\r\n"
                   "%s",
                   status, reason, contentType, (unsigned)strlen(body),
                   keepAlive ? "keep-alive" : "close", body);
  if (n < 0) n = 0;
  if ((size_t)n >= sizeof c.resp) n = (int)sizeof c.resp - 1;
  c.respLen = (uint16_t)n;
  c.respSent = 0;
  c.state = KA_SEND;
}

static bool kaCaseEq(const char *a, const char *b) {
  while (*a && *b) {
    char x = *a++;
    char y = *b++;
    if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
    if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
    if (x != y) return false;
  }
  return *a == '\0' && *b == '\0';
}

// Whether a comma-separated header value contains a token, case-insensitive.
static bool kaHasToken(const char *val, const char *tok) {
  size_t tl = strlen(tok);
  const char *p = val;
  while (*p) {
    while (*p == ' ' || *p == '\t' || *p == ',') p++;
    const char *s = p;
    while (*p && *p != ',') p++;
    size_t n = (size_t)(p - s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
    if (n == tl) {
      bool same = true;
      for (size_t i = 0; i < n; i++) {
        char x = s[i];
        char y = tok[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) {
          same = false;
          break;
        }
      }
      if (same) return true;
    }
  }
  return false;
}

// Parses a Content-Length value. Returns false for non-digit input; values
// above the body limit saturate at kMaxBody + 1 so they are rejected as 413.
static bool kaParseLen(const char *s, size_t *out) {
  if (*s == '\0') return false;
  size_t v = 0;
  for (; *s; s++) {
    if (*s < '0' || *s > '9') return false;
    if (v <= cmm::kMaxBody) {
      v = v * 10 + (size_t)(*s - '0');
      if (v > cmm::kMaxBody) v = cmm::kMaxBody + 1;
    }
  }
  *out = v;
  return true;
}

static void kaBadRequest(KaClient &c, int status) {
  if (status == 413) {
    char json[160];
    processMetricsBody("", 0, true, json, sizeof json);
    kaRespond(c, 413, "Payload Too Large", "application/json", json, false);
  } else if (status == 404) {
    kaRespond(c, 404, "Not Found", "text/plain", "not found", false);
  } else {
    kaRespond(c, 400, "Bad Request", "text/plain", "bad request", false);
  }
}

static void kaFinishRequest(KaClient &c) {
  char json[160];
  int status = processMetricsBody(c.buf, c.len, false, json, sizeof json);
  const char *reason = status == 200 ? "OK" : (status == 413 ? "Payload Too Large" : "Bad Request");
  kaRespond(c, status, reason, "application/json", json, c.keepAlive);
}

// Parses the complete header block in c.buf (ending at hdrEnd), then either
// moves the request body to the front of c.buf and enters KA_BODY, finishes an
// empty/already-complete body, or builds a 400/404/413 reply.
static void kaParseHeaders(KaClient &c, char *hdrEnd, uint32_t now) {
  size_t headerLen = (size_t)(hdrEnd - c.buf) + 4;
  size_t leftover = (size_t)c.len - headerLen;

  char *lineEnd = strstr(c.buf, "\r\n");
  if (!lineEnd) {
    kaBadRequest(c, 400);
    return;
  }
  *lineEnd = '\0';
  char *sp1 = strchr(c.buf, ' ');
  if (!sp1) {
    kaBadRequest(c, 400);
    return;
  }
  *sp1++ = '\0';
  char *sp2 = strchr(sp1, ' ');
  if (!sp2) {
    kaBadRequest(c, 400);
    return;
  }
  *sp2++ = '\0';
  const char *method = c.buf;
  const char *path = sp1;
  const char *version = sp2;
  bool http11 = strcmp(version, "HTTP/1.1") == 0;
  bool http10 = strcmp(version, "HTTP/1.0") == 0;
  if (!http11 && !http10) {
    kaBadRequest(c, 400);
    return;
  }

  // hdrEnd points at the CRLF ending the last header line (and starting the
  // "\r\n\r\n" delimiter), so it must stay intact until that line is parsed.
  char *p = lineEnd + 2;
  bool connClose = false;
  bool haveLen = false;
  size_t contentLength = 0;
  bool bad = false;
  while (p < hdrEnd) {
    char *eol = strstr(p, "\r\n");
    if (!eol || eol > hdrEnd) {
      bad = true;
      break;
    }
    *eol = '\0';
    char *colon = strchr(p, ':');
    if (!colon) {
      bad = true;
      break;
    }
    *colon = '\0';
    char *val = colon + 1;
    while (*val == ' ' || *val == '\t') val++;
    size_t vl = strlen(val);
    while (vl > 0 && (val[vl - 1] == ' ' || val[vl - 1] == '\t')) val[--vl] = '\0';
    if (kaCaseEq(p, "Connection")) {
      if (kaHasToken(val, "close")) connClose = true;
    } else if (kaCaseEq(p, "Content-Length")) {
      if (haveLen || !kaParseLen(val, &contentLength)) {
        bad = true;
        break;
      }
      haveLen = true;
    } else if (kaCaseEq(p, "Transfer-Encoding")) {
      bad = true;  // chunked bodies are not supported
      break;
    }
    p = eol + 2;
  }
  if (bad) {
    kaBadRequest(c, 400);
    return;
  }

  // Only POST /metrics is served here; anything else gets 404 and closes, so
  // no unknown request body has to be drained.
  if (strcmp(method, "POST") != 0 || strcmp(path, "/metrics") != 0) {
    kaBadRequest(c, 404);
    return;
  }

  // HTTP/1.0 closes by default; HTTP/1.1 persists unless the client asked close.
  bool keep = http11 && !connClose;

  if (haveLen && contentLength > cmm::kMaxBody) {
    kaBadRequest(c, 413);
    return;
  }
  size_t target = haveLen ? contentLength : 0;

  size_t take = leftover < target ? leftover : target;
  if (take > 0) memmove(c.buf, c.buf + headerLen, take);
  c.len = (uint16_t)take;
  if (leftover > target) keep = false;  // pipelined extra bytes: close after the reply
  c.bodyLen = (uint16_t)target;
  c.keepAlive = keep;
  c.lastActive = now;
  if (c.len == c.bodyLen) {
    kaFinishRequest(c);
  } else {
    c.state = KA_BODY;
  }
}

// Advances one client without waiting for socket readiness.
static void kaStep(KaClient &c, uint32_t now) {
  if (c.fd < 0) return;
  if ((uint32_t)(now - c.lastActive) >= KA_IDLE_MS) {
    kaClose(c);
    return;
  }

  if (c.state == KA_HEADER) {
    for (;;) {
      size_t room = (size_t)(KA_HDR_MAX - 1) - c.len;
      if (room == 0) {
        kaBadRequest(c, 400);  // header over the 1 KiB bound
        return;
      }
      ssize_t n = recv(c.fd, c.buf + c.len, room, MSG_DONTWAIT);
      if (n > 0) {
        c.len += (uint16_t)n;
        c.buf[c.len] = '\0';
        c.lastActive = now;
        char *end = strstr(c.buf, "\r\n\r\n");
        if (end) {
          kaParseHeaders(c, end, now);
          return;
        }
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
      kaClose(c);  // peer closed or socket error
      return;
    }
  }

  if (c.state == KA_BODY) {
    for (;;) {
      if (c.len >= c.bodyLen) break;
      size_t room = (size_t)c.bodyLen - c.len;
      ssize_t n = recv(c.fd, c.buf + c.len, room, MSG_DONTWAIT);
      if (n > 0) {
        c.len += (uint16_t)n;
        c.lastActive = now;
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
      kaClose(c);
      return;
    }
    kaFinishRequest(c);
    return;
  }

  if (c.state == KA_SEND) {
    while (c.respSent < c.respLen) {
      ssize_t n = send(c.fd, c.resp + c.respSent, c.respLen - c.respSent, MSG_DONTWAIT);
      if (n > 0) {
        c.respSent += (uint16_t)n;
        c.lastActive = now;
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
      kaClose(c);
      return;
    }
    if (!c.keepAlive) {
      kaClose(c);
      return;
    }
    // Ready for the next request on the same connection.
    c.state = KA_HEADER;
    c.len = 0;
    c.buf[0] = '\0';
    c.bodyLen = 0;
    c.respLen = 0;
    c.respSent = 0;
    c.lastActive = now;
  }
}

static bool kaListenOpen(void) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return false;
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(KA_PORT);
  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
    lwip_close(fd);
    return false;
  }
  if (listen(fd, KA_MAX_CLIENTS) < 0) {
    lwip_close(fd);
    return false;
  }
  fcntl(fd, F_SETFL, O_NONBLOCK);
  kaListenFd = fd;
  return true;
}

// Accepts pending connections (never blocks), reopens the listener if it was
// lost, and advances every client state machine.
static void kaService(void) {
  if (!kaClients) return;
  uint32_t now = millis();
  if (kaListenFd < 0) {
    if ((int32_t)(now - kaNextOpenTry) >= 0) {
      kaNextOpenTry = now + 2000;
      kaListenOpen();
    }
  } else {
    for (;;) {
      struct sockaddr_in from;
      socklen_t flen = sizeof from;
      int fd = accept(kaListenFd, (struct sockaddr *)&from, &flen);
      if (fd < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EMFILE && errno != ENFILE) {
          // Listener unusable (for example after a network restart): reopen later.
          lwip_close(kaListenFd);
          kaListenFd = -1;
          kaNextOpenTry = now + 2000;
        }
        break;
      }
      int slot = -1;
      for (int i = 0; i < KA_MAX_CLIENTS; i++) {
        if (kaClients[i].fd < 0) {
          slot = i;
          break;
        }
      }
      if (slot < 0) {
        lwip_close(fd);  // all four slots busy: refuse the extra connection
        continue;
      }
      fcntl(fd, F_SETFL, O_NONBLOCK);
      KaClient &c = kaClients[slot];
      c.fd = fd;
      c.state = KA_HEADER;
      c.keepAlive = false;
      c.lastActive = now;
      c.len = 0;
      c.bodyLen = 0;
      c.respLen = 0;
      c.respSent = 0;
      c.buf[0] = '\0';
    }
  }
  for (int i = 0; i < KA_MAX_CLIENTS; i++) kaStep(kaClients[i], now);
}

static void kaInit(void) {
  // The 4 client slots (~5.4 KiB) are allocated once here rather than in
  // .bss, which is already tight on this no-PSRAM board.
  kaClients = (KaClient *)malloc(sizeof(KaClient) * KA_MAX_CLIENTS);
  if (!kaClients) {
    Serial.println("port 81: out of memory");
    return;
  }
  for (int i = 0; i < KA_MAX_CLIENTS; i++) {
    kaClients[i].fd = -1;
    kaClients[i].state = KA_FREE;
  }
  if (kaListenOpen()) {
    Serial.println("port 81: keep-alive /metrics");
  } else {
    kaNextOpenTry = millis() + 2000;
    Serial.println("port 81: listen failed, retrying");
  }
}

// ---------------------------------------------------------------- /screen.bmp
static void putLE(uint8_t *p, uint32_t v, int bytes) {
  for (int i = 0; i < bytes; i++) p[i] = v >> (8 * i);
}

// The readback is streamed from loop() in small chunks instead of blocking the
// HTTP handler for the whole frame, so POST /metrics and the other endpoints
// keep being served during a transfer. NetworkClient copies share the socket
// handle, so the copy keeps the connection open after the handler returns and
// WebServer goes back to accepting new clients.
#define SCREEN_LINE_BYTES (SCREEN_W * 3)  // 960, already a multiple of 4
#define SCREEN_CHUNK_LINES 4              // lines converted and queued per chunk

static NetworkClient screenClient;  // copied from server.client(), keeps the socket alive
static bool screenActive = false;
static int screenNextY = 0;
// Pending chunk: up to SCREEN_CHUNK_LINES converted lines waiting for socket
// space. Sends use a non-blocking send(MSG_DONTWAIT) on the client's socket
// rather than NetworkClient::write(), which waits in select() for up to 1 s per
// retry when the lwIP send buffer is full. Nothing in this path waits: a slow
// or stalled client only leaves bytes pending, and loop() tries again on its
// next iteration, so POSTs and other endpoints are never held up.
static uint8_t screenChunk[SCREEN_CHUNK_LINES * SCREEN_LINE_BYTES];
static size_t screenChunkLen = 0;   // valid bytes in screenChunk
static size_t screenChunkSent = 0;  // bytes already accepted by the socket

// Ends the current readback, if any, and closes its connection.
static void screenStop(void) {
  if (!screenActive) return;
  screenActive = false;
  screenChunkLen = 0;
  screenChunkSent = 0;
  screenClient.stop();
  screenClient = NetworkClient();
}

// Pushes pending bytes to the socket without waiting. Returns true when the
// chunk is fully sent, false when the socket accepted nothing (EAGAIN) or the
// stream was stopped.
static bool screenFlushChunk(int fd) {
  while (screenChunkSent < screenChunkLen) {
    ssize_t n = send(fd, screenChunk + screenChunkSent, screenChunkLen - screenChunkSent,
                     MSG_DONTWAIT);
    if (n > 0) {
      screenChunkSent += (size_t)n;
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return false;
    screenStop();  // hard socket error or closed peer
    return false;
  }
  return true;
}

// One non-blocking step, bottom line first, with R and B swapped in place (BMP
// stores BGR): send pending bytes, and only once the chunk is empty read the
// next SCREEN_CHUNK_LINES lines and try to send them right away. When the last
// chunk is out the response is complete and the client is closed.
static void screenStep(void) {
  if (!screenActive) return;
  int fd = screenClient.fd();
  if (fd < 0 || !screenClient.connected()) {
    screenStop();
    return;
  }
  if (!screenFlushChunk(fd)) return;  // still pending, or stopped
  screenChunkLen = 0;
  screenChunkSent = 0;
  if (screenNextY < 0) {  // last chunk fully sent
    screenStop();
    return;
  }

  int lines = 0;
  while (lines < SCREEN_CHUNK_LINES && screenNextY >= 0) {
    uint8_t *dst = screenChunk + (size_t)lines * SCREEN_LINE_BYTES;
    tft.readRectRGB(0, screenNextY, SCREEN_W, 1, dst);
    for (int x = 0; x < SCREEN_W; x++) {
      uint8_t r = dst[x * 3];
      dst[x * 3] = dst[x * 3 + 2];
      dst[x * 3 + 2] = r;
    }
    screenNextY--;
    lines++;
  }
  screenChunkLen = (size_t)lines * SCREEN_LINE_BYTES;

  if (screenFlushChunk(fd) && screenNextY < 0) screenStop();
}

// Sends the response and the 54-byte BMP header, then hands the socket to
// screenStep(); the pixel data is read from the display by loop().
static void handleScreen(void) {
  screenStop();  // a new request replaces a stream still running

  const uint32_t pixelBytes = SCREEN_LINE_BYTES * SCREEN_H;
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

  screenClient = server.client();
  screenNextY = SCREEN_H - 1;
  screenActive = true;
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
    Serial.printf("mDNS: %s.local\n", HOSTNAME);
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
  lv_theme_shadcn_palette_make(&palDark, LV_THEME_SHADCN_BASE_ZINC,
                               LV_THEME_SHADCN_ACCENT_BLUE, true);
  lv_theme_shadcn_palette_make(&palLight, LV_THEME_SHADCN_BASE_ZINC,
                               LV_THEME_SHADCN_ACCENT_BLUE, false);
  // Quiet (Dusk) copies: same palette with only the chart series and primary
  // replaced by zinc tones, used inside cards while frozen.
  palQuietDark = palDark;
  palQuietDark.chart[0] = lv_color_hex(0xa1a1aa);
  palQuietDark.chart[1] = lv_color_hex(0x71717b);
  palQuietDark.chart[2] = lv_color_hex(0x52525c);
  palQuietDark.primary = lv_color_hex(0x52525c);
  palQuietLight = palLight;
  palQuietLight.chart[0] = lv_color_hex(0x71717b);
  palQuietLight.chart[1] = lv_color_hex(0x52525c);
  palQuietLight.chart[2] = lv_color_hex(0x3f3f46);
  palQuietLight.primary = lv_color_hex(0x71717b);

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
  lv_theme_t *th =
      lv_theme_shadcn_init(disp, activePalette(), &fonts, LV_THEME_SHADCN_FLAG_COMPACT);
  if (th == NULL) Serial.println("theme init failed");

  lv_indev_t *indev = lv_indev_create();
  lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
  lv_indev_set_read_cb(indev, touchReadCb);

  if (!store.begin()) Serial.println("history: allocation failed");
  if (!allocHist()) Serial.println("history: chart allocation failed");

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
  kaInit();

  uint32_t now = millis();
  lastUiRefresh = now;
  nextWifiCheck = now + 1000;
  lastRejoin = now;
  Serial.printf("ready: heap %u, history %u bytes\n", (unsigned)ESP.getFreeHeap(),
                (unsigned)store.history_bytes());
}

void loop() {
  server.handleClient();
  kaService();  // port 81 keep-alive /metrics, serviced every iteration
  improvPoll();

  // While a /screen.bmp readback is streaming, only HTTP is served and the next
  // chunk is pushed without waiting for socket space: the display is not
  // repainted, so the BMP is one coherent frame of what is on the LCD. UI
  // refreshes, theme changes and the held transition that fall inside a
  // transfer are skipped here and apply on the next loop iteration after the
  // stream ends.
  if (screenActive) {
    screenStep();
    kaService();  // keep port 81 (and any POST /metrics) flowing during the stream
    updateWifi(millis());
    delay(3);
    return;
  }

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
