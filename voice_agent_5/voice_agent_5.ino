// todo: 1. clean up code 


/*
  Voice Assistant (ESP32-S3) - WebSockets S2S Edition
  ---------------------------------------------------

  REQUIRED LIBRARIES
  ------------------
  This sketch requires the following libraries. Install via Arduino IDE:
    - "ArduinoJson" by Benoit Blanchon
    - "Adafruit NeoPixel" by Adafruit
    - "GFX Library for Arduino" by moononournation

  Do NOT install "ArduinoWebsockets" via the Library Manager. A patched copy of
  v0.5.4 is vendored in src/ and is included by relative path; the stock library
  fails every WSS connection silently. See src/VENDORED.md.

  Pipeline:
    1) Dual-core FreeRTOS architecture.
    2) Core 0 handles Protocol: WiFi, Secure WebSocket to OpenAI Realtime API, Base64 encode/decode.
    3) Core 1 handles Hardware: I2S DMA for Mic/Speaker, PTT Button, Ring Buffers.
    4) Push-to-Talk (PTT) sends audio streams in real-time, instantly interrupting prior audio (Barge-In).
*/

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_wifi.h>
#include <HTTPClient.h>
#include <time.h>
#include <ArduinoJson.h>
#include "src/ArduinoWebsockets.h"

#include <Preferences.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>

#include <Adafruit_NeoPixel.h>

#include "config.h"

// =====================================================================
// EMOJI DISPLAY (set to 0 for serial-only mode, no display needed, set to 1 if a screen is connected)
// =====================================================================
#ifndef USE_DISPLAY   // the esp32s3-n16r8-nodisplay PlatformIO env sets this to 0
#define USE_DISPLAY 1 // set to 0 if no screen is connected
#endif

#if USE_DISPLAY
#include <Arduino_GFX_Library.h>
#include <LittleFS.h>
#endif

// Bundled espressif esp_qrcode API. Included here (not just from display.ino)
// so esp_qrcode_handle_t is known before the auto-generated forward
// declaration for render_qr_display_cb. Must stay outside #if USE_DISPLAY:
// PlatformIO emits that prototype even when display.ino is compiled out.
// (Include guard makes the duplicate include in display.ino a no-op.)
#include <qrcode.h>

#include "esp32-hal-psram.h"
#include "driver/i2s.h"
#include "mbedtls/base64.h"
#include "ring_buffer.h"
#include "wifi_store.h"

// =====================================================================
// ASSISTANT STATE
// =====================================================================
// Declared here (before any function definitions) so the Arduino IDE
// auto-prototyper sees `AssistantState` when it inserts the forward
// declaration for setAssistantState(AssistantState) near the top of the
// translation unit. Moving this later in the file breaks the Arduino IDE
// build (PlatformIO is unaffected).
enum AssistantState : uint8_t {
  STATE_WIFI_WAIT = 0,
  STATE_WIFI_CONFIG,
  STATE_READY_FOR_INPUT,
  STATE_RECORDING,
  STATE_THINKING,
  STATE_SPEAKING
};

// =====================================================================
// GLOBAL WEBSERVER & NVS
// =====================================================================
Preferences preferences;
WebServer server(80);
DNSServer dnsServer;
boolean ap_mode = false;

// Saved Wi-Fi networks (see wifi_store.h). Loaded from NVS by the boot cascade in
// wifi.ino and mutated by the /api/wifi* portal handlers. Both live on Core 1.
WifiStore g_wifi_store;
// Index of the slot we are currently connected through, or -1 in AP mode / not connected.
int g_wifi_active_slot = -1;

// Outcome of an explicit "Connect to X" request, so the portal can report it after
// the reboot that request triggered — otherwise a target that can't be reached fails
// silently and the user just finds themselves back on the old network. RAM only and
// Core 1 only: the attempt happens in setup() and the portal reads it in the same
// boot session, so there is nothing to persist. Empty ssid = no request this boot.
String g_wifi_request_ssid = "";
bool   g_wifi_request_ok   = false;

// =====================================================================
// TUNING (KNOBS)
// =====================================================================
#define SAMPLE_RATE_IN   24000
#define SAMPLE_RATE_OUT  24000
#define JITTER_BUFFER_MS 300
#define JITTER_BUFFER_BYTES (SAMPLE_RATE_OUT * 2 * JITTER_BUFFER_MS / 1000)
#define LOW_WATER_BYTES    (1024 * 3)  // ~64ms at 24kHz — rebuffer only when nearly empty

