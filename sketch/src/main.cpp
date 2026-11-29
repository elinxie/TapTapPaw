/* TapTapPaw - A cute system monitor with keyboard/mouse interaction
 * @file main.cpp
 * @author Va&Cob
 * @date 2026-02-24
 * @Copyright (c) 2026 Va&Cob
 *
 * Hardware: CYD 2.8" ESP32 Dev Board
 * IDE: PlatformIO
 * Partition scheme: Custom LittleFS (1.75 MB App with OTA / 300KB LittleFS)
 */
// #define DEBUG_PACKET // Uncomment to enable serial packet debugging

//-------------------------------------------------------
#include <Arduino.h>
const char *firmware_version = "1.0.5";
const String version = String(firmware_version) + " | " __DATE__ "-" __TIME__;
//-------------------------------------------------------
#include "LGFX_CYD.h"
#include "accessory.h"
#include "animation.h"
#include "keymap.h"
#include "layout.h"
#include "pets/pets.h"
void ble_keys_begin(); // ble_keys.cpp
#include "power.h"
#include "ui/ui.h"
#include "ui_ext.h"
#include "wifi_sync.h"
#include <lvgl.h>

//-------------------------------------------------------
#include "audio/I2SAudio.h"
#include "audio/WAVFileReader.h"
#include "sounds.h"
#include <driver/dac.h>
#include <driver/gpio.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
DACOutput *output = nullptr;
static bool audio_i2s_active = false;
static uint32_t audio_last_sample_rate = 0;
typedef struct {
  char path[64];
} AudioRequest;
static QueueHandle_t audio_queue = nullptr;
static TaskHandle_t audio_task_handle = nullptr;
static volatile bool audio_playing = false;
static volatile bool audio_abort = false; // stop the sound that is playing (its file is about to be replaced or deleted)
//-------------------------------------------------------

#define TFT_WIDTH 320
#define TFT_HEIGHT 240
#define CONNECTION_TIMEOUT 2000 // serial connection timeout in ms

LGFX tft; /* LGFX instance */
// variable
uint16_t x, y;

// Serial packet parsing
static uint8_t packet[256];
static uint8_t packetIndex = 0;
uint8_t b = 0;
static uint8_t packetLength = 0;

unsigned long connect_timer = 0;
bool app_connected = false;
bool last_connected_state = true;
static bool boot_held_at_power_up = false;

// wewather icon
const lv_img_dsc_t weather_icon[6] = {ui_img_sun_png, ui_img_cloud_png, ui_img_rain_png, ui_img_storm_png, ui_img_snow_png, ui_img_moon_png};
// wallpaper binary files
#include "wallpaper/wallpaper_asset.h"
const lv_img_dsc_t *wallpaper_img[6] = {&sunny, &cloudy, &rainy, &stormy, &snowy, &night};
const char *climate_sounds[6] = {"climate_sunny.wav", "climate_cloudy.wav", "climate_rainy.wav", "climate_stormy.wav", "climate_snowy.wav", "climate_night.wav"};

//--------------------------------------------------------
static void audioTask(void *param) {
  const int buffer_size = 512;
  int16_t buffer[buffer_size];
  AudioRequest req;

  for (;;) {
    if (xQueueReceive(audio_queue, &req, portMAX_DELAY) != pdTRUE) {
      continue;
    }

    AudioRequest pending;
    bool has_pending = false;

    FILE *fp = fopen(req.path, "rb");
    if (!fp) {
      log_e("audio: cannot open %s", req.path);
      continue;
    }

    WAVFileReader *reader = new WAVFileReader(fp);

    // Fully reset audio output each play to avoid driver leftovers
    if (output) {
      output->stop();
      delete output;
      output = nullptr;
    }
    dac_output_disable(DAC_CHANNEL_2);
    gpio_reset_pin(GPIO_NUM_26);
    // Release LEDC on speaker pin before enabling DAC (GPIO26)
    ledcWrite(SPEAKER_CH, 0);
    ledcDetachPin(SPEAKER_PIN);
    output = new DACOutput();
    output->start(reader->sample_rate());
    audio_last_sample_rate = reader->sample_rate();
    audio_i2s_active = true;
    audio_playing = true;

    while (true) {
      int read = reader->read(buffer, buffer_size);
      if (read > 0) {
        uint8_t vol = volume;
        if (vol > 100) {
          vol = 100;
        }
        if (vol < 100) {
          for (int i = 0; i < read; i++) {
            int32_t s = (int32_t)buffer[i] * vol / 100;
            if (s > 32767) {
              s = 32767;
            } else if (s < -32768) {
              s = -32768;
            }
            buffer[i] = (int16_t)s;
          }
        }
        output->write(buffer, read);
      } else {
        break;
      }

      if (audio_abort) break;
      AudioRequest tmp;
      if (xQueueReceive(audio_queue, &tmp, 0) == pdTRUE) {
        pending = tmp;
        has_pending = true;
      }
      vTaskDelay(1);
    }

    if (output && audio_i2s_active) {
      // the last samples are still in the I2S DMA buffers (4 x 1024 frames): let them play out before the driver is removed
      if (!audio_abort && audio_last_sample_rate > 0) {
        uint32_t drain_ms = (4u * 1024u * 1000u) / audio_last_sample_rate + 20;
        vTaskDelay(pdMS_TO_TICKS(drain_ms));
      }
      output->stop();
      delete output;
      output = nullptr;
      audio_i2s_active = false;
      dac_output_disable(DAC_CHANNEL_2);
      gpio_reset_pin(GPIO_NUM_26);
    }
    // Restore LEDC tone output after DAC playback
    vTaskDelay(5);
    initSpeaker();
    vTaskDelay(5);

    fclose(fp);
    delete reader;
    audio_playing = false;

    if (has_pending) {
      xQueueOverwrite(audio_queue, &pending);
    }
  }
}

