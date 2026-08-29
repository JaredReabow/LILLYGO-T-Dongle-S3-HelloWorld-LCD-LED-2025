#include <Arduino.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <ArduinoOTA.h>
#include <FastLED.h>
#include <OneButton.h>
#include <SPI.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <errno.h>
#include "pin_config.h"

#if __has_include("secrets.h")
#include "secrets.h"
#else
#error "include/secrets.h is missing - run ./tools/set-wifi-secrets.sh to create it"
#endif

#ifndef OTA_PASSWORD
#error "OTA_PASSWORD is missing from include/secrets.h - re-run ./tools/set-wifi-secrets.sh"
#endif

#define FIRMWARE_VERSION "0.4.0"

// Used for DHCP, mDNS and OTA, so the dongle can be updated at
// t-dongle-s3.local wherever in the house it happens to be plugged in.
#define WIFI_HOSTNAME "t-dongle-s3"
#define OTA_PORT      3232

// How long setup() waits for the first association before carrying on. The
// radio keeps retrying in the background either way.
#define WIFI_CONNECT_TIMEOUT_MS 20000

// UDP listener. Datagrams are logged to serial; replies are off by default
// because answering everything on a shared segment is just noise.
#define UDP_PORT       4210
#define UDP_RX_MAX     256
#define UDP_AUTO_REPLY 0
#define UDP_REPLY      "WHAT IS YOUR NAME?"

// LED cycles red -> green -> blue at this interval.
#define LED_CYCLE_MS 400

// Status screen geometry.
#define COL_LABEL 0x8410  // grey
#define ROW_X     3
#define VAL_X     (ROW_X + 6 * 6)

Adafruit_ST7735 tft = Adafruit_ST7735(TFT_CS_PIN, TFT_DC_PIN, TFT_RES_PIN);
CRGB leds;
OneButton button(BTN_PIN, true);
WiFiUDP udp;

const CRGB LED_CYCLE[] = {CRGB::Red, CRGB::Green, CRGB::Blue};
uint8_t  led_index      = 0;
uint32_t last_led       = 0;

bool     ota_ready       = false;
bool     ota_in_progress = false;
uint32_t last_status_draw = 0;
uint32_t last_heartbeat   = 0;

volatile bool backlight_on    = true;
volatile bool backlight_dirty = false;

bool      udp_listening = false;
char      udp_last_msg[UDP_RX_MAX] = "";
uint32_t  udp_rx_count  = 0;

// ------------------------------------------------------------------------------------

void button_task(void *param) {
  while (1) {
    button.tick();
    delay(50);
  }
}

// Runs on core #0, so it only sets a flag. All SPI work stays on the main loop.
void button_pressed() {
  backlight_on = !backlight_on;
  backlight_dirty = true;
}

// ------------------------------------------------------------------------------------

const char *wifi_status_text(wl_status_t status) {
  switch (status) {
    case WL_CONNECTED:       return "Connected";
    case WL_NO_SSID_AVAIL:   return "SSID not found";
    case WL_CONNECT_FAILED:  return "Auth failed";
    case WL_CONNECTION_LOST: return "Connection lost";
    case WL_DISCONNECTED:    return "Disconnected";
    case WL_IDLE_STATUS:     return "Idle";
    default:                 return "Connecting";
  }
}

// Decodes the 802.11 reason code the radio reports on a disconnect. Worth
// keeping: reason 15 means a bad passphrase, 201 means the SSID was not seen,
// and 202 usually means the AP rejected us and a retry will succeed.
const char *wifi_disconnect_reason(uint8_t reason) {
  switch (reason) {
    case WIFI_REASON_AUTH_EXPIRE:            return "auth expired";
    case WIFI_REASON_ASSOC_EXPIRE:           return "association expired";
    case WIFI_REASON_ASSOC_TOOMANY:          return "AP has too many clients";
    case WIFI_REASON_NOT_AUTHED:             return "not authenticated";
    case WIFI_REASON_NOT_ASSOCED:            return "not associated";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: return "bad passphrase (4-way handshake timeout)";
    case WIFI_REASON_BEACON_TIMEOUT:         return "beacon timeout (out of range)";
    case WIFI_REASON_NO_AP_FOUND:            return "SSID not found";
    case WIFI_REASON_AUTH_FAIL:              return "auth rejected by AP";
    case WIFI_REASON_ASSOC_FAIL:             return "association rejected by AP";
    case WIFI_REASON_HANDSHAKE_TIMEOUT:      return "handshake timeout";
    case WIFI_REASON_CONNECTION_FAIL:        return "connection failed";
    default:                                 return "see esp_wifi_types.h";
  }
}

const char *rssi_quality(int rssi) {
  if (rssi >= -60) return "good";
  if (rssi >= -70) return "ok";
  if (rssi >= -80) return "weak";
  return "poor";
}