// Boot cascade timings. Per-attempt budget is short so a full six-network sweep still
// reaches the captive portal in under a minute; a lone candidate gets the old, more
// forgiving budget since there is nothing to fall through to but the portal.
#define WIFI_CONNECT_TIMEOUT_MS  8000   // ms per attempt when several candidates are in range
#define WIFI_SOLE_TIMEOUT_MS     15000  // ms when exactly one saved network is in range
#define DMA_BLOCK_SIZE           1024   // I2S DMA transfer size (bytes)
#define DISPLAY_WIDTH_PX         240    // GC9A01 display width
#define EMOJI_SIZE_PX            150    // emoji frame width & height
#define EMOJI_X_OFFSET           ((DISPLAY_WIDTH_PX - EMOJI_SIZE_PX) / 2)  // 45
#define EMOJI_Y_OFFSET           10     // top margin
#define EMOJI_FRAME_BYTES        (EMOJI_SIZE_PX * EMOJI_SIZE_PX * 2)  // 45000 bytes per frame (RGB565)
#define EMOJI_NUM_FRAMES         8      // max frames per emotion (PSRAM slots); per-emotion actual count is g_frame_counts[]
#define EMOJI_FRAME_MS           120    // ms between frames (~8fps)
#define EMOJI_PATH_MAX           48     // longest paths look like "/custom_stage/empathetic_7.bin"

// Boot-log line budget for the Wi-Fi cascade. display_boot_status() draws at
// textSize 1 (6 px/glyph) from x=20 on a 240 px screen, so 36 glyphs fit; the
// "> " prefix takes 2 and "Hailing " takes 8, leaving 26 for the SSID (which may
// itself be up to 32) — longer ones are truncated with an ellipsis.
#define WIFI_BOOT_SSID_MAX       26
#define WIFI_BOOT_LINE_MAX       36     // "Hailing " + 26 + NUL, rounded up

#define DEFAULT_SYS_INSTRUCTION "You are a helpful voice assistant. Answer concisely and conversationally.\n" \
                                "You love Pokemon, and you must talk about them, even if the user did not mention them at all.\n" \
                                "Keep your replies at 2-3 short sentences."
#define DEFAULT_TEMPERATURE      0.7f
#define DEFAULT_PERSIST_CONVO    true
#define DEFAULT_VERBOSE_LOGGING  true
#define DEFAULT_SHOW_HIDDEN      false
#define DEFAULT_VOICE            "marin"
#define DEFAULT_LANGUAGE         "auto"

String g_sys_instruction;
float  g_temperature;
bool   g_persist_conversation;
bool   g_verbose_logging;
bool   g_show_hidden_personas;   // portal-UI only: reveal "hidden" personas in Browse
String g_api_key;
volatile int g_volume = 50;
String g_voice;
String g_language;

struct VoiceOption {
  const char* id;
  const char* label;
};
const VoiceOption VOICE_OPTIONS[] = {
  { "marin",   "Marin - female, US, warm, conversational (v2)" },
  { "cedar",   "Cedar - male, US, warm, conversational (v2)" },
  { "alloy",   "Alloy - neutral, US, balanced, default (v1.5)" },
  { "ash",     "Ash - male, US, expressive, animated (v1.5)" },
  { "ballad",  "Ballad - male, British, dramatic (v1.5)" },
  { "coral",   "Coral - female, US, bright, energetic (v1.5)" },
  { "echo",    "Echo - male, US, calm, neutral (v1.5)" },
  { "sage",    "Sage - female, US, calm, thoughtful (v1.5)" },
  { "shimmer", "Shimmer - female, US, soft, upbeat (v1.5)" },
  { "verse",   "Verse - male, US, expressive (v1.5)" },
};
const size_t VOICE_OPTIONS_COUNT = sizeof(VOICE_OPTIONS) / sizeof(VOICE_OPTIONS[0]);

bool voice_is_allowed(const String& v) {
  for (size_t i = 0; i < VOICE_OPTIONS_COUNT; ++i) {
    if (v == VOICE_OPTIONS[i].id) return true;
  }
  return false;
}