void playAudio(const char *filename) {
  if (!audio_queue || !sound_on) {
    return;
  }
  AudioRequest req;
  snprintf(req.path, sizeof(req.path), "/littlefs/%s", filename);
  req.path[sizeof(req.path) - 1] = '\0';
  xQueueOverwrite(audio_queue, &req);
}
// Stop the sound that is playing and forget the queued one, so a file in LittleFS can be replaced or deleted (an open file must not be).
void audioStopAndWait(uint16_t ms) {
  if (!audio_queue) return;
  audio_abort = true;
  uint32_t t0 = millis();
  while (audio_playing && millis() - t0 < ms) vTaskDelay(pdMS_TO_TICKS(5));
  vTaskDelay(pdMS_TO_TICKS(15)); // the task re-queues a pending request just after it stops
  xQueueReset(audio_queue);
  audio_abort = false;
}
//-----------------------------------------

void my_disp_flush(lv_disp_drv_t *disp_drv, const lv_area_t *area, lv_color_t *color_p) {
  uint32_t w = (area->x2 - area->x1 + 1);
  uint32_t h = (area->y2 - area->y1 + 1);
  tft.pushImageDMA(area->x1, area->y1, w, h, (uint16_t *)&color_p->full);
  lv_disp_flush_ready(disp_drv);
}

// touchpad callback
static bool touch_swallow = false; // this touch only woke the display: do not click what is under the finger
void my_touchpad_read(lv_indev_drv_t *indev_driver, lv_indev_data_t *data) {
  uint16_t touchX, touchY;
  bool touched = tft.getTouch(&touchX, &touchY);

  if (touched && power_activity(app_connected)) {
    touch_swallow = true;
  }
  if (!touched) {
    touch_swallow = false;
  }
  if (touched && touch_swallow) {
    data->state = LV_INDEV_STATE_REL;
  } else if (touched) {
    data->state = LV_INDEV_STATE_PR;
    data->point.x = touchX;
    data->point.y = touchY;
  } else {
    data->state = LV_INDEV_STATE_REL;
  }
}

// ---- Weather label (supports C/F) ----
static int8_t last_temp_c = 0; // signed: below 0 C is sent as two's complement
static uint8_t last_humidity = 0;
static char last_time_str[6] = "--:--"; // weather OBSERVATION time (HH:MM), shown on the 3rd line
static bool have_weather = false;

static void update_forecast_label() {
  char buf[40];
  if (!have_weather) {
    snprintf(buf, sizeof(buf), "--%s\n--%%\n--:--", use_fahrenheit ? "°F" : "°C");
  } else {
    int t = last_temp_c;
    if (use_fahrenheit) {
      t = (int)lroundf(last_temp_c * 9.0f / 5.0f + 32.0f);
    }
    snprintf(buf, sizeof(buf), "%d%s\n%u%%\n%s", t, use_fahrenheit ? "°F" : "°C", (unsigned)last_humidity, last_time_str);
  }
  lv_label_set_text(ui_main_Label_forecast, buf);
}

// Tap the weather panel on the main screen to toggle C/F (saved on the device)
static void weather_tap_cb(lv_event_t *e) {
  use_fahrenheit = !use_fahrenheit;
  update_forecast_label();
  save_display_prefs();
  clickSound();
}

