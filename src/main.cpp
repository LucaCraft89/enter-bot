// enter-bot - an ESP32-S3 that answers the boot prompt nobody is there to see.
//
// Written for a battery-less HP laptop used as a headless server. After a power
// cut its firmware stops mid-POST asking for a keypress, and Wake-on-LAN cannot
// help because the machine never gets far enough to have a network stack. So we
// leave a USB keyboard plugged in permanently, powered by the laptop's own port,
// which means it wakes up at the same instant the laptop does.
//
// It never sees the screen. It types blind through the whole boot window and
// uses the *network* to find out that the boot succeeded - which is what makes
// the whole thing work with no display attached at all.
//
// Core 1: USB HID keyboard. Types from the first HID-ready millisecond.
// Core 0: WiFi + reachability probe of the server.
//
// The two never block each other: networking is slow and unreliable, and typing
// is not allowed to wait for it. Typing stops once the host answers, and re-arms
// on USB re-enumeration (the host just rebooted) or after N consecutive failed
// probes (the host went away).
//
// Tested on an HP EliteBook 1030 x360 G3.
//
// The HID interface is a plain BOOT-protocol keyboard, hand-rolled on top of
// TinyUSB instead of Arduino's USBHIDKeyboard: that one advertises
// HID_ITF_PROTOCOL_NONE and puts a Report ID in front of every report, which
// an OS driver handles fine but a BIOS/UEFI keyboard driver usually ignores.
// Boot protocol + 8-byte reports with no Report ID is what a real keyboard
// looks like to firmware.
//
// Config lives in NVS and is editable from the web UI, reachable both on the
// LAN and on the always-on fallback AP (SSID "enter-bot", 192.168.4.1).
//
// Firmware update: web UI upload (/ota) or `pio run -e esp32s3_ota -t upload`
// (ArduinoOTA / espota, host enter-bot.local, password = web UI password).

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <WebServer.h>
#include <ArduinoOTA.h>
#include <Preferences.h>
#include <Update.h>
#include <USB.h>
#include "esp32-hal-tinyusb.h"
#include "ping/ping_sock.h"
#include "lwip/ip_addr.h"

// Factory defaults live in an untracked header so real credentials never end
// up in git. Without it the firmware still builds and comes up on its own
// access point, where you can type everything into the web UI instead.
// See src/secrets.h.example.
#if __has_include("secrets.h")
#include "secrets.h"
#endif
#ifndef WIFI1_SSID
#define WIFI1_SSID ""
#endif
#ifndef WIFI1_PASS
#define WIFI1_PASS ""
#endif
#ifndef WIFI2_SSID
#define WIFI2_SSID ""
#endif
#ifndef WIFI2_PASS
#define WIFI2_PASS ""
#endif
#ifndef TARGET_HOST
#define TARGET_HOST "192.168.1.1"
#endif
#ifndef AP_PASSWORD
#define AP_PASSWORD "enterbot123"
#endif
#ifndef UI_PASSWORD
#define UI_PASSWORD "enterbot123"
#endif

// ------------------------------------------------------- boot HID keyboard

// Standard boot keyboard report map: 8 modifier bits, 1 reserved byte,
// 6 keycodes. No Report ID on purpose.
static const uint8_t kbdReportDesc[] = {
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x06,        // Usage (Keyboard)
    0xA1, 0x01,        // Collection (Application)
    0x05, 0x07,        //   Usage Page (Keyboard)
    0x19, 0xE0,        //   Usage Min (LeftControl)
    0x29, 0xE7,        //   Usage Max (Right GUI)
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08,
    0x81, 0x02,        //   Input (Data,Var,Abs) - modifiers
    0x95, 0x01, 0x75, 0x08,
    0x81, 0x03,        //   Input (Const) - reserved byte
    0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05,
    0x91, 0x02,        //   Output - LEDs
    0x95, 0x01, 0x75, 0x03,
    0x91, 0x03,        //   Output (Const) - LED padding
    0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65,
    0x05, 0x07, 0x19, 0x00, 0x29, 0x65,
    0x81, 0x00,        //   Input (Data,Array) - 6 keycodes
    0xC0               // End Collection
};