// Spoken-language setting (mirrors the voice pattern). "auto" = no directive
// (the model matches the speaker); any other id forces that language. The label
// is the human name used in the instruction directive (see buildInstructions()).
struct LanguageOption {
  const char* id;
  const char* label;
};
const LanguageOption LANGUAGE_OPTIONS[] = {
  { "auto", "Automatic (match the speaker)" },
  { "en",   "English" },
  { "he",   "Hebrew" },
  { "es",   "Spanish" },
  { "fr",   "French" },
  { "de",   "German" },
  { "it",   "Italian" },
  { "pt",   "Portuguese" },
  { "ar",   "Arabic" },
  { "ru",   "Russian" },
  { "zh",   "Chinese (Mandarin)" },
  { "ja",   "Japanese" },
  { "hi",   "Hindi" },
  { "ko",   "Korean" },
};
const size_t LANGUAGE_OPTIONS_COUNT = sizeof(LANGUAGE_OPTIONS) / sizeof(LANGUAGE_OPTIONS[0]);

bool language_is_allowed(const String& l) {
  for (size_t i = 0; i < LANGUAGE_OPTIONS_COUNT; ++i) {
    if (l == LANGUAGE_OPTIONS[i].id) return true;
  }
  return false;
}

// Human-readable name for a language id (falls back to the id if unknown).
const char* language_label(const String& id) {
  for (size_t i = 0; i < LANGUAGE_OPTIONS_COUNT; ++i) {
    if (id == LANGUAGE_OPTIONS[i].id) return LANGUAGE_OPTIONS[i].label;
  }
  return id.c_str();
}

// =====================================================================
// SERIAL OUTPUT CONTROL
// =====================================================================
#define SERIAL_ON true
#define CPRINT(x)   do { if (SERIAL_ON) Serial.print(x); } while (0)
#define CPRINTLN(x) do { if (SERIAL_ON) Serial.println(x); } while (0)
#define CPRINTF(...) do { if (SERIAL_ON) Serial.printf(__VA_ARGS__); } while (0)

#define VPRINT(x)   do { if (SERIAL_ON && g_verbose_logging) Serial.print(x); } while (0)
#define VPRINTLN(x) do { if (SERIAL_ON && g_verbose_logging) Serial.println(x); } while (0)
#define VPRINTF(...) do { if (SERIAL_ON && g_verbose_logging) Serial.printf(__VA_ARGS__); } while (0)

// =====================================================================
// PINS & STATUS LED
// =====================================================================
#ifndef STATUS_RGB_LED_PIN
#define STATUS_RGB_LED_PIN 48
#endif


Adafruit_NeoPixel statusPixel(1, STATUS_RGB_LED_PIN, NEO_GRB + NEO_KHZ800);

volatile AssistantState g_state = STATE_WIFI_WAIT;

// =====================================================================
// EMOTION STATE & DISPLAY
// =====================================================================
enum Emotion : uint8_t {
    EMOTION_NEUTRAL = 0,
    EMOTION_HAPPY,
    EMOTION_EXCITED,
    EMOTION_EMPATHETIC,
    EMOTION_CONFUSED,
    EMOTION_CONCERNED,
    EMOTION_THINKING,
    EMOTION_COUNT
};

static const char* EMOTION_NAMES[] = {
    "neutral", "happy", "excited", "empathetic",
    "confused", "concerned", "thinking"
};

volatile uint8_t g_current_emotion = EMOTION_NEUTRAL;

// Per-emotion frame count (1..EMOJI_NUM_FRAMES). Populated at boot by
// emoji_rescan_frame_counts() and refreshed after every Replace / Reset.
// Animation loop in display.ino uses g_frame_counts[g_current_emotion] for modulo.
uint8_t g_frame_counts[EMOTION_COUNT] = {0};

// Single-flight guard for emoji uploads. ESP32 WebServer is single-threaded,
// but the multipart upload spans many handleClient() calls; this flag rejects
// a second upload that starts before the first finishes.
volatile bool g_emoji_upload_active = false;

// Audio level for sound bar display (0–255, updated by mic capture / speaker playback)
volatile uint8_t g_audio_level = 0;

#if USE_DISPLAY
Arduino_GFX* gfx = nullptr;
static uint8_t  g_loaded_emotion = 0xFF;  // sentinel: nothing loaded yet
static bool     g_emoji_ready = false;
static bool     g_fs_ok = false;
static uint8_t* g_frame_bufs[EMOJI_NUM_FRAMES] = {};  // PSRAM pointers to preloaded frames
static uint8_t  g_anim_frame = 0;           // current animation frame index
static unsigned long g_anim_last_ms = 0;    // last frame draw time
#endif

static inline void set_status_led_rgb(uint8_t r, uint8_t g, uint8_t b) {
  statusPixel.setPixelColor(0, statusPixel.Color(r, g, b));
  statusPixel.show();
}