// ---- Paw tap animation + click, used by both the PC app (serial) and the physical keys ----
static void paw_tap(bool flush_serial) {
  // paw up
  lv_obj_clear_flag(ui_main_Image_rightpawup, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(ui_main_Image_rightpawdown, LV_OBJ_FLAG_HIDDEN);
  layout_sync_cat(); // a typing cat widget on a custom page shows the same paw
  pets_busy(); // ASCII pets type along
  if (!flush_serial) {
    lv_task_handler(); // draw the "up" frame before the delay (serial path redraws while flushing)
  }
  vTaskDelay(100);
  clickSound();
  if (flush_serial) {
    // clear serial buffer to avoid click sound backlog
    while (Serial.available() > 0) {
      Serial.read();
      lv_task_handler(); // ensure UI updates immediately on key event
    }
  }
  // paw down
  lv_obj_clear_flag(ui_main_Image_rightpawdown, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(ui_main_Image_rightpawup, LV_OBJ_FLAG_HIDDEN);
  layout_sync_cat();
  last_sleep_check = millis(); // reset sleepy timer on key event
}

// ---- Physical key actions --------------------------------------------------------------
//  short press (Key1/Key2/Key3) : paw tap + click, tap counter +1 (saved to flash when idle)
//  hold Key1 (0.6 s)            : happy cat (eyes shut for a moment)
//  hold Key2 (0.6 s)            : sleepy cat (falls asleep until next activity)
//  Key1 + Key2 together         : info toast (firmware version + lifetime taps)
//  Key1 + Key2 held 2 s         : reset tap counter
static uint32_t tap_count = 0;
static bool tap_dirty = false;
static unsigned long tap_last_ms = 0;
static lv_obj_t *toast_label = NULL;
static unsigned long toast_until = 0;

static void show_toast(const char *text, uint32_t ms = 3000) {
  if (toast_label == NULL) {
    toast_label = lv_label_create(lv_layer_top());
    lv_obj_set_style_text_font(toast_label, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(toast_label, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_bg_color(toast_label, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(toast_label, LV_OPA_70, LV_PART_MAIN);
    lv_obj_set_style_radius(toast_label, 8, LV_PART_MAIN);
    lv_obj_set_style_pad_all(toast_label, 6, LV_PART_MAIN);
    lv_obj_align(toast_label, LV_ALIGN_BOTTOM_MID, 0, -8);
  }
  lv_label_set_text(toast_label, text);
  lv_obj_align(toast_label, LV_ALIGN_BOTTOM_MID, 0, -8);
  lv_obj_clear_flag(toast_label, LV_OBJ_FLAG_HIDDEN);
  toast_until = millis() + ms;
}

// ---- Key event packet, sent to a connected TapTapPaw app (any app that speaks this protocol can use it):
// Key event: [0xFF] [0x05] [len=6] [key] [type] [count b0] [count b1] [count b2] [count b3]
//   key   : 1..3 = KEY1..KEY3, 0 = two-key combo
//   type  : 1 press, 2 long press, 3 combo, 4 combo long (counter reset)
//   count : lifetime tap counter, uint32 little-endian
// Mood command (app -> board): [0xFF] [0x06] [len=1] [mood]   mood: 0 normal, 1 happy, 2 sleepy
static void emit_key_event(uint8_t key, uint8_t type) {
#if KEY_SERIAL_EVENTS
  if (!app_connected) return; // no app listening, keep the serial line quiet
  uint8_t pkt[9] = {0xFF, 0x05, 6, key, type,
                    (uint8_t)(tap_count & 0xFF), (uint8_t)((tap_count >> 8) & 0xFF),
                    (uint8_t)((tap_count >> 16) & 0xFF), (uint8_t)((tap_count >> 24) & 0xFF)};
  Serial.write(pkt, sizeof(pkt));
#endif
}

// ---- Wallpaper (weather picks one; the ACT_WALLPAPER_NEXT key action can override it until the weather group changes)
static const char *wallpaper_names[6] = {"sunny", "cloudy", "rainy", "stormy", "snowy", "night"};
static uint8_t wallpaper_idx = 0;
static void apply_wallpaper(uint8_t idx) {
  wallpaper_idx = idx;
  lv_obj_set_style_bg_img_src(ui_Screen_main, wallpaper_img[idx], LV_PART_MAIN | LV_STATE_DEFAULT);
  lv_obj_set_style_bg_img_src(ui_Screen_setting, wallpaper_img[idx], LV_PART_MAIN | LV_STATE_DEFAULT);
  layout_on_wallpaper(idx); // custom pages with a weather-driven background follow
}

// ---- Key actions. Which gesture runs which action is the key map (keymap.cpp, settings screen "More >").
// Defaults equal the original behaviour: tap = paw tap, Key1 hold = happy, Key2 hold = sleepy,
// Key1+Key2 = info toast, Key1+Key2 held = reset tap counter.
static void run_key_action(uint8_t action) {
  char buf[48];
  switch (action) {
    case ACT_PAW_TAP:
      paw_tap(false);
      tap_count++;
      layout_feed_taps(tap_count);
      tap_dirty = true;
      tap_last_ms = millis();
      break;
    case ACT_HAPPY:
      set_mood(MOOD_HAPPY);
      beepbeep();
      break;
    case ACT_SLEEPY:
      set_mood(MOOD_SLEEPY);
      offSound();
      break;
    case ACT_TOGGLE_UNIT:
      use_fahrenheit = !use_fahrenheit;
      update_forecast_label();
      save_display_prefs();
      clickSound();
      break;
    case ACT_TOGGLE_INVERT:
      invert_flip = !invert_flip;
      tft.invertDisplay(invert_flip);
      lv_obj_invalidate(lv_scr_act());
      save_display_prefs();
      clickSound();
      break;
    case ACT_MUTE:
      sound_on = !sound_on;
      if (sound_on) {
        lv_obj_add_state(ui_setting_Switch_sound, LV_STATE_CHECKED);
      } else {
        lv_obj_clear_state(ui_setting_Switch_sound, LV_STATE_CHECKED);
      }
      pref.begin("config", false);
      pref.putBool("sound_on", sound_on);
      pref.end();
      show_toast(sound_on ? "sound on" : "sound off", 1500);
      clickSound(); // silent when just muted
      break;
    case ACT_BRIGHTNESS_STEP: {
      static const uint8_t steps[] = {20, 60, 100, 150, 200}; // slider range is 1..200
      uint8_t next = steps[0];
      for (uint8_t s : steps) {
        if (s > brightness) {
          next = s;
          break;
        }
      }
      brightness = next;
      if (!dim) tft.setBrightness(brightness); // in the dark the light sensor dim level stays in charge
      lv_slider_set_value(ui_setting_Slider_backlight, brightness, LV_ANIM_OFF);
      pref.begin("config", false);
      pref.putUChar("brightness", brightness);
      pref.end();
      snprintf(buf, sizeof(buf), "brightness %u%%", (unsigned)(brightness * 100 / 200));
      show_toast(buf, 1500);
      clickSound();
      break;
    }
    case ACT_WALLPAPER_NEXT:
      apply_wallpaper((wallpaper_idx + 1) % 6);
      snprintf(buf, sizeof(buf), "wallpaper: %s", wallpaper_names[wallpaper_idx]);
      show_toast(buf, 1500);
      clickSound();
      break;
    case ACT_INFO:
      snprintf(buf, sizeof(buf), "v%s  |  taps: %lu", firmware_version, (unsigned long)tap_count);
      show_toast(buf);
      clickSound();
      break;
    case ACT_RESET_TAPS:
      tap_count = 0;
      layout_feed_taps(0);
      tap_dirty = false;
      tap_count_save(0);
      show_toast("tap counter reset");
      beepbeep();
      break;
    case ACT_NONE:
    case ACT_APP_ONLY:
    default:
      break; // nothing locally
  }
}

// used by the layout engine (layout.cpp): button widgets run the same actions as the physical keys
void board_key_action(uint8_t key_action) { run_key_action(key_action); }
void ui_toast(const char *text, uint32_t ms) { show_toast(text, ms); }

static void handle_key_event(const KeyEvent &ev) {
  log_i("key event: key=%u type=%u", ev.key, ev.type);
  if (ev.type < KEY_EVT_PRESS || ev.type > KEY_EVT_COMBO_LONG) return;
  uint8_t act = keymap_action(ev.key, ev.type);
  // a physical key tap plays that key's custom Button sound (Key1 -> Button sound 1, Key2 -> 2, Key3 -> 3) instead of the plain click
  if (act == ACT_PAW_TAP && ev.type == KEY_EVT_PRESS && ev.key >= 1 && ev.key <= 3 && sound_has_custom(lc::SND_BUTTON1 + ev.key - 1)) {
    click_mute_until = millis() + 400;
    sound_play(lc::SND_BUTTON1 + ev.key - 1);
  }
  run_key_action(act);
  emit_key_event(ev.key, ev.type); // sent for every gesture, whatever it is mapped to
}

static void keys_housekeeping() {
  unsigned long now = millis();
  if (toast_label != NULL && !lv_obj_has_flag(toast_label, LV_OBJ_FLAG_HIDDEN) && now > toast_until) {
    lv_obj_add_flag(toast_label, LV_OBJ_FLAG_HIDDEN);
  }
  if (tap_dirty && now - tap_last_ms >= TAP_SAVE_IDLE_MS) {
    tap_count_save(tap_count);
    tap_dirty = false;
  }
}

// ---- Show new weather: used by the serial weather packet (0x03) and by WiFi mode (wifi_sync.cpp)
static void apply_weather(uint8_t weather_group, int8_t temp_c, uint8_t humidity, uint8_t hh, uint8_t mm) {
  last_temp_c = temp_c; // signed, so sub-zero temperatures display correctly
  last_humidity = humidity;
  layout_feed_weather(weather_group, temp_c, humidity, hh, mm);

  char time_str[6]; // HH:MM + null
  snprintf(time_str, sizeof(time_str), "%02d:%02d", hh, mm);

  // climate animation - update weather icon and background based on weather group
  static int current_weather_group = -1;
  if (weather_group < 6 && weather_group != current_weather_group) {
    current_weather_group = weather_group;
    // Update wallpaper only when the weather group changes
    apply_wallpaper(weather_group);
    lv_img_set_src(ui_main_Image_weatherIcon, &weather_icon[weather_group]);
    sound_play(lc::SND_CLIMATE_SUNNY + weather_group); // custom copy if there is one, else climate_<weather>.wav
  }

  strlcpy(last_time_str, time_str, sizeof(last_time_str));
  have_weather = true;
  update_forecast_label();
}

// ---- Data source indicator (top right of the music panel) --------------------------------
//  USB symbol = TapTapPaw desktop app (default for any serial feed), "WEB" = web-sync page,
//  WiFi symbol = ESP32 WiFi mode, warning symbol = nothing connected.
// Source packet (host -> board): [0xFF] [0x07] [len=1] [src]   src: 1 desktop app, 2 web page
// Hosts that never send it (the desktop app) stay on "USB app"; the web page sends it every second.
enum DataSource : uint8_t { SRC_NONE = 0, SRC_USB_APP = 1, SRC_WEB = 2, SRC_WIFI = 3 };
static uint8_t data_source = SRC_USB_APP;

// Board -> host event from a button widget: [0xFF] [0x13] [len=3] [action] [arg lo] [arg hi]   (layout_core.h BtnAction)
// Only sent to the web page (it tags itself with source 0x07 = 2); the desktop app does not know this packet.
void host_send_event(uint8_t action, uint16_t arg) {
  if (!app_connected || data_source != SRC_WEB) {
    show_toast("needs the web page connected", 2000);
    return;
  }
  uint8_t pkt[6] = {0xFF, 0x13, 3, action, (uint8_t)(arg & 0xFF), (uint8_t)(arg >> 8)};
  Serial.write(pkt, sizeof pkt);
}

// RGB LED: a focus sign in the layout shows busy (red) / available (green); otherwise green = host connected, red = none.
void status_led_update() {
  if (power_state() == POWER_ASLEEP) return; // stays off while the display sleeps
  int8_t f = layout_focus_led();
  bool red = f >= 0 ? f == 1 : !app_connected;
  if (red) led_color(0, 1, 1);
  else led_color(1, 0, 1);
}

static void show_source() {
  const char *txt = LV_SYMBOL_USB;
  uint32_t color = 0x00FF00;
  if (!app_connected) {
    if (wifi_sync_connected()) {
      txt = LV_SYMBOL_WIFI; // no host, but the board is getting time and weather over WiFi
    } else {
      txt = LV_SYMBOL_WARNING;
      color = 0xFFFF00;
    }
  } else if (data_source == SRC_WEB) {
    txt = "WEB";
  }
  lv_obj_set_style_text_color(ui_main_Label_connection, lv_color_hex(color), LV_PART_MAIN);
  lv_label_set_text(ui_main_Label_connection, txt);
}

//---- Serial packet format for system status:
// Status: [0xFF] [0x01] [len] [evt] [cpu] [mem] [batt] [chg] [hr] [min] [sec] [media]
// Music:  [0xFF] [0x02] [len] [title_len] [title...] [artist_len] [artist...]
void serial_parse(byte b) {
  // --- State Machine for Packet Parsing ---

  // State 0: Waiting for start byte (0xFF)
  if (packetIndex == 0) {
    if (b == 0xFF) {
      packet[packetIndex++] = b; // Store 0xFF, advance to state 1
    }
    // else, discard byte and remain in state 0
    return;
  }

  // We are inside a packet, store the byte.
  // Check for buffer overflow before storing.
  if (packetIndex < sizeof(packet)) {
    packet[packetIndex++] = b;
  } else {
    packetIndex = 0; // Buffer overflow, reset parser
    return;
  }

  // Firmware version request: [0xFF][0x00]
  if (packetIndex == 2 && packet[0] == 0xFF && packet[1] == 0x00) {
    log_i("Firmware version: %s", firmware_version);
    packetIndex = 0;
    packetLength = 0;
    connect_timer = millis();
    led_color(0, 0, 0); // green on to serial connected
    return;
  }

  // Determine packet length once we have enough info (at least 3 bytes).
  // This is only done once per packet.
  if (packetLength == 0 && packetIndex >= 3) {
    if (packet[1] == 0x01) { // System Status Packet
      // Total length = data_length (packet[2]) + 3 header bytes
      packetLength = packet[2] + 3;
    } else if (packet[1] == 0x02) { // Music Packet
      // Total length = data_length (packet[2]) + 3 header bytes
      packetLength = packet[2] + 3;
    } else if (packet[1] == 0x03) { // Weather Packet
      // Total length = data_length (packet[2]) + 3 header bytes
      packetLength = packet[2] + 3;
    } else if (packet[1] == 0x04) { // Settings Packet
      packetLength = packet[2] + 3;
    } else if (packet[1] == 0x06) { // Mood command
      packetLength = packet[2] + 3;
    } else if (packet[1] == 0x07) { // Source tag
      packetLength = packet[2] + 3;
    } else if (packet[1] == 0x08) { // Key map
      packetLength = packet[2] + 3;
    } else if (packet[1] == 0x09 || packet[1] == 0x0A) { // WiFi credentials / location
      packetLength = packet[2] + 3;
    } else if (layout_packet_id(packet[1])) { // layout upload (0x0B..0x0F, 0x11, 0x14), see docs/WIDGETS.md
      packetLength = packet[2] + 3;
    } else if (packet[1] == 0x12) { // date
      packetLength = packet[2] + 3;
    }

    // Sanity check the calculated length. If invalid, reset the parser.
    if (packetLength > sizeof(packet) || packetLength == 0) {
      packetIndex = 0;
      packetLength = 0;
      return;
    }
  }

  // If we have a defined length and have read all bytes, process the packet
  if (packetLength > 0 && packetIndex >= packetLength) {

#ifdef DEBUG_PACKET
    char packetdata[100];
    snprintf(packetdata, sizeof(packetdata), "%d %d %d %d %d %d %d %d %d %d %d %d %d", packet[0], packet[1], packet[2], packet[3], packet[4], packet[5], packet[6], packet[7], packet[8], packet[9], packet[10]); //"/ Convert bytes to string and store in packetdata
    lv_textarea_set_text(ui_setting_Textarea_message, packetdata); // Display raw packet data in the debug textarea
#endif

    // System Status Packet
    if (packet[1] == 0x01) {

      // Parse the packet and update global state variables
      evt = packet[3];
      cpu = packet[4];
      mem_used = packet[5];
      battery = packet[6];
      charging = (packet[7] > 0) ? true : false;

      bool keyDown = (evt & 0x01) != 0;
      bool mouseMove = (evt & 0x02) != 0;
      bool mouseClick = (evt & 0x04) != 0;
      bool mouseScroll = (evt & 0x08) != 0;

      // keyboard tapping animation
      if (keyDown) {
        paw_tap(true);
      }

      /*
      // keyboard tapping animation
    if (keyDown != last_keyDown) {
      clickSound();

      if (!keyDown) {
        lv_obj_clear_flag(ui_main_Image_rightpawdown, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(ui_main_Image_rightpawup, LV_OBJ_FLAG_HIDDEN);
      } else {
        lv_obj_clear_flag(ui_main_Image_rightpawup, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(ui_main_Image_rightpawdown, LV_OBJ_FLAG_HIDDEN);
      }
      last_keyDown = keyDown;
      last_sleep_check = millis(); // reset sleepy timer on key event
       while (Serial.available() > 0) {
        Serial.read();
        lv_task_handler(); // ensure UI updates immediately on key event
      }
    }
*/

      // mouse move animation
      if (mouseMove != last_mouseMove) {
        if (mouseMove) {
          if (random_mouse_timer == NULL) {
            random_mouse_timer = lv_timer_create(random_mouse_task, 100, NULL);
          }
        } else {
          if (random_mouse_timer != NULL) {
            lv_timer_del(random_mouse_timer);
            random_mouse_timer = NULL;
          }
        }
        last_mouseMove = mouseMove;
        last_sleep_check = millis(); // reset sleepy timer on mouse event
      }

      // Process Music Packet send only when track changes
    } else if (packet[1] == 0x02) {
      uint8_t title_len = packet[3];
      uint8_t artist_len_index = 4 + title_len;
      uint8_t artist_len = packet[artist_len_index];
      uint8_t artist_start_index = artist_len_index + 1;

      char title[title_len + 1];
      memcpy(title, &packet[4], title_len);
      title[title_len] = '\0';

      char artist[artist_len + 1];
      memcpy(artist, &packet[artist_start_index], artist_len);
      artist[artist_len] = '\0';

      // Update the UI with the new track information
      media_track_status(title, artist);

      // packet  type is 0x03 (weather)
    } else if (packet[1] == 0x03) {
      apply_weather(packet[3], (int8_t)packet[4], packet[5], packet[6], packet[7]); // group (0-5), temp C (signed), humidity, HH, MM

      // Settings packet: [0xFF][0x04][len=1][flags] bit0 = Fahrenheit, bit1 = flip color inversion
    } else if (packet[1] == 0x04) {
      bool want_fahr = (packet[3] & 0x01) != 0;
      bool want_invert = (packet[3] & 0x02) != 0;
      bool changed = false;
      if (want_invert != invert_flip) {
        invert_flip = want_invert;
        tft.invertDisplay(invert_flip);
        lv_obj_invalidate(lv_scr_act());
        changed = true;
      }
      if (want_fahr != use_fahrenheit) {
        use_fahrenheit = want_fahr;
        update_forecast_label();
        changed = true;
      }
      if (changed) {
        save_display_prefs();
      }

      // Mood command: [0xFF][0x06][len=1][mood] 0 normal, 1 happy, 2 sleepy
    } else if (packet[1] == 0x06) {
      if (packet[2] >= 1 && packet[3] <= MOOD_SLEEPY) {
        set_mood(packet[3]);
      }

      // Source tag: [0xFF][0x07][len=1][src] 1 desktop app, 2 web page
    } else if (packet[1] == 0x07) {
      if (packet[2] >= 1 && (packet[3] == SRC_USB_APP || packet[3] == SRC_WEB) && packet[3] != data_source) {
        data_source = packet[3];
        show_source();
      }

      // Key map: [0xFF][0x08][len=6][K1 tap][K1 hold][K2 tap][K2 hold][combo][combo hold], values are KeyAction (keymap.h).
      // The whole packet is ignored if any value is out of range.
    } else if (packet[1] == 0x08) {
      if (packet[2] == SLOT_COUNT && keymap_set_all(&packet[3], SLOT_COUNT)) {
        ui_ext_refresh();
      }

      // WiFi credentials: [0xFF][0x09][len][ssid_len][ssid...][pass_len][pass...]  (empty ssid = forget). WiFi build only.
    } else if (packet[1] == 0x09) {
      uint8_t n = packet[2], sl = (n >= 2) ? packet[3] : 255;
      if (sl <= 32 && (uint8_t)(2 + sl) <= n) {
        uint8_t pl = packet[4 + sl];
        if (pl <= 63 && (uint8_t)(2 + sl + pl) == n) {
          char ssid_buf[33], pass_buf[64];
          memcpy(ssid_buf, &packet[4], sl);
          ssid_buf[sl] = '\0';
          memcpy(pass_buf, &packet[5 + sl], pl);
          pass_buf[pl] = '\0';
          wifi_sync_set_credentials(ssid_buf, pass_buf);
        }
      }

      // WiFi location: [0xFF][0x0A][len=8][lat int32 LE][lon int32 LE], degrees * 100000
    } else if (packet[1] == 0x0A) {
      if (packet[2] == 8) {
        int32_t la, lo;
        memcpy(&la, &packet[3], 4);
        memcpy(&lo, &packet[7], 4);
        wifi_sync_set_location(la / 100000.0f, lo / 100000.0f);
      }

      // Layout upload: [0xFF][0x0B..0x0F | 0x11 | 0x14][len][payload]. Answered with an ack packet 0x10 (layout_core.h).
    } else if (layout_packet_id(packet[1])) {
      layout_packet(packet, packetLength);

      // Date: [0xFF][0x12][len=4][year - 2000][month 1-12][day 1-31][weekday 0 = Sunday]
    } else if (packet[1] == 0x12) {
      if (packet[2] == 4 && packet[4] >= 1 && packet[4] <= 12 && packet[5] >= 1 && packet[5] <= 31 && packet[6] <= 6) {
        layout_feed_date(2000 + packet[3], packet[4], packet[5], packet[6]);
      }
    } // else packet  type is 0x02 (music), which is handled above
    // Reset packet index for next frame
    packetIndex = 0;
    packetLength = 0;
  }
  connect_timer = millis(); // reset connection timer on serial activity
}

// ################### SETUP ############################

void setup() {
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0); // disable brownout detection
  // init communication
  randomSeed(esp_random());
  Serial.setRxBufferSize(2048);
  Serial.begin(115200);
  Serial.printf("[ TapTapPaw ] - Va&Cob\nFirmware Version: %s\nBuild Time: %s %s\n\n", firmware_version, __DATE__, __TIME__);

  initLittleFS();
  // init audio queue and task
  audio_queue = xQueueCreate(1, sizeof(AudioRequest));
  if (audio_queue) {
    xTaskCreatePinnedToCore(audioTask, "audioTask", 4 * 1024, nullptr, 0, &audio_task_handle, 0);
  } else {
    log_e("Audio queue create failed");
  }

  // pin configuration
  analogSetAttenuation(ADC_0db); // 0dB(1.0 ครั้ง) 0~800mV   for LDR
  pinMode(LDR_PIN, ANALOG); // ldr analog input read brightness
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  boot_held_at_power_up = (digitalRead(BUTTON_PIN) == LOW); // BOOT held at power-up: touch calibration AND layout safe mode (layout.cpp)
  pinMode(LED_RED_PIN, OUTPUT);
  pinMode(LED_GREEN_PIN, OUTPUT);
  pinMode(LED_BLUE_PIN, OUTPUT);

  // init speaker
  initSpeaker();
  led_color(1, 1, 1); // all off

  // init TFT
  tft.begin();
  tft.setBrightness(brightness);

#if (BOARD != USE_PURPLE_28_CAPACITIVE)
  // screen calibration for resistive touch
  uint16_t calData[8];
  pref.begin("touch", false);
  bool have_cal = (pref.getBytes("calData", calData, sizeof(calData)) == sizeof(calData));
  // Calibrate when BOOT is held at power-up, or when no calibration has ever been saved (first run).
  if (digitalRead(BUTTON_PIN) == LOW || !have_cal) {
    tft.calibrateTouch(calData, TFT_WHITE, TFT_BLACK, 15);
    pref.putBytes("calData", calData, sizeof(calData));
    log_i("Touch calibration saved.");
  } else {
    tft.setTouchCalibrate(calData);
    log_i("Touch calibration loaded.");
  }
  pref.end();
#endif

  const uint16_t screenWidth = tft.width();
  const uint16_t screenHeight = tft.height();

  lv_init();
  // LVGL display buffers
  static lv_disp_draw_buf_t draw_buf;
  // Allocate buffer for 1/10 of the screen size
  static lv_color_t buf1[TFT_WIDTH * TFT_HEIGHT / 10];
  static lv_color_t buf2[TFT_WIDTH * TFT_HEIGHT / 10];
  lv_disp_draw_buf_init(&draw_buf, buf1, buf2, TFT_WIDTH * TFT_HEIGHT / 10);

  // Register display driver
  static lv_disp_drv_t disp_drv;
  lv_disp_drv_init(&disp_drv);
  disp_drv.hor_res = screenWidth;
  disp_drv.ver_res = screenHeight;
  disp_drv.flush_cb = my_disp_flush;
  disp_drv.draw_buf = &draw_buf;
  lv_disp_drv_register(&disp_drv);

  // Touch input driver
  static lv_indev_drv_t indev_drv;
  lv_indev_drv_init(&indev_drv);
  indev_drv.type = LV_INDEV_TYPE_POINTER;
  indev_drv.read_cb = my_touchpad_read;
  lv_indev_drv_register(&indev_drv);

  // -------- App start here ---------------
  lvgl_littlefs_init();

  ui_init(); // start ui and display
  // set background image
  lv_obj_set_style_bg_img_src(ui_Screen_setting, wallpaper_img[0], LV_PART_MAIN | LV_STATE_DEFAULT);
  lv_obj_set_style_bg_img_src(ui_Screen_main, wallpaper_img[0], LV_PART_MAIN | LV_STATE_DEFAULT);

  // set symbole
  lv_label_set_text(ui_main_Label_charge, LV_SYMBOL_CHARGE);
  lv_label_set_text(ui_setting_Label_version, version.c_str());

  // load config
  load_config();
  lv_obj_set_width(ui_main_Label_forecast, LV_SIZE_CONTENT); // room for "104°F"
  update_forecast_label();
  lv_obj_add_flag(ui_main_Panel_weather, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(ui_main_Label_forecast, LV_OBJ_FLAG_EVENT_BUBBLE); // taps on the text/icon reach the panel
  lv_obj_add_flag(ui_main_Image_weatherIcon, LV_OBJ_FLAG_EVENT_BUBBLE);
  lv_obj_add_event_cb(ui_main_Panel_weather, weather_tap_cb, LV_EVENT_CLICKED, NULL);

  keys_init(); // physical MX keys on CN1/P3
  tap_count = tap_count_load();
  layout_feed_taps(tap_count);
  keymap_load(); // key gesture -> action map
  power_load(); // idle behaviour setting
  ui_ext_init(); // "More >" button + extra settings screen
  layout_begin(boot_held_at_power_up); // custom widget layout from LittleFS, with safe mode (layout.cpp)
  pet_init(); // tap the cat to pet it; waiting style setting
  wifi_sync_begin(); // WiFi mode task (no-op in the normal build)
  ble_keys_begin(); // Bluetooth keyboard (esp32dev_ble build only, else a no-op)
  
  //test sound effect
  /*
  for (int i = 0; i < 6; i++) {
    log_i("Weather sound %d: %s", i, climate_sounds[i]);
    playAudio(climate_sounds[i]);
    vTaskDelay(pdTICKS_TO_MS(5000)); // delay to avoid spamming logs
  }*/
  

} // setup

// #################### MAIN  #####################

void loop() {
#ifdef DEBUG_TOUCH
  if (tft.getTouch(&x, &y)) {
    f("Touch raw: %d , %d\n", x, y);
  }
#endif

  lv_task_handler();
  layout_poll(); // apply a layout that was just uploaded
  autoDim(); // handle auto dimming based on ambient light
  sleepy_animation(); // handle sleepy animation (or cheerful play while waiting)
  pet_poll(); // a tap on the cat
  eye_blink_animation(); // handle eye blinking animation

  // up to 256 bytes per pass (was 1): picture uploads move 64 KB, one byte per loop pass made that crawl
  for (int n = 0; n < 256 && Serial.available(); n++) {
    b = Serial.read();
    serial_parse(b);
  }

  KeyEvent kev;
  if (keys_poll(kev)) { // physical keys: tap, hold, combo (see handle_key_event)
    if (power_activity(app_connected)) {
      keys_swallow_held(); // display was asleep: this press only wakes it, no tap and no follow-up long press
    } else {
      handle_key_event(kev);
    }
  }
  keys_housekeeping();

  //---- Update Animation every 1 second
  unsigned long current_time = millis();
  if (current_time - last_chart_update >= 1000) {
    last_chart_update = current_time;
    chart_animation(cpu, mem_used, battery, charging); // Update chart with current system status from packet
    uint8_t clk_h = packet[8], clk_m = packet[9], clk_s = packet[10]; // time from the last status packet
    if (!app_connected) {
      uint8_t wh, wm, ws;
      if (wifi_sync_time(wh, wm, ws)) { // no host: use NTP time from WiFi mode if it has synced
        clk_h = wh;
        clk_m = wm;
        clk_s = ws;
      }
    }
    clock_animation(clk_h, clk_m, clk_s); // Update clock animation
    media_play_status((packet[11])); // Update media status based on packet data
  }

  //---- Serial port connection status check
  if (millis() - connect_timer > CONNECTION_TIMEOUT)
    app_connected = false;
  else
    app_connected = true;

  if (app_connected != last_connected_state) {
    if (!app_connected) { // serial disconnected
      led_color(0, 1, 1); // all on to indicate  no connection
      status_led_update(); // unless a focus sign owns the LED
      if (random_mouse_timer != NULL) {
        lv_timer_del(random_mouse_timer);
        random_mouse_timer = NULL;
      }
      data_source = SRC_USB_APP; // forget the old host; a reconnecting desktop app sends no tag
      show_source(); // warning symbol: nothing connected
      lv_label_set_text(ui_main_Label_status, "[ Status ]");
      lv_label_set_text(ui_main_Label_title, "Youtube/Spotify/Music");
      lv_label_set_text(ui_main_Label_artist, "* Swipe down for setting *");
      // beep();
      sound_play(lc::SND_DISCONNECT);
    } else { // serial connected
      power_wake(true); // display on at the right brightness (wakes the panel if it was asleep)

      led_color(1, 0, 1); // green on to serial connected
      status_led_update();
      show_source();
      // beepbeep();
      sound_play(lc::SND_CONNECT);
    }
    last_connected_state = app_connected;
  }
  // idle dim / display sleep, a setting (power.cpp). Default: never. Replaces the fixed 5 minute sleep.
  power_poll(app_connected);

  // WiFi mode: idles while a serial host is connected; shows its weather when there is none
  wifi_sync_host_present(app_connected);
  static bool last_wifi_up = false;
  bool wifi_up = wifi_sync_connected();
  if (wifi_up != last_wifi_up) {
    last_wifi_up = wifi_up;
    show_source();
  }
  WifiWeather ww;
  if (!app_connected && wifi_sync_poll_weather(ww)) {
    apply_weather(ww.group, ww.temp_c, ww.humidity, ww.hour, ww.minute);
  }

  //------------------------------------
} // loop