extern "C" uint16_t bootKbdDescriptor(uint8_t *dst, uint8_t *itf) {
  uint8_t str = tinyusb_add_string_descriptor("enter-bot keyboard");
  uint8_t ep  = tinyusb_get_free_in_endpoint();
  if (!ep) return 0;
  uint8_t d[TUD_HID_DESC_LEN] = {TUD_HID_DESCRIPTOR(*itf, str, HID_ITF_PROTOCOL_KEYBOARD,
                                                    sizeof(kbdReportDesc),
                                                    (uint8_t)(0x80 | ep), 8, 10)};
  *itf += 1;
  memcpy(dst, d, TUD_HID_DESC_LEN);
  return TUD_HID_DESC_LEN;
}

extern "C" uint8_t const *tud_hid_descriptor_report_cb(uint8_t) { return kbdReportDesc; }
extern "C" uint16_t tud_hid_get_report_cb(uint8_t, uint8_t, hid_report_type_t, uint8_t *, uint16_t) {
  return 0;
}
extern "C" void tud_hid_set_report_cb(uint8_t, uint8_t, hid_report_type_t, uint8_t const *, uint16_t) {}

static bool sendKey(uint8_t keycode) {
  if (!tud_hid_ready()) return false;
  uint8_t r[8] = {0};
  r[2] = keycode;
  return tud_hid_report(0, r, sizeof(r));
}

static void releaseKeys() {
  uint8_t r[8] = {0};
  if (tud_hid_ready()) tud_hid_report(0, r, sizeof(r));
}

// HID usage IDs, the keys a boot prompt is likely to want.
struct KeyChoice { const char *name; uint8_t code; };
static const KeyChoice KEYS[] = {
    {"Enter", 0x28}, {"F1", 0x3A},  {"F2", 0x3B},   {"F10", 0x43}, {"Esc", 0x29},
    {"Space", 0x2C}, {"Tab", 0x2B}, {"Y", 0x1C},    {"Down", 0x51},
};
static const size_t NKEYS = sizeof(KEYS) / sizeof(KEYS[0]);

static const char *keyName(uint8_t code) {
  for (size_t i = 0; i < NKEYS; i++)
    if (KEYS[i].code == code) return KEYS[i].name;
  return "?";
}

// ----------------------------------------------------------------- config

struct Config {
  String ssid, pass, ssid2, pass2, apPass, uiPass, host;
  uint32_t spamMs, holdMs, pingMs;
  uint16_t port;
  uint8_t failToArm, key, ledPin;
  bool enabled, led;
};

static Config cfg;
static Preferences prefs;

static void loadConfig() {
  prefs.begin("enterbot", true);
  cfg.ssid      = prefs.getString("ssid", WIFI1_SSID);
  cfg.pass      = prefs.getString("pass", WIFI1_PASS);
  cfg.ssid2     = prefs.getString("ssid2", WIFI2_SSID);
  cfg.pass2     = prefs.getString("pass2", WIFI2_PASS);
  cfg.apPass    = prefs.getString("apPass", AP_PASSWORD);
  cfg.uiPass    = prefs.getString("uiPass", UI_PASSWORD);
  cfg.host      = prefs.getString("host", TARGET_HOST);
  // ponytail: timings hand-tuned. Firmware key buffers vary wildly, so every
  // one of these stays editable from the web UI rather than baked in.
  cfg.spamMs    = prefs.getUInt("spamMs", 120);
  cfg.holdMs    = prefs.getUInt("holdMs", 25);
  cfg.pingMs    = prefs.getUInt("pingMs", 2000);
  // Optional TCP fallback probe: many hosts (Windows by default) drop ICMP
  // echo, so ping alone never confirms them up. 0 = ICMP only.
  cfg.port      = prefs.getUShort("port", 0);
  cfg.failToArm = prefs.getUChar("failToArm", 3);
  cfg.key       = prefs.getUChar("key", 0x28);  // Enter
  cfg.ledPin    = prefs.getUChar("ledPin", 48);
  cfg.enabled   = prefs.getBool("enabled", true);
  cfg.led       = prefs.getBool("led", true);
  prefs.end();
}

// ------------------------------------------------------------------ state

WebServer web(80);

static volatile bool linkUp   = false;  // WiFi connected AND host answered
static volatile bool usbUp    = false;  // laptop enumerated us
static volatile bool pressNow = false;  // one-shot from the web UI
static volatile bool wifiOk   = false;
static volatile bool otaBusy  = false;  // firmware upload in flight
static volatile uint8_t fails = 255;    // consecutive probe failures
static volatile uint32_t pressCount = 0;
static volatile uint32_t flashUntil = 0;   // key-press LED blink deadline
static const char *lastProbe = "none yet";