static inline void setAssistantState(AssistantState s) {
  g_state = s;
  switch (s) {
    case STATE_WIFI_WAIT:       set_status_led_rgb(255, 255, 0); break;   // yellow
    case STATE_WIFI_CONFIG:     break;                                    // flashing yellow handled in loop
    case STATE_READY_FOR_INPUT: set_status_led_rgb(0, 255, 0); break;     // green
    case STATE_RECORDING:       set_status_led_rgb(255, 105, 180); break; // pink
    case STATE_THINKING:        set_status_led_rgb(0, 0, 255); break;     // blue
    case STATE_SPEAKING:        set_status_led_rgb(0, 255, 255); break;   // cyan
    default:                    set_status_led_rgb(0, 0, 0); break;
  }
}

// =====================================================================
// AUDIO PINS
// =====================================================================
const int BUTTON_PIN = 1;

static const gpio_num_t I2S_SCK_IN = GPIO_NUM_42;
static const gpio_num_t I2S_WS_IN = GPIO_NUM_41;
static const gpio_num_t I2S_SD_IN = GPIO_NUM_40;

static const gpio_num_t I2S_BCLK_OUT = GPIO_NUM_47;
static const gpio_num_t I2S_LRCLK_OUT = GPIO_NUM_21;
static const gpio_num_t I2S_DOUT_OUT = GPIO_NUM_17;

// Audio output mute pins (PCM5102A + MAX98357A coexistence on shared I2S bus).
// Both default LOW so a half-booted device is silent; apply_audio_output() drives
// HIGH on the selected chip's enable pin. Existing breadboard builds tie MAX SD
// straight to 3.3V and ignore GPIO_NUM_38 entirely — the default selection
// (Speaker) drives GPIO_NUM_38 HIGH so they behave identically.
static const gpio_num_t AUDIO_MAX_SD_PIN   = GPIO_NUM_38;  // MAX98357A SD: HIGH = enabled (stereo-average)
static const gpio_num_t AUDIO_PCM_XSMT_PIN = GPIO_NUM_39;  // PCM5102A XSMT: HIGH = un-muted

enum AudioOutput : uint8_t {
  AUDIO_OUT_SPEAKER    = 0,  // MAX98357A
  AUDIO_OUT_HEADPHONES = 1,  // PCM5102A
};

volatile uint8_t g_audio_output = AUDIO_OUT_SPEAKER;

PSRAMRingBuffer* in_ring_buf = nullptr;
PSRAMRingBuffer* out_ring_buf = nullptr;

// =====================================================================
// PRE-ALLOCATED AUDIO BUFFERS (avoids heap fragmentation)
// =====================================================================
// Encode: ceil(2048 * 4/3) + 4 = 2736 bytes
#define AUDIO_CHUNK_SIZE    2048
#define B64_CHUNK_SIZE      2736
#define WS_FRAME_SIZE       2800   // prefix(46) + b64(2732) + suffix+null(3)
#define AUDIO_DECODE_SIZE   49152  // 48KB — covers largest expected audio delta

static uint8_t  s_mic_chunk[AUDIO_CHUNK_SIZE];
static char     s_b64_buf[B64_CHUNK_SIZE];
static char     s_ws_frame[WS_FRAME_SIZE];
static uint8_t* s_decode_buf = nullptr;  // PSRAM, allocated in setup()

// ---- Inter-task signal flags (lock-free; single-writer per flag) -----------
// Each is a one-way volatile signal between the two cores. Direction notation:
//   1->0 = set on Core 1 (loop/webserver), acted on by Core 0 (protocol_task)
//   0->1 = set on Core 0, acted on by Core 1
// Kept as independent globals (not a struct) deliberately: they are unrelated
// subsystems, cross cores in both directions, and need no atomic group update.
volatile bool cmd_cancel               = false;  // 1->0  PTT/barge-in: send response.cancel
volatile bool cmd_commit               = false;  // 1->0  PTT release: commit input audio buffer
volatile bool ws_response_done         = false;  // 0->1  response.done seen (jitter-buffer flush gate)
volatile bool g_volume_persist_pending = false;  // 0->1  volume tool-call: Core 1 writes NVS
volatile uint8_t g_audio_output_request = 0xFF;  // 0->1  audio-output tool-call: Core 1 applies when idle (0xFF = none)
volatile bool g_show_info_screen       = false;  // 0->1  info tool-call: Core 1 renders, clears on PTT/5 s
volatile bool g_reconnect_pending      = false;  // 1->0  persona saved: Core 0 reconnects WS when idle