String uptime_str() {
  uint32_t secs = millis() / 1000;
  const uint32_t days = secs / 86400; secs %= 86400;
  const uint32_t hrs  = secs / 3600;  secs %= 3600;
  const uint32_t mins = secs / 60;    secs %= 60;

  char buf[24];
  if (days) {
    snprintf(buf, sizeof(buf), "%lud %02lu:%02lu",
             (unsigned long)days, (unsigned long)hrs, (unsigned long)mins);
  } else {
    snprintf(buf, sizeof(buf), "%02lu:%02lu:%02lu",
             (unsigned long)hrs, (unsigned long)mins, (unsigned long)secs);
  }
  return String(buf);
}

// ------------------------------------------------------------------------------------

// Draws one "LABEL  value" line. The label is static, so it is only painted on
// a full redraw; the value area is cleared and rewritten every refresh.
void status_row(int16_t y, const char *label, const String &value,
                uint16_t colour, bool full) {
  if (full) {
    tft.setCursor(ROW_X, y);
    tft.setTextColor(COL_LABEL);
    tft.print(label);
  }
  tft.fillRect(VAL_X, y, 160 - VAL_X, 8, ST77XX_BLACK);
  tft.setCursor(VAL_X, y);
  tft.setTextColor(colour);
  tft.print(value);
}

void draw_status(bool full) {
  const bool up = WiFi.status() == WL_CONNECTED;

  if (full) {
    tft.fillScreen(ST77XX_BLACK);
    tft.setTextSize(1);
    tft.setTextWrap(false);
  }

  // Header doubles as the link indicator: green associated, red not.
  tft.fillRect(0, 0, 160, 13, up ? ST77XX_GREEN : ST77XX_RED);
  tft.setTextColor(ST77XX_BLACK);
  tft.setCursor(ROW_X, 3);
  tft.print(WIFI_HOSTNAME);
  tft.setCursor(160 - ROW_X - 6 * (int16_t)(sizeof("v" FIRMWARE_VERSION) - 1), 3);
  tft.print("v" FIRMWARE_VERSION);

  status_row(18, "IP", up ? WiFi.localIP().toString() : String(wifi_status_text(WiFi.status())),
             up ? ST77XX_WHITE : COL_LABEL, full);

  status_row(29, "SSID", String(WIFI_SSID), ST77XX_WHITE, full);

  status_row(40, "RSSI",
             up ? String(WiFi.RSSI()) + " dBm " + rssi_quality(WiFi.RSSI()) : String("--"),
             up ? ST77XX_WHITE : COL_LABEL, full);

  status_row(51, "UP", uptime_str(), ST77XX_WHITE, full);

  status_row(62, "OTA",
             ota_ready ? String("ready :") + OTA_PORT : String("waiting"),
             ota_ready ? ST77XX_CYAN : COL_LABEL, full);

  // Build stamp, so an OTA is visibly confirmed on the device itself.
  if (full) {
    tft.setCursor(ROW_X, 71);
    tft.setTextColor(COL_LABEL);
    tft.print(__DATE__ " " __TIME__);
  }
}

void draw_ota_frame() {
  tft.fillScreen(ST77XX_BLACK);
  tft.setTextSize(1);
  tft.setTextWrap(false);
  tft.setTextColor(ST77XX_WHITE);
  tft.setCursor(ROW_X, 8);
  tft.print("FIRMWARE UPDATE");
  tft.drawRect(3, 30, 154, 16, ST77XX_WHITE);
}

void draw_ota_progress(unsigned int pct) {
  tft.fillRect(5, 32, (int16_t)((150UL * pct) / 100UL), 12, ST77XX_GREEN);
  tft.fillRect(3, 52, 154, 10, ST77XX_BLACK);
  tft.setCursor(ROW_X, 52);
  tft.setTextColor(ST77XX_WHITE);
  tft.printf("%u%%", pct);
}

void draw_ota_message(const char *msg, uint16_t colour) {
  tft.fillRect(3, 52, 154, 12, ST77XX_BLACK);
  tft.setCursor(ROW_X, 52);
  tft.setTextColor(colour);
  tft.print(msg);
}

// ------------------------------------------------------------------------------------

void on_wifi_event(WiFiEvent_t event, WiFiEventInfo_t info) {
  switch (event) {
    case ARDUINO_EVENT_WIFI_STA_CONNECTED:
      Serial.printf("[wifi] associated on channel %u\n",
                    info.wifi_sta_connected.channel);
      break;

    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      Serial.printf("[wifi] got IP %s, gateway %s, RSSI %d dBm\n",
                    WiFi.localIP().toString().c_str(),
                    WiFi.gatewayIP().toString().c_str(),
                    WiFi.RSSI());
      break;

    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      Serial.printf("[wifi] disconnected, reason %u (%s)\n",
                    info.wifi_sta_disconnected.reason,
                    wifi_disconnect_reason(info.wifi_sta_disconnected.reason));
      break;

    default:
      break;
  }
}