// Pure: spam while the server is not confirmed up. Latches on failToArm
// consecutive misses so one dropped packet does not type into a live console.
// fails starts at 255, so a cold boot spams from the first HID-ready moment
// and the probes catch up on their own schedule. An in-flight firmware update
// is the only thing that vetoes everything.
static bool needSpam(bool up, uint8_t consecFails, uint8_t threshold, bool enabled,
                     bool ota) {
  return enabled && !ota && !up && consecFails >= threshold;
}

static void selfTest() {
  assert(needSpam(false, 255, 3, true, false));  // cold boot, nothing known -> spam
  assert(needSpam(false, 3, 3, true, false));    // host down, latched -> spam
  assert(!needSpam(true, 0, 3, true, false));    // host up -> quiet
  assert(!needSpam(false, 2, 3, true, false));   // single dropped packet -> quiet
  assert(!needSpam(true, 9, 3, true, false));    // up wins over stale fail count
  assert(!needSpam(false, 9, 3, false, false));  // master switch off -> quiet
  assert(!needSpam(false, 9, 3, true, true));    // OTA in flight -> quiet
  assert(kbdReportDesc[0] == 0x05 && sizeof(kbdReportDesc) == 63);
  assert(String(keyName(0x28)) == "Enter");
}

// ------------------------------------------------------------------ probes

static SemaphoreHandle_t pingDone;
static volatile bool pingOk;

static void onPingSuccess(esp_ping_handle_t, void *) { pingOk = true; }
static void onPingEnd(esp_ping_handle_t, void *) { xSemaphoreGive(pingDone); }

static bool pingHost() {
  IPAddress ip;
  if (!ip.fromString(cfg.host)) return false;

  ip_addr_t target;
  IP_ADDR4(&target, ip[0], ip[1], ip[2], ip[3]);

  esp_ping_config_t pc = ESP_PING_DEFAULT_CONFIG();
  pc.target_addr = target;
  pc.count       = 2;
  pc.timeout_ms  = 800;
  pc.interval_ms = 200;

  esp_ping_callbacks_t cbs = {};
  cbs.on_ping_success = onPingSuccess;
  cbs.on_ping_end     = onPingEnd;

  esp_ping_handle_t h;
  pingOk = false;
  // Drain a give left over from a session that ended after we gave up on it.
  // Without this one late callback desyncs the semaphore and every later ping
  // returns false immediately, latching the bot into "host down" forever.
  while (xSemaphoreTake(pingDone, 0) == pdTRUE) {}

  if (esp_ping_new_session(&pc, &cbs, &h) != ESP_OK) return false;
  esp_ping_start(h);
  bool ended = xSemaphoreTake(pingDone, pdMS_TO_TICKS(4000)) == pdTRUE;
  esp_ping_stop(h);
  esp_ping_delete_session(h);
  return ended && pingOk;
}

// TCP connect probe. A refused connection (RST) also proves the host is alive,
// but connect() cannot tell that apart from a timeout, so point this at a port
// that is actually listening (22 sshd, 3389 RDP, 445 SMB, 80 web).
static bool tcpProbe() {
  if (!cfg.port) return false;
  WiFiClient c;
  bool ok = c.connect(cfg.host.c_str(), cfg.port, 1500);
  c.stop();
  return ok;
}

static bool hostReachable() {
  if (pingHost())  { lastProbe = "ping ok"; return true; }
  if (cfg.port && tcpProbe()) { lastProbe = "tcp ok"; return true; }
  lastProbe = cfg.port ? "ping fail, tcp fail" : "ping fail";
  return false;
}

// -------------------------------------------------------------- USB events

static void onUsbEvent(void *, esp_event_base_t base, int32_t id, void *) {
  if (base != ARDUINO_USB_EVENTS) return;
  switch (id) {
    case ARDUINO_USB_STARTED_EVENT:
    case ARDUINO_USB_RESUME_EVENT:
      usbUp  = true;
      linkUp = false;             // fresh enumeration = laptop just booted
      fails  = 255;               // arm now, do not wait for the probe rounds
      break;
    case ARDUINO_USB_STOPPED_EVENT:
    case ARDUINO_USB_SUSPEND_EVENT:
      usbUp = false;
      break;
  }
}