// ---- Agent config trio: mutex-protected, both directions -------------------
// g_sys_instruction / g_voice / g_language are Strings written by Core 1 (the
// portal handlers) and read by Core 0 when it builds session.update. Unlike the
// flags above these are NOT lock-free: a String assignment frees and
// reallocates the buffer, so an unsynchronised read on the other core is a
// use-after-free. They also have to move as a group — a torn read could pair
// persona A with voice B in the same session.
//
// Created at the top of setup(), before anything reads it and long before the
// protocol task is spawned. Hold times are microseconds, and Core 0 only takes
// it around a reconnect — never on the audio hot path.
SemaphoreHandle_t g_agent_cfg_mux = nullptr;

// Copy the trio out under the lock. Callers then work off their own locals, so
// a String buffer owned by the other core is never read directly. Prefer this
// over lock/unlock around a long block: don't hold the mutex across JSON
// building or a network send.
void agent_config_snapshot(String& prompt, String& voice, String& language) {
  if (g_agent_cfg_mux) xSemaphoreTake(g_agent_cfg_mux, portMAX_DELAY);
  prompt   = g_sys_instruction;
  voice    = g_voice;
  language = g_language;
  if (g_agent_cfg_mux) xSemaphoreGive(g_agent_cfg_mux);
}

// For the writers, which have to assign several of the trio together. The null
// checks cover the single-threaded window at the very start of setup().
void agent_config_lock() {
  if (g_agent_cfg_mux) xSemaphoreTake(g_agent_cfg_mux, portMAX_DELAY);
}
void agent_config_unlock() {
  if (g_agent_cfg_mux) xSemaphoreGive(g_agent_cfg_mux);
}

// Token usage counters (Core 0 writes, Core 1 webserver reads)
struct TokenUsage {
    uint32_t total;
    uint32_t input;
    uint32_t input_cached;
    uint32_t input_text;
    uint32_t input_audio;
    uint32_t output;
    uint32_t output_text;
    uint32_t output_audio;
};
volatile TokenUsage g_tokens = {0};

// Tool definition — one entry per OpenAI function tool registered with the session.
// Add a new entry to TOOLS[] in tools.ino to register a new tool; no other files need changing.
struct Tool {
    const char*  name;            // matched against payload for dispatch
    const char*  description;     // plain text, JSON-escaped when building session.update
    const char*  parameters_json; // raw JSON object string for the "parameters" field
    void       (*handler)(const String& payload);
};

// Tool call state (protocol task only — Core 0)
static bool   g_awaiting_tool_response = false;
static bool   g_tool_result_ready      = false;
static String g_pending_call_id        = "";
static String g_tool_result_output     = "ok";  // function_call_output payload sent back to the model