void wifi_start() {
  // The ESP32-S3 radio is 2.4 GHz only; it cannot see a 5 GHz-only SSID.
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(WIFI_HOSTNAME);
  WiFi.setAutoReconnect(true);

  // USB-powered, so trade power for latency. The Arduino default is
  // WIFI_PS_MIN_MODEM, where the radio only wakes on DTIM beacons.
  WiFi.setSleep(false);

  WiFi.onEvent(on_wifi_event);

  Serial.printf("MAC address: %s\n", WiFi.macAddress().c_str());
  Serial.printf("Joining \"%s\" ...\n", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
}

void wifi_wait(uint32_t timeout_ms) {
  const uint32_t started = millis();
  uint8_t dots = 0;

  tft.fillScreen(ST77XX_BLACK);
  tft.setTextSize(1);
  tft.setTextColor(ST77XX_WHITE);
  tft.setCursor(ROW_X, 8);
  tft.print("Joining Wi-Fi");
  tft.setCursor(ROW_X, 24);
  tft.print(WIFI_SSID);

  while (WiFi.status() != WL_CONNECTED && millis() - started < timeout_ms) {
    tft.fillRect(3, 44, 154, 10, ST77XX_BLACK);
    tft.setCursor(ROW_X, 44);
    tft.setTextColor(ST77XX_WHITE);
    for (uint8_t i = 0; i <= dots % 12; i++) tft.print(".");
    dots++;
    delay(250);
  }

  const wl_status_t status = WiFi.status();
  if (status == WL_CONNECTED) {
    Serial.printf("Connected. IP %s, RSSI %d dBm\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
  } else {
    Serial.printf("Not connected after %lu ms: %s. Retrying in the background.\n",
                  (unsigned long)timeout_ms, wifi_status_text(status));
  }
}

// ------------------------------------------------------------------------------------

const char *ota_error_text(ota_error_t error) {
  switch (error) {
    case OTA_AUTH_ERROR:    return "auth failed";
    case OTA_BEGIN_ERROR:   return "begin failed - no OTA partition?";
    case OTA_CONNECT_ERROR: return "connect failed";
    case OTA_RECEIVE_ERROR: return "receive failed";
    case OTA_END_ERROR:     return "end failed";
    default:                return "unknown";
  }
}

// Brings up the push-style OTA listener. ArduinoOTA advertises itself over
// mDNS, so uploads can target t-dongle-s3.local rather than a fixed address.
void ota_start() {
  if (ota_ready || WiFi.status() != WL_CONNECTED) return;

  ArduinoOTA.setHostname(WIFI_HOSTNAME);
  ArduinoOTA.setPort(OTA_PORT);
  ArduinoOTA.setPassword(OTA_PASSWORD);

  ArduinoOTA.onStart([]() {
    ota_in_progress = true;
    Serial.printf("[ota] starting (%s)\n",
                  ArduinoOTA.getCommand() == U_FLASH ? "flash" : "filesystem");
    draw_ota_frame();
  });

  ArduinoOTA.onProgress([](unsigned int done, unsigned int total) {
    static unsigned int last_pct = 255;
    const unsigned int pct = total ? (done * 100U / total) : 0;
    if (pct == last_pct) return;
    last_pct = pct;
    draw_ota_progress(pct);
    if (pct % 10 == 0) Serial.printf("[ota] %u%%\n", pct);
  });

  ArduinoOTA.onEnd([]() {
    Serial.println("[ota] complete, rebooting");
    draw_ota_message("done - rebooting", ST77XX_GREEN);
  });

  ArduinoOTA.onError([](ota_error_t error) {
    ota_in_progress = false;
    Serial.printf("[ota] FAILED: %s\n", ota_error_text(error));
    draw_ota_message(ota_error_text(error), ST77XX_RED);
  });

  ArduinoOTA.begin();
  ota_ready = true;
  Serial.printf("[ota] listening on %s.local:%u (%s)\n",
                WIFI_HOSTNAME, OTA_PORT, WiFi.localIP().toString().c_str());
}

// ------------------------------------------------------------------------------------

bool udp_reply_to(const IPAddress &ip, uint16_t port) {
  udp.beginPacket(ip, port);
  udp.write((const uint8_t *)UDP_REPLY, strlen(UDP_REPLY));

  if (udp.endPacket()) {
    Serial.printf("[udp] replied to %s:%u\n", ip.toString().c_str(), port);
    return true;
  }
  Serial.printf("[udp] reply to %s:%u FAILED (errno %d: %s)\n",
                ip.toString().c_str(), port, errno, strerror(errno));
  return false;
}

void udp_begin() {
  if (udp_listening || WiFi.status() != WL_CONNECTED) return;

  if (!udp.begin(UDP_PORT)) {
    Serial.printf("[udp] failed to bind port %u\n", UDP_PORT);
    return;
  }
  udp_listening = true;
  Serial.printf("[udp] listening on %s:%u\n",
                WiFi.localIP().toString().c_str(), UDP_PORT);
}

void udp_poll() {
  if (!udp_listening) {
    udp_begin();
    return;
  }

  const int size = udp.parsePacket();
  if (size <= 0) return;

  // Capture the sender before transmitting, so a reply cannot disturb it.
  const IPAddress from = udp.remoteIP();
  const uint16_t port = udp.remotePort();

  const int n = udp.read(udp_last_msg, UDP_RX_MAX - 1);
  udp_last_msg[n > 0 ? n : 0] = '\0';
  udp.flush();
  udp_rx_count++;

  Serial.printf("[udp] %d bytes from %s:%u -> \"%s\"\n",
                size, from.toString().c_str(), port, udp_last_msg);

  if (UDP_AUTO_REPLY) {
    const bool direct = udp_reply_to(from, port);
    if (port != UDP_PORT) udp_reply_to(from, UDP_PORT);
    if (!direct) udp_reply_to(WiFi.broadcastIP(), UDP_PORT);
  }
}

// ------------------------------------------------------------------------------------

void setup() {
  Serial.begin(115200);

  SPI.begin(TFT_SCL_PIN, -1, TFT_SDA_PIN, TFT_CS_PIN);

  tft.initR(INITR_MINI160x80);  // Init ST7735S mini display

  // This dongle uses the inverting IPS panel. Adafruit's INITR_MINI160x80 init
  // table never sends INVON (only the _PLUGIN variant does), so without this
  // every colour comes out as its complement.
  tft.invertDisplay(true);

  tft.setRotation(1);
  tft.fillScreen(ST77XX_BLACK);

  // Enable the LCD backlight. LEDA is active low on this board, so 0 is on.
  pinMode(TFT_LEDA_PIN, OUTPUT);
  digitalWrite(TFT_LEDA_PIN, 0);

  FastLED.addLeds<APA102, LED_DI_PIN, LED_CI_PIN, BGR>(&leds, 1);

  Serial.println("");
  Serial.printf("T-Dongle-S3 v%s (%s %s)\n", FIRMWARE_VERSION, __DATE__, __TIME__);
  Serial.println("Button toggles the backlight.");
  Serial.println("");

  wifi_start();
  wifi_wait(WIFI_CONNECT_TIMEOUT_MS);
  ota_start();
  udp_begin();

  button.attachClick(button_pressed);

  // Button polling gets its own task pinned to core #0; the main loop runs on
  // core #1. Priority 1 sits just above the idle task.
  xTaskCreatePinnedToCore(button_task, "button_task", 2048, NULL, 1, NULL, 0);

  draw_status(true);
}

// ------------------------------------------------------------------------------------

void loop() {
  ArduinoOTA.handle();

  // Nothing else should touch the display or the radio mid-update.
  if (ota_in_progress) {
    delay(1);
    return;
  }

  ota_start();  // no-op once running; picks up a late association
  udp_poll();

  if (millis() - last_led >= LED_CYCLE_MS) {
    last_led = millis();
    FastLED.showColor(LED_CYCLE[led_index]);
    led_index = (led_index + 1) % (sizeof(LED_CYCLE) / sizeof(LED_CYCLE[0]));
  }

  if (backlight_dirty) {
    backlight_dirty = false;
    digitalWrite(TFT_LEDA_PIN, backlight_on ? 0 : 1);
    Serial.printf("[ui] backlight %s\n", backlight_on ? "on" : "off");
  }

  if (millis() - last_heartbeat >= 30000) {
    last_heartbeat = millis();
    if (WiFi.status() == WL_CONNECTED) {
      Serial.printf("[hb] up %s, %s, RSSI %d dBm, udp rx %lu\n",
                    uptime_str().c_str(), WiFi.localIP().toString().c_str(),
                    WiFi.RSSI(), (unsigned long)udp_rx_count);
    } else {
      Serial.printf("[hb] up %s, wifi: %s\n",
                    uptime_str().c_str(), wifi_status_text(WiFi.status()));
    }
  }

  // Partial refresh: only the value column is repainted, so there is no flicker.
  if (millis() - last_status_draw >= 1000) {
    last_status_draw = millis();
    draw_status(false);
  }

  delay(10);
}