// ------------------------------------------------------------------ web UI

static String esc(const String &s) {
  String o;
  for (char c : s) {
    if (c == '&') o += "&amp;";
    else if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;";
    else o += c;
  }
  return o;
}

static String row(const char *label, const char *name, const String &val,
                  const char *type = "text", const char *hint = nullptr) {
  String h = hint ? "<small>" + String(hint) + "</small>" : String();
  return "<label>" + String(label) + h + "<input type=" + type + " name=" + name +
         " value=\"" + esc(val) + "\"></label>";
}

static String checkbox(const char *label, const char *name, bool on) {
  return "<label><input type=checkbox name=" + String(name) + " value=1 style=width:auto " +
         (on ? "checked" : "") + "> " + label + "</label>";
}

// This box types into a server's console and accepts firmware over the air.
// Every endpoint stays behind auth, on the LAN and on the AP alike.
static bool denied() {
  if (web.authenticate("admin", cfg.uiPass.c_str())) return false;
  web.requestAuthentication();
  return true;
}

static void handleRoot() {
  if (denied()) return;
  bool spamming = needSpam(linkUp, fails, cfg.failToArm, cfg.enabled, otaBusy);
  String h = F("<!doctype html><meta charset=utf-8>"
               "<meta name=viewport content='width=device-width,initial-scale=1'>"
               "<meta http-equiv=refresh content=5>"
               "<title>enter-bot</title><style>"
               "body{font:15px system-ui;margin:0 auto;max-width:34rem;padding:1rem}"
               "label{display:block;margin:.5rem 0}"
               "input,select{width:100%;padding:.4rem;box-sizing:border-box}"
               "b{font-family:monospace}form{margin:1rem 0}"
               "button{padding:.5rem 1rem;margin-right:.5rem}"
               "small{display:block;font-weight:400;color:#666;margin:.1rem 0}"
               "h3{margin:1.4rem 0 .2rem}"
               ".s{padding:.6rem;border-radius:.4rem;background:#eee}"
               ".k{font:13px system-ui;color:#555;line-height:1.6}"
               ".d{display:inline-block;width:.7rem;height:.7rem;border-radius:50%;"
               "vertical-align:-1px;margin-right:.35rem}</style>");

  h += "<h2>enter-bot</h2><div class=s>";
  h += "WiFi: <b>" + String(wifiOk ? WiFi.SSID() + " " + WiFi.localIP().toString() +
                                         " " + String(WiFi.RSSI()) + "dBm"
                                   : String("down")) + "</b><br>";
  h += "Host " + esc(cfg.host) + ": <b>" + (linkUp ? "reachable" : "DOWN") +
       "</b> (" + lastProbe + ", " + String(fails) + " fails)<br>";
  h += "USB: <b>" + String(usbUp ? "enumerated" : "not enumerated") +
       (tud_hid_ready() ? " / HID ready" : " / HID not ready") + "</b><br>";
  h += "Key: <b>" + String(keyName(cfg.key)) + "</b> every <b>" + String(cfg.spamMs) + "ms</b><br>";
  const char *what = otaBusy       ? "paused, firmware update in progress"
                     : !cfg.enabled ? "disabled from this page"
                     : !usbUp       ? "idle - USB not enumerated, nothing to type into"
                     : spamming     ? "TYPING - waiting for the host to come up"
                     : linkUp       ? "idle - host is up, nothing to do"
                                    : "idle - host missed a check, not latched yet";
  h += "Status: <b>" + String(what) + "</b><br>";
  h += "Presses: <b>" + String(pressCount) + "</b> &middot; uptime <b>" + String(millis() / 1000) + "s</b>";
  h += "</div>";

  h += F("<p class=k><b>LED colours</b><br>"
         "<span class=d style=background:#0c0></span>bright green - key sent<br>"
         "<span class=d style=background:#060></span>dim green - host reachable, idle<br>"
         "<span class=d style=background:#00f></span>blinking blue - joining WiFi, typing<br>"
         "<span class=d style=background:#00f></span>steady blue - WiFi up, host down, typing<br>"
         "<span class=d style=background:#808></span>purple - firmware update<br>"
         "<span class=d style=background:#aa0></span>dim yellow - USB not enumerated</p>");

  h += F("<form method=post action=/press><button>Send one keypress now</button></form>"
         "<form method=post action=/save>"
         "<h3>Typing</h3>");
  h += "<label>Key to send<small>Whatever your firmware's prompt is waiting for."
       " Enter for \"Press Enter to continue\", F1 for \"Press F1 to run Setup\"."
       "</small><select name=key>";
  for (size_t i = 0; i < NKEYS; i++) {
    h += "<option value=" + String(KEYS[i].code) + (KEYS[i].code == cfg.key ? " selected" : "") +
         ">" + KEYS[i].name + "</option>";
  }
  h += "</select></label>";
  h += row("Gap between keypresses", "spamMs", String(cfg.spamMs), "number",
           "Milliseconds. Lower is more aggressive; too low can overrun a small "
           "firmware key buffer. 120 is a good starting point.");
  h += row("Key hold time", "holdMs", String(cfg.holdMs), "number",
           "Milliseconds the key is held down before release. 25 works on most "
           "firmware; raise it if presses seem to be ignored.");
  h += checkbox("Typing enabled (master switch)", "enabled", cfg.enabled);

  h += F("<h3>Knowing when to stop</h3>");
  h += row("Host to watch", "host", cfg.host, "text",
           "IPv4 address of the machine this bot is babysitting. When it answers, "
           "the boot is done and typing stops.");
  h += row("TCP port to try", "port", String(cfg.port), "number",
           "0 = use ping only. Set a port that is actually listening (22 SSH, "
           "3389 RDP, 445 SMB) if the host drops ping - Windows does by default.");
  h += row("Check every", "pingMs", String(cfg.pingMs), "number",
           "Milliseconds between checks.");
  h += row("Failed checks before resuming", "failToArm", String(cfg.failToArm), "number",
           "How many checks in a row must fail before typing restarts. Stops one "
           "dropped packet from typing into a live login prompt.");

  h += F("<h3>Network</h3>");
  h += row("WiFi network", "ssid", cfg.ssid);
  h += row("WiFi password", "pass", cfg.pass, "password");
  h += row("Second WiFi network", "ssid2", cfg.ssid2, "text",
           "Optional. Tried alternately with the first. Leave blank to disable.");
  h += row("Second WiFi password", "pass2", cfg.pass2, "password");
  h += row("Fallback access point password", "apPass", cfg.apPass, "password",
           "The \"enter-bot\" network at 192.168.4.1, always on so you can never "
           "lock yourself out. Minimum 8 characters.");
  h += row("Web UI / OTA password", "uiPass", cfg.uiPass, "password",
           "Username is admin. Minimum 8 characters. Guards this page and firmware "
           "uploads, so make it a real one.");

  h += F("<h3>Indicator</h3>");
  h += checkbox("Status RGB LED on", "led", cfg.led);
  h += row("RGB LED pin", "ledPin", String(cfg.ledPin), "number",
           "GPIO of the board's addressable RGB LED. 48 on an ESP32-S3-DevKitC-1, "
           "38 on some clones.");

  h += F("<p><button>Save &amp; reboot</button> "
         "<small>The board restarts to apply changes; it is back in a few seconds."
         "</small></p></form>"
         "<h3>Firmware update</h3>"
         "<form method=post action=/ota enctype=multipart/form-data>"
         "<small>Upload <b>.pio/build/esp32s3/firmware.bin</b>. Typing pauses "
         "during the update and the board reboots when it finishes.</small>"
         "<input type=file name=fw accept=.bin>"
         "<button>Upload firmware</button></form>"
         "<p class=k>From a terminal instead: <b>pio run -e esp32s3_ota -t upload</b></p>");
  web.send(200, "text/html", h);
}

static uint32_t clampArg(const char *name, uint32_t lo, uint32_t hi, uint32_t dflt) {
  if (!web.hasArg(name)) return dflt;
  uint32_t v = web.arg(name).toInt();
  return v < lo ? lo : (v > hi ? hi : v);
}

static void handleSave() {
  if (denied()) return;
  prefs.begin("enterbot", false);
  if (web.hasArg("ssid")) prefs.putString("ssid", web.arg("ssid"));
  if (web.hasArg("pass")) prefs.putString("pass", web.arg("pass"));
  if (web.hasArg("ssid2")) prefs.putString("ssid2", web.arg("ssid2"));
  if (web.hasArg("pass2")) prefs.putString("pass2", web.arg("pass2"));
  if (web.hasArg("host")) {
    IPAddress probe;
    if (probe.fromString(web.arg("host"))) prefs.putString("host", web.arg("host"));
  }
  if (web.arg("apPass").length() >= 8) prefs.putString("apPass", web.arg("apPass"));
  if (web.arg("uiPass").length() >= 8) prefs.putString("uiPass", web.arg("uiPass"));
  if (web.hasArg("key")) {
    uint8_t k = web.arg("key").toInt();
    for (size_t i = 0; i < NKEYS; i++)
      if (KEYS[i].code == k) prefs.putUChar("key", k);
  }
  prefs.putUInt("spamMs", clampArg("spamMs", 20, 10000, cfg.spamMs));
  prefs.putUInt("holdMs", clampArg("holdMs", 5, 500, cfg.holdMs));
  prefs.putUInt("pingMs", clampArg("pingMs", 500, 60000, cfg.pingMs));
  prefs.putUShort("port", clampArg("port", 0, 65535, cfg.port));
  prefs.putUChar("failToArm", clampArg("failToArm", 1, 20, cfg.failToArm));
  prefs.putUChar("ledPin", clampArg("ledPin", 0, 48, cfg.ledPin));
  prefs.putBool("enabled", web.hasArg("enabled"));
  prefs.putBool("led", web.hasArg("led"));
  prefs.end();

  web.send(200, "text/html",
           F("<meta http-equiv=refresh content='6;url=/'>Saved. Rebooting..."));
  // ponytail: reboot instead of hot-reloading config into two running tasks.
  // Kills every race for free; swap for a mutex only if the drop ever matters.
  delay(300);
  ESP.restart();
}

static void handlePress() {
  if (denied()) return;
  pressNow = true;
  web.sendHeader("Location", "/");
  web.send(303);
}

// OTA: the only way back in once TinyUSB owns the port, esptool's auto-reset
// stops working and reflashing over USB needs the physical BOOT button.
static void handleOtaDone() {
  if (denied()) return;
  bool bad = Update.hasError() || !Update.isFinished();
  otaBusy = false;
  if (bad) {
    String e = "update FAILED, old firmware kept: " + String(Update.errorString());
    web.send(200, "text/plain", e);
    return;
  }
  web.send(200, "text/html", F("<meta http-equiv=refresh content='12;url=/'>flashed, rebooting..."));
  delay(300);
  ESP.restart();
}

static void handleOtaUpload() {
  HTTPUpload &up = web.upload();
  if (up.status == UPLOAD_FILE_START) {
    if (!web.authenticate("admin", cfg.uiPass.c_str())) return;
    otaBusy = true;                       // stop typing while flash is churning
    releaseKeys();
    Update.begin(UPDATE_SIZE_UNKNOWN);
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (otaBusy) Update.write(up.buf, up.currentSize);
  } else if (up.status == UPLOAD_FILE_END) {
    if (otaBusy) Update.end(true);
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    otaBusy = false;
  }
}

// ------------------------------------------------------------------- tasks

static void netTask(void *) {
  uint8_t netIdx = 0;
  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      wifiOk = false;
      // Alternate between the two configured networks. Plain WiFi.begin per
      // attempt rather than WiFiMulti: no full scan, so the always-on softAP
      // does not get knocked off its channel every retry.
      const String *s = &cfg.ssid, *p = &cfg.pass;
      if (netIdx && cfg.ssid2.length()) { s = &cfg.ssid2; p = &cfg.pass2; }
      netIdx ^= 1;
      if (s->length()) {
        WiFi.begin(s->c_str(), p->c_str());
        for (int i = 0; i < 24 && WiFi.status() != WL_CONNECTED; i++)
          vTaskDelay(pdMS_TO_TICKS(500));
      } else {
        vTaskDelay(pdMS_TO_TICKS(500));
      }
    }
    wifiOk = WiFi.status() == WL_CONNECTED;

    bool up = wifiOk && hostReachable();
    if (up) {
      fails  = 0;
      linkUp = true;
    } else {
      if (fails < 255) fails++;
      if (fails >= cfg.failToArm) linkUp = false;
    }
    vTaskDelay(pdMS_TO_TICKS(cfg.pingMs));
  }
}

static void tap() {
  flashUntil = millis() + cfg.holdMs + 20;   // loop() owns the LED, see statusLed
  sendKey(cfg.key);
  vTaskDelay(pdMS_TO_TICKS(cfg.holdMs));
  releaseKeys();
  pressCount++;
}

static void spamTask(void *) {
  for (;;) {
    if (pressNow) {
      pressNow = false;
      tap();
    }
    if (usbUp && needSpam(linkUp, fails, cfg.failToArm, cfg.enabled, otaBusy)) {
      tap();
      vTaskDelay(pdMS_TO_TICKS(cfg.spamMs));
    } else {
      vTaskDelay(pdMS_TO_TICKS(100));
    }
  }
}

// --------------------------------------------------------------- status LED
//
// Single writer (loop, core 0) so the RMT peripheral never sees two calls at
// once. Colour is the whole diagnostic channel on this board: no CDC, no
// serial, the UI is only reachable once WiFi or the AP is up.
//
// In the normal running state the two channels mean two different things and
// never overwrite each other: GREEN is the host, BLUE is the WiFi link.
//
//   bright green    key press
//   dim green       host reachable, idle
//   blinking blue   WiFi associating, host DOWN -> spamming
//   steady blue     WiFi up, host DOWN -> spamming
//   purple          firmware update in flight
//   dim yellow      USB not enumerated
static const uint32_t LED_BLINK_MS = 512;   // blue blink half-period

static void statusLed() {
  if (!cfg.led) return;
  static uint8_t lr = 255, lg = 255, lb = 255;
  uint8_t r, g, b;
  if ((int32_t)(millis() - flashUntil) < 0) { r = 0;  g = 64; b = 0;  }
  else if (otaBusy)                         { r = 24; g = 0;  b = 24; }
  else if (!usbUp)                          { r = 10; g = 10; b = 0;  }
  else {
    r = 0;
    g = linkUp ? 6 : 0;                     // green means, and only means, host up
    // Blue carries the link state instead of stealing the green slot: blinking
    // while still associating, steady once WiFi is up and only the host is
    // missing, dark once green has taken over.
    bool blinkOn = (millis() / LED_BLINK_MS) & 1;
    b = linkUp ? 0 : (wifiOk ? 24 : (blinkOn ? 24 : 0));
  }
  if (r == lr && g == lg && b == lb) return;
  lr = r; lg = g; lb = b;
  neopixelWrite(cfg.ledPin, r, g, b);
}

// -------------------------------------------------------------------- boot

void setup() {
  loadConfig();
  selfTest();

  pingDone = xSemaphoreCreateBinary();

  if (cfg.led) neopixelWrite(cfg.ledPin, 0, 0, 0);

  tinyusb_enable_interface(USB_INTERFACE_HID, TUD_HID_DESC_LEN, bootKbdDescriptor);
  // Look like a plain keyboard, not an IAD composite device: class 0 at the
  // device level, single HID interface. BIOS enumerators are fussy about this.
  USB.usbClass(TUSB_CLASS_UNSPECIFIED);
  USB.usbSubClass(0);
  USB.usbProtocol(0);
  USB.manufacturerName("Generic");
  USB.productName("USB Keyboard");
  USB.onEvent(onUsbEvent);
  USB.begin();

  WiFi.persistent(false);
  WiFi.mode(WIFI_AP_STA);          // AP always up so config is never locked out
  WiFi.setSleep(false);            // ping latency and AP responsiveness
  WiFi.setAutoReconnect(true);
  WiFi.softAP("enter-bot", cfg.apPass.c_str());
  WiFi.setHostname("enter-bot");

  web.on("/", handleRoot);
  web.on("/save", HTTP_POST, handleSave);
  web.on("/press", HTTP_POST, handlePress);
  web.on("/ota", HTTP_POST, handleOtaDone, handleOtaUpload);
  web.begin();

  // espota path: `pio run -e esp32s3_ota -t upload`. Same password as the UI.
  ArduinoOTA.setHostname("enter-bot");
  ArduinoOTA.setPassword(cfg.uiPass.c_str());
  ArduinoOTA.onStart([]() { otaBusy = true; releaseKeys(); });
  ArduinoOTA.onError([](ota_error_t) { otaBusy = false; });
  ArduinoOTA.begin();

  xTaskCreatePinnedToCore(netTask,  "net",  8192, NULL, 2, NULL, 0);
  xTaskCreatePinnedToCore(spamTask, "spam", 4096, NULL, 3, NULL, 1);
}

void loop() {
  web.handleClient();
  ArduinoOTA.handle();
  statusLed();
  delay(2);
}