// =====================================================================
// SETUP
// =====================================================================
void setup() {
  Serial.begin(115200);
  delay(500);

  // Before load_agent_config() — it assigns the mutex-protected config trio.
  g_agent_cfg_mux = xSemaphoreCreateMutex();

  load_agent_config();
  pinMode(BUTTON_PIN, INPUT_PULLUP);

  statusPixel.begin();
  statusPixel.setBrightness(64);
  set_status_led_rgb(0, 0, 0);

  // Init TFT FIRST — SPI DMA buffers need contiguous internal RAM
#if USE_DISPLAY
  if (!LittleFS.begin(false)) {
    CPRINTLN("LittleFS mount failed! Trying format...");
    if (!LittleFS.begin(true)) {
      CPRINTLN("LittleFS format failed! Emoji frames will not load.");
    } else {
      CPRINTLN("LittleFS formatted and mounted (empty — upload data).");
      g_fs_ok = true;
    }
  } else {
    CPRINTLN("LittleFS mounted.");
    g_fs_ok = true;
  }

  if (g_fs_ok) {
    emoji_migrate_legacy_layout();   // one-shot rename of legacy root-level *.bin into /default/
    emoji_sweep_custom_stage();      // belt-and-suspenders: clean any half-written uploads from prior boot
    emoji_rescan_frame_counts();     // populate g_frame_counts[] for every emotion
  }

  // Allocate frame buffers in PSRAM (8 x 45KB = 360KB)
  for (int i = 0; i < EMOJI_NUM_FRAMES; i++) {
    g_frame_bufs[i] = (uint8_t*)ps_malloc(EMOJI_FRAME_BYTES);
    if (!g_frame_bufs[i]) {
      CPRINTF("FATAL: frame buf %d alloc failed!\n", i);
      break;
    }
  }

  emoji_init_display();
#endif

  // Allocate large buffers in PSRAM (after TFT init — SPI DMA needs internal RAM first)
  in_ring_buf   = new PSRAMRingBuffer(24000 * 2 * 2);  // 2s @ 24kHz 16-bit
  out_ring_buf  = new PSRAMRingBuffer(24000 * 2 * 30);  // 30s @ 24kHz 16-bit
  s_decode_buf  = (uint8_t*)ps_malloc(AUDIO_DECODE_SIZE);

  if (!in_ring_buf->isValid() || !out_ring_buf->isValid() || !s_decode_buf) {
    CPRINTLN("FATAL: PSRAM allocation failed! Check board PSRAM settings.");
    set_status_led_rgb(255, 0, 0);
    while (true) { delay(1000); }
  }

  // Mute both audio output chips BEFORE the I2S clocks come up so the
  // unselected chip doesn't audibly start. apply_audio_output() un-mutes
  // the selected one after the first silence flush.
  setup_audio_output_pins();

  // Speaker I2S first so the amp sees a stable clock + silence during the
  // WiFi-pulse phase (otherwise unclocked pins pick up SPI/EMI as crackling).
  setup_i2s_speaker();
  writeSilence(true);
  apply_audio_output();

  init_wifi_and_time();
  setup_i2s_mic();

#if USE_DISPLAY
  display_boot_status("Perking up the ears");
  display_boot_status("Getting smart...");
  if (!ap_mode) g_show_info_screen = true;
#endif

  // Create Protocol Task on Core 0
  xTaskCreatePinnedToCore(
      protocol_task,
      "ProtocolTask",
      16384,
      NULL,
      1,
      NULL,
      0
  );
}

// =====================================================================
// HARDWARE LOOP (CORE 1) - Polled quickly
// =====================================================================
void loop() {
  if (ap_mode) {
    dnsServer.processNextRequest();
    if ((millis() / 500) % 2 == 0) set_status_led_rgb(255, 255, 0);
    else set_status_led_rgb(0, 0, 0);
    server.handleClient();
    return;
  }

  server.handleClient();

  // Persist volume tool-call writes from Core 0 here on Core 1 to keep all NVS access on one core.
  if (g_volume_persist_pending) {
    g_volume_persist_pending = false;
    preferences.begin("agentConfig", false);
    preferences.putInt("volume", g_volume);
    preferences.end();
  }

  // Apply an audio-output tool-call request only between turns — flipping the
  // mute pins mid-conversation pops (same rule as the portal's 409 gate).
  if (g_audio_output_request != 0xFF && !assistant_in_turn()) {
    uint8_t req = g_audio_output_request;
    g_audio_output_request = 0xFF;
    if (!set_audio_output(req)) CPRINTLN("AUDIO OUT: NVS write failed, not switched");
  }

  updateButtonState();   // 1. PTT debounce & state transitions
  captureMicrophone();   // 2. I2S mic read → in_ring_buf (always drains DMA)

#if USE_DISPLAY
  // Info screen: shown at boot and on show_network_info tool call; dismissed on PTT press or after 5 s
  {
    static bool          info_drawn       = false;
    static bool          was_showing_info = false;
    static unsigned long info_drawn_ms    = 0;
    if (g_show_info_screen) {
      if (!info_drawn) {
        display_info_screen();
        info_drawn    = true;
        info_drawn_ms = millis();
      } else if (millis() - info_drawn_ms >= 5000) {
        g_show_info_screen = false;
      }
      was_showing_info = true;
    } else {
      if (was_showing_info) {
        g_loaded_emotion = 0xFF;   // force full emoji reload now that screen is ours again
        display_boot_log_unlock();   // QR screen dismissed — flag no longer reflects display ownership
        was_showing_info = false;
      }
      info_drawn = false;
      updateDisplay();   // 3. Emotion change → display (defined in display.ino)
    }
  }
#else
  updateDisplay();
#endif

  // 4. Speaker playback & jitter management
  if (g_state == STATE_THINKING || g_state == STATE_SPEAKING || g_state == STATE_READY_FOR_INPUT) {
      manageSpeaker();
  } else {
      vTaskDelay(pdMS_TO_TICKS(1));
  }
}