/**  main.cpp for project: email4secVideoOnButtonPush -- active lo button on GPIO43, and active Hi LED on GPIO6
 * 			coded fro OP5640 camera
 * ============================================================================
 *  XIAO ESP32S3 Sense — Button-Triggered 4-Second Video, Emailed via Gmail
 *  (No SD card. Video is assembled in PSRAM, captured on a button press,
 *   with an LED lit only while recording.)
 * ============================================================================
 *
 *  Behavior
 *  --------
 *  setup() runs the slow one-time initialization so the camera is already
 *  live and the network is already joined:
 *    - Allocates a reusable video buffer in PSRAM
 *    - Initializes the OV5640 (JPEG, 800x600, double-buffered PSRAM)
 *    - Uploads autofocus firmware and enables continuous AF
 *    - Discards warm-up frames so auto-exposure/white-balance converge
 *    - Connects to WiFi (kept up for the life of the program)
 *
 *  loop() then repeats, once per button press:
 *    1. Waits for the button on GPIO43 to be pressed (pin pulled LOW)
 *    2. Lights the LED on GPIO6 and IMMEDIATELY records EXACTLY 4 seconds
 *       into the PSRAM buffer as a complete MJPEG/AVI file
 *    3. Turns the LED off (recording is over; processing/sending is not lit)
 *    4. Emails the AVI as an in-memory attachment via Gmail SMTP (TLS, 465),
 *       retrying a few times since the clip exists only in RAM
 *    5. Waits for the button to be released, then arms for the next press
 *
 *  Why this split matters
 *  ----------------------
 *  Camera init + autofocus + warm-up take 1-4 s. Doing them on each press
 *  would start the video seconds LATE. By finishing them in setup() and
 *  leaving the sensor running, the first frame grabbed after a press is the
 *  sensor's most-recent frame — i.e. essentially "now" — so capture begins
 *  the instant the button is pressed. The camera therefore stays initialized
 *  during the email send; camera (PSRAM buffers) and TLS (internal RAM)
 *  don't contend, the same way Espressif's CameraWebServer runs both at once.
 *
 *  Memory budget (8 MB PSRAM)
 *  --------------------------
 *    - Video buffer:   4 MB, allocated ONCE and reused every press (a typical
 *                      4 s SVGA clip is ~2 MB, so ~2x headroom; overflow ends
 *                      recording early but still yields a valid, shorter AVI).
 *    - Camera buffers: ~1 MB (two SVGA JPEG frame buffers), kept alive.
 *
 * ============================================================================
 */

#include <Arduino.h>
#include "esp_camera.h"        // Espressif camera driver (bundled in core)
#include "ESP32_OV5640_AF.h"   // OV5640 autofocus firmware + control
#include <WiFi.h>              // ESP32 WiFi (station mode)
#include <ESP_Mail_Client.h>   // SMTP client with TLS + in-memory attachments

/* ===========================================================================
 *  SECTION 0 — Credentials & email configuration
 *  SECURITY NOTE: this block contains real secrets. Keep this file out of
 *  public repositories (e.g. add it to .gitignore, or move these defines
 *  into an untracked secrets.h).
 * ========================================================================= */
#define WIFI_SSID        "xxxxx"
#define WIFI_PASSWORD    "xxxxx"

#define SMTP_HOST        "smtp.gmail.com"
#define SMTP_PORT        465                       // implicit-TLS submission port
#define AUTHOR_EMAIL     "xxxxx@gmail.com"  // the account that SENDS
#define AUTHOR_PASSWORD  "xxxxx"        // Gmail APP password (spaces removed — Google only displays them in groups)
#define RECIPIENT_EMAIL  "xxxxx@gmail.com"

/* ---------------------------------------------------------------------------
 * Camera pin map — CAMERA_MODEL_XIAO_ESP32S3 (fixed by the PCB; do not edit)
 * ------------------------------------------------------------------------- */
#define PWDN_GPIO_NUM   -1
#define RESET_GPIO_NUM  -1
#define XCLK_GPIO_NUM   10
#define SIOD_GPIO_NUM   40
#define SIOC_GPIO_NUM   39
#define Y9_GPIO_NUM     48
#define Y8_GPIO_NUM     11
#define Y7_GPIO_NUM     12
#define Y6_GPIO_NUM     14
#define Y5_GPIO_NUM     16
#define Y4_GPIO_NUM     18
#define Y3_GPIO_NUM     17
#define Y2_GPIO_NUM     15
#define VSYNC_GPIO_NUM  38
#define HREF_GPIO_NUM   47
#define PCLK_GPIO_NUM   13

/* ---------------------------------------------------------------------------
 * User I/O pins (free pads on the XIAO header; not used by camera or anything
 * else in this project). GPIO43 = "D6/TX" header pad, GPIO6 = "D5" on silkscreen.
 * ------------------------------------------------------------------------- */
constexpr int BUTTON_PIN = 43;  // push button: idle HIGH, pressed pulls LOW
constexpr int LED_PIN    = 6;   // recording indicator: HIGH = on (active-high)

/* ---------------------------------------------------------------------------
 * Tuning constants
 * ------------------------------------------------------------------------- */
constexpr uint32_t SERIAL_BAUD       = 115200;
constexpr uint32_t RECORD_MS         = 4000;      // the "exactly 4 seconds"
constexpr int      WARMUP_FRAMES     = 5;
constexpr uint32_t FOCUS_TIMEOUT_MS  = 3000;
constexpr uint32_t WIFI_TIMEOUT_MS   = 20000;     // give up on WiFi after this
constexpr uint32_t DEBOUNCE_MS       = 40;        // button settle time
constexpr int      EMAIL_MAX_TRIES   = 3;         // no SD fallback -> retry sends
constexpr int      VIDEO_W           = 800;
constexpr int      VIDEO_H           = 600;
constexpr char     ATTACHMENT_NAME[] = "esp32_video.avi";   // label in the email

/* PSRAM video buffer size. 4 MB is ~2x a typical 4 s SVGA clip; lower it if
 * you need PSRAM elsewhere, raise it if you record longer/higher quality.  */
constexpr size_t VIDEO_BUFFER_BYTES = 4u * 1024u * 1024u;

constexpr int MAX_FRAMES = 240;   // 4 s at a generous 60 fps; index ~2 KB RAM

/* ===========================================================================
 *  SECTION 1 — MemBuffer: a minimal random-access sink in PSRAM
 *  Stands in for an SD "File". cursor = current write position;
 *  length = high-water mark = the finished file's size.
 * ========================================================================= */
struct MemBuffer {
    uint8_t *data     = nullptr;
    size_t   capacity = 0;
    size_t   length   = 0;   // bytes written so far (the "file size")
    size_t   cursor   = 0;   // where the next byte goes (the "seek position")
};

static MemBuffer videoBuf;   // allocated once, reused for every recording

static inline size_t bufPosition(const MemBuffer &b) { return b.cursor; }
static inline size_t bufSize(const MemBuffer &b)     { return b.length; }

/* Returns false if the write would overflow capacity (caller decides what
 * to do — header writes can't overflow; frame writes stop recording).     */
static bool bufWrite(MemBuffer &b, const void *src, size_t n) {
    if (b.cursor + n > b.capacity) {
        return false;
    }
    memcpy(b.data + b.cursor, src, n);
    b.cursor += n;
    if (b.cursor > b.length) {
        b.length = b.cursor;   // extend the file only when writing past its end
    }
    return true;
}

static inline void bufSeek(MemBuffer &b, size_t pos) { b.cursor = pos; }

/* Rewind the buffer to empty so it can hold a fresh recording. The 4 MB
 * allocation itself is kept; only the bookkeeping resets.                 */
static inline void bufReset(MemBuffer &b) {
    b.length = 0;
    b.cursor = 0;
}

/* ===========================================================================
 *  SECTION 2 — Low-level RIFF helpers
 *  Integers are written byte-by-byte to make little-endianness explicit:
 *  this is a file format on the wire, not a RAM struct we can memcpy.
 * ========================================================================= */

static void writeU32(MemBuffer &b, uint32_t v) {
    uint8_t x[4] = { static_cast<uint8_t>(v),
                     static_cast<uint8_t>(v >> 8),
                     static_cast<uint8_t>(v >> 16),
                     static_cast<uint8_t>(v >> 24) };
    bufWrite(b, x, 4);
}

static void writeU16(MemBuffer &b, uint16_t v) {
    uint8_t x[2] = { static_cast<uint8_t>(v),
                     static_cast<uint8_t>(v >> 8) };
    bufWrite(b, x, 2);
}

static void writeTag(MemBuffer &b, const char tag[5]) {
    bufWrite(b, tag, 4);
}

/* Jump back to an earlier placeholder, overwrite it, return to the end.   */
static void patchU32(MemBuffer &b, size_t pos, uint32_t v) {
    size_t end = b.cursor;
    bufSeek(b, pos);
    writeU32(b, v);
    bufSeek(b, end);
}

/* ---------------------------------------------------------------------------
 * Recording state (reset before each new recording)
 * ------------------------------------------------------------------------- */
struct FrameIndexEntry {
    uint32_t offset;
    uint32_t size;
};

static FrameIndexEntry frameIndex[MAX_FRAMES];
static int             frameCount   = 0;
static uint32_t        maxFrameSize = 0;

struct PatchOffsets {
    size_t riffSize;
    size_t usPerFrame;
    size_t totalFrames;
    size_t suggestedBuf;
    size_t scale;
    size_t length;
    size_t moviSize;
    size_t moviDataStart;
};
static PatchOffsets patch;

OV5640      ov5640;   // Autofocus controller
SMTPSession smtp;     // One SMTP session object, reused by the library

/* ===========================================================================
 *  SECTION 3 — AVI structure writers (byte layout unchanged & Drive-verified)
 * ========================================================================= */

static void writeAviHeader(MemBuffer &b) {
    writeTag(b, "RIFF");
    patch.riffSize = bufPosition(b);
    writeU32(b, 0);                    // [PATCH] file size - 8
    writeTag(b, "AVI ");

    writeTag(b, "LIST");
    writeU32(b, 4 + (8 + 56) + (12 + (8 + 56) + (8 + 40)));   // = 192, fixed
    writeTag(b, "hdrl");

    writeTag(b, "avih");
    writeU32(b, 56);
    patch.usPerFrame = bufPosition(b);
    writeU32(b, 0);                    // [PATCH] dwMicroSecPerFrame
    writeU32(b, 0);                    // dwMaxBytesPerSec
    writeU32(b, 0);                    // dwPaddingGranularity
    writeU32(b, 0x10);                 // dwFlags: AVIF_HASINDEX
    patch.totalFrames = bufPosition(b);
    writeU32(b, 0);                    // [PATCH] dwTotalFrames
    writeU32(b, 0);                    // dwInitialFrames
    writeU32(b, 1);                    // dwStreams
    patch.suggestedBuf = bufPosition(b);
    writeU32(b, 0);                    // [PATCH] dwSuggestedBufferSize
    writeU32(b, VIDEO_W);
    writeU32(b, VIDEO_H);
    writeU32(b, 0); writeU32(b, 0);    // dwReserved[4]
    writeU32(b, 0); writeU32(b, 0);

    writeTag(b, "LIST");
    writeU32(b, 4 + (8 + 56) + (8 + 40));                     // = 116, fixed
    writeTag(b, "strl");

    writeTag(b, "strh");
    writeU32(b, 56);
    writeTag(b, "vids");
    writeTag(b, "MJPG");
    writeU32(b, 0);                    // dwFlags
    writeU16(b, 0);                    // wPriority
    writeU16(b, 0);                    // wLanguage
    writeU32(b, 0);                    // dwInitialFrames
    patch.scale = bufPosition(b);
    writeU32(b, 0);                    // [PATCH] dwScale (us per frame)
    writeU32(b, 1000000);              // dwRate -> fps = 1e6 / dwScale
    writeU32(b, 0);                    // dwStart
    patch.length = bufPosition(b);
    writeU32(b, 0);                    // [PATCH] dwLength (frames)
    writeU32(b, 0);                    // dwSuggestedBufferSize
    writeU32(b, 0xFFFFFFFF);           // dwQuality: driver default
    writeU32(b, 0);                    // dwSampleSize: variable
    writeU16(b, 0); writeU16(b, 0);    // rcFrame: left, top
    writeU16(b, VIDEO_W);
    writeU16(b, VIDEO_H);

    writeTag(b, "strf");
    writeU32(b, 40);
    writeU32(b, 40);                   // biSize
    writeU32(b, VIDEO_W);
    writeU32(b, VIDEO_H);
    writeU16(b, 1);                    // biPlanes
    writeU16(b, 24);                   // biBitCount
    writeTag(b, "MJPG");               // biCompression
    writeU32(b, VIDEO_W * VIDEO_H * 3);
    writeU32(b, 0); writeU32(b, 0);
    writeU32(b, 0); writeU32(b, 0);

    writeTag(b, "LIST");
    patch.moviSize = bufPosition(b);
    writeU32(b, 0);                    // [PATCH] movi list size
    writeTag(b, "movi");
    patch.moviDataStart = bufPosition(b);
}

/* Append one JPEG frame as a "00dc" chunk; log its offset/size for idx1.
 * Returns false if the index is full OR the PSRAM buffer is out of room —
 * either way recording ends cleanly and we finalize what we have.         */
static bool writeFrameChunk(MemBuffer &b, const uint8_t *jpeg, uint32_t len) {
    if (frameCount >= MAX_FRAMES) {
        return false;
    }
    // Space needed: 8 (tag + size) + payload + up to 1 pad byte.
    size_t need = 8 + len + (len & 1);
    if (b.cursor + need > b.capacity) {
        return false;                  // buffer full: stop, keep it valid
    }

    frameIndex[frameCount].offset = (b.cursor - patch.moviDataStart) + 4;
    frameIndex[frameCount].size   = len;

    writeTag(b, "00dc");
    writeU32(b, len);
    bufWrite(b, jpeg, len);
    if (len & 1) {
        uint8_t zero = 0;
        bufWrite(b, &zero, 1);         // RIFF even-byte padding rule
    }

    if (len > maxFrameSize) {
        maxFrameSize = len;
    }
    frameCount++;
    return true;
}

static void finalizeAvi(MemBuffer &b, uint64_t elapsedUs) {
    uint32_t moviSize = bufPosition(b) - patch.moviDataStart + 4;

    writeTag(b, "idx1");
    writeU32(b, frameCount * 16);
    for (int i = 0; i < frameCount; i++) {
        writeTag(b, "00dc");
        writeU32(b, 0x10);                  // AVIIF_KEYFRAME
        writeU32(b, frameIndex[i].offset);
        writeU32(b, frameIndex[i].size);
    }

    uint32_t usPerFrame =
        (frameCount > 0) ? static_cast<uint32_t>(elapsedUs / frameCount) : 0;

    patchU32(b, patch.riffSize,     bufSize(b) - 8);
    patchU32(b, patch.usPerFrame,   usPerFrame);
    patchU32(b, patch.totalFrames,  frameCount);
    patchU32(b, patch.suggestedBuf, maxFrameSize);
    patchU32(b, patch.scale,        usPerFrame);
    patchU32(b, patch.length,       frameCount);
    patchU32(b, patch.moviSize,     moviSize);
}

/* ===========================================================================
 *  SECTION 4 — Camera / autofocus (unchanged from verified version)
 * ========================================================================= */

static bool initCamera() {
    camera_config_t config = {};

    config.pin_pwdn     = PWDN_GPIO_NUM;
    config.pin_reset    = RESET_GPIO_NUM;
    config.pin_xclk     = XCLK_GPIO_NUM;
    config.pin_sccb_sda = SIOD_GPIO_NUM;
    config.pin_sccb_scl = SIOC_GPIO_NUM;
    config.pin_d7       = Y9_GPIO_NUM;
    config.pin_d6       = Y8_GPIO_NUM;
    config.pin_d5       = Y7_GPIO_NUM;
    config.pin_d4       = Y6_GPIO_NUM;
    config.pin_d3       = Y5_GPIO_NUM;
    config.pin_d2       = Y4_GPIO_NUM;
    config.pin_d1       = Y3_GPIO_NUM;
    config.pin_d0       = Y2_GPIO_NUM;
    config.pin_vsync    = VSYNC_GPIO_NUM;
    config.pin_href     = HREF_GPIO_NUM;
    config.pin_pclk     = PCLK_GPIO_NUM;

    config.xclk_freq_hz = 20000000;
    config.ledc_timer   = LEDC_TIMER_0;
    config.ledc_channel = LEDC_CHANNEL_0;

    config.pixel_format = PIXFORMAT_JPEG;
    config.frame_size   = FRAMESIZE_SVGA;
    config.jpeg_quality = 12;

    config.fb_count     = 2;                     // double-buffer: capture
    config.fb_location  = CAMERA_FB_IN_PSRAM;    //   overlaps the next grab
    config.grab_mode    = CAMERA_GRAB_LATEST;    // always hand back "now"

    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        Serial.printf("Camera init failed, esp_err 0x%x\n", err);
        return false;
    }
    return true;
}

static void initAutofocus() {
    sensor_t *sensor = esp_camera_sensor_get();
    if (sensor == nullptr) {
        Serial.println("WARN: sensor handle unavailable; skipping autofocus.");
        return;
    }

    ov5640.start(sensor);

    if (ov5640.focusInit() != 0) {
        Serial.println("WARN: AF firmware load failed; continuing without AF.");
        return;
    }
    if (ov5640.autoFocusMode() != 0) {           // continuous AF: tracks the
        Serial.println("WARN: could not enable AF mode; continuing without AF.");
        return;                                  // scene across captures
    }

    Serial.print("Autofocus running");
    uint32_t start = millis();
    while (millis() - start < FOCUS_TIMEOUT_MS) {
        if (ov5640.getFWStatus() == FW_STATUS_S_FOCUSED) {
            Serial.println(" ... locked.");
            return;
        }
        Serial.print(".");
        delay(100);
    }
    Serial.println(" ... no lock within timeout; continuing.");
}

static void discardWarmupFrames(int count) {
    for (int i = 0; i < count; i++) {
        camera_fb_t *fb = esp_camera_fb_get();
        if (fb != nullptr) {
            esp_camera_fb_return(fb);
        }
        delay(100);
    }
}

static void halt(const char *reason) {
    Serial.printf("FATAL: %s\nFix the issue and press reset.\n", reason);
    while (true) {
        delay(1000);
    }
}

/* ===========================================================================
 *  SECTION 5 — The recording itself (writes into PSRAM; LED lit while live)
 * ========================================================================= */

static bool recordVideo(MemBuffer &b) {
    bufReset(b);          // rewind the reusable buffer
    frameCount   = 0;     // and the per-recording state
    maxFrameSize = 0;

    writeAviHeader(b);

    uint64_t tFirst = 0;
    uint64_t tLast  = 0;

    // LED ON: lit for precisely the 4-second capture window, nothing else.
    digitalWrite(LED_PIN, HIGH);
    Serial.println("Recording...");

    while (true) {
        camera_fb_t *fb = esp_camera_fb_get();
        if (fb == nullptr) {
            Serial.println("WARN: dropped a frame (no buffer).");
            continue;
        }

        uint64_t now = esp_timer_get_time();
        if (tFirst == 0) {
            tFirst = now;
        }
        tLast = now;

        bool ok = writeFrameChunk(b, fb->buf, fb->len);
        esp_camera_fb_return(fb);

        if (!ok) {
            Serial.println("Recording stopped early: PSRAM buffer full or "
                           "frame cap reached. Finalizing what we have.");
            break;
        }

        if (now - tFirst >= static_cast<uint64_t>(RECORD_MS) * 1000ULL) {
            break;
        }
    }

    // LED OFF: recording is done; processing and emailing are not "recording".
    digitalWrite(LED_PIN, LOW);

    if (frameCount == 0) {
        return false;
    }

    /* N frames span N-1 intervals; dividing by N would understate duration
     * by one frame. See the original derivation for the full reasoning.    */
    uint64_t span = tLast - tFirst;
    uint64_t elapsedUs =
        (frameCount > 1) ? (span * frameCount) / (frameCount - 1)
                         : static_cast<uint64_t>(RECORD_MS) * 1000ULL;

    finalizeAvi(b, elapsedUs);

    float fps      = frameCount / (elapsedUs / 1.0e6f);
    float duration = elapsedUs / 1.0e6f;
    Serial.printf("Captured %d frames in %.2f s (%.1f fps), %u bytes in RAM.\n",
                  frameCount, duration, fps,
                  static_cast<unsigned>(bufSize(b)));
    return true;
}

/* ===========================================================================
 *  SECTION 6 — WiFi + Email (attachment comes from RAM, not SD)
 * ========================================================================= */

/* ensureWiFi() — connect if not already connected. Called once in setup()
 * and re-checked before each send so a dropped link self-heals.           */
static bool ensureWiFi() {
    if (WiFi.status() == WL_CONNECTED) {
        return true;
    }

    Serial.printf("Connecting to WiFi \"%s\"", WIFI_SSID);
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

    uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED) {
        if (millis() - start > WIFI_TIMEOUT_MS) {
            Serial.println(" ... timed out.");
            return false;
        }
        Serial.print(".");
        delay(300);
    }
    Serial.printf(" ... connected (IP %s, RSSI %d dBm).\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
    return true;
}

static void smtpCallback(SMTP_Status status) {
    Serial.println(status.info());
    if (status.success()) {
        Serial.printf("Email summary: %d sent, %d failed.\n",
                      status.completedCount(), status.failedCount());
        smtp.sendingResult.clear();
    }
}

/* sendVideoEmail() — attach the in-RAM AVI and send it.
 *   - No SD registration: the attachment is a BLOB (att.blob.data/size),
 *     base64-encoded straight out of PSRAM in chunks.
 *   - NTP time is required for TLS cert validation and the Date header;
 *     once WiFi stays up, the clock holds between presses.                */
static bool sendVideoEmail(const uint8_t *videoData, size_t videoLen) {
    Session_Config config;
    config.server.host_name      = SMTP_HOST;
    config.server.port           = SMTP_PORT;
    config.login.email           = AUTHOR_EMAIL;
    config.login.password        = AUTHOR_PASSWORD;
    config.login.user_domain     = "";

    config.time.ntp_server       = F("pool.ntp.org,time.nist.gov");
    config.time.gmt_offset       = 0;
    config.time.day_light_offset = 0;

    SMTP_Message message;
    message.sender.name  = F("XIAO ESP32S3 Sense");
    message.sender.email = AUTHOR_EMAIL;
    message.subject      = F("4-second video from your ESP32");
    message.addRecipient(F("Joe"), RECIPIENT_EMAIL);

    String body = "Attached: " + String(ATTACHMENT_NAME) + " (" +
                  String(frameCount) + " frames, " +
                  String((unsigned)(videoLen / 1024)) + " KB, MJPEG/AVI). " +
                  "Recorded just now, held entirely in RAM. Plays in VLC or "
                  "any standard player.";
    message.text.content = body.c_str();

    SMTP_Attachment att;
    att.descr.filename          = ATTACHMENT_NAME;
    att.descr.mime              = "video/x-msvideo";   // AVI MIME type
    att.descr.transfer_encoding = Content_Transfer_Encoding::enc_base64;
    att.blob.data               = videoData;           // <-- RAM, not a path
    att.blob.size               = videoLen;
    message.addAttachment(att);

    smtp.debug(1);
    smtp.callback(smtpCallback);

    if (!smtp.connect(&config)) {
        Serial.printf("SMTP connect failed: %s\n", smtp.errorReason().c_str());
        return false;
    }

    Serial.println("Sending email (base64 upload of the clip; allow ~30-90 s)...");
    bool ok = MailClient.sendMail(&smtp, &message);
    if (!ok) {
        Serial.printf("Send failed: %s\n", smtp.errorReason().c_str());
    }

    smtp.closeSession();
    return ok;
}

/* emailWithRetries() — try the send up to EMAIL_MAX_TRIES, reconnecting WiFi
 * if needed. Exists because, with no SD copy, a single failure loses the clip. */
static void emailWithRetries(const uint8_t *videoData, size_t videoLen) {
    bool sent = false;
    for (int attempt = 1; attempt <= EMAIL_MAX_TRIES && !sent; attempt++) {
        Serial.printf("Email attempt %d of %d...\n", attempt, EMAIL_MAX_TRIES);
        if (!ensureWiFi()) {
            Serial.println("WiFi unavailable for this attempt.");
        } else {
            sent = sendVideoEmail(videoData, videoLen);
        }
        if (!sent && attempt < EMAIL_MAX_TRIES) {
            Serial.println("Retrying in 3 s...");
            delay(3000);
        }
    }

    if (sent) {
        Serial.printf("Done! %s sent to %s.\n", ATTACHMENT_NAME, RECIPIENT_EMAIL);
    } else {
        Serial.println("All email attempts failed. The clip lived only in RAM "
                       "and is now gone — press the button to record another.");
    }
}

/* ===========================================================================
 *  SECTION 7 — Button helpers (GPIO43, active-low, debounced)
 * ========================================================================= */

/* Block until a clean press: pin goes LOW and stays LOW past the debounce. */
static void waitForButtonPress() {
    while (true) {
        if (digitalRead(BUTTON_PIN) == LOW) {
            delay(DEBOUNCE_MS);
            if (digitalRead(BUTTON_PIN) == LOW) {
                return;            // confirmed, settled press
            }
        }
        delay(5);                  // light poll; keeps the loop responsive
    }
}

/* Block until the button is released, so one press = exactly one capture
 * (a held button can't immediately re-trigger the next cycle).            */
static void waitForButtonRelease() {
    while (digitalRead(BUTTON_PIN) == LOW) {
        delay(5);
    }
    delay(DEBOUNCE_MS);            // let the release settle too
}

/* ===========================================================================
 *  SECTION 8 — Setup (slow, once) and Loop (fast, per button press)
 * ========================================================================= */

void setup() {
    Serial.begin(SERIAL_BAUD);
    delay(2000);   // give the USB-CDC serial port time to enumerate on the PC
    Serial.println("\n=== XIAO ESP32S3 Sense: button-triggered video + email ===");

    // ---- User I/O ----
    pinMode(BUTTON_PIN, INPUT_PULLUP);   // idle HIGH; press pulls it LOW
    pinMode(LED_PIN, OUTPUT);
    digitalWrite(LED_PIN, LOW);          // LED starts off

    // ---- PSRAM video buffer: claim once, reuse for every recording ----
    if (!psramFound()) {
        halt("PSRAM not found — check 'qio_opi' memory type in platformio.ini");
    }
    videoBuf.data = static_cast<uint8_t *>(ps_malloc(VIDEO_BUFFER_BYTES));
    if (videoBuf.data == nullptr) {
        halt("could not allocate the PSRAM video buffer (lower VIDEO_BUFFER_BYTES)");
    }
    videoBuf.capacity = VIDEO_BUFFER_BYTES;
    bufReset(videoBuf);
    Serial.printf("Video buffer ready: %u KB in PSRAM.\n",
                  static_cast<unsigned>(VIDEO_BUFFER_BYTES / 1024));

    // ---- Camera: initialized ONCE and left running, so a press records
    //      instantly instead of waiting on init/AF/warm-up. ----
    if (!initCamera()) {
        halt("camera initialization failed (is the camera ribbon seated?)");
    }
    Serial.println("Camera ready.");

    initAutofocus();
    discardWarmupFrames(WARMUP_FRAMES);   // converge AE/AWB once, up front

    // ---- WiFi: connect once and keep it up, so each press skips the
    //      connection handshake and only pays for the upload itself. ----
    if (!ensureWiFi()) {
        halt("WiFi failed at startup — check credentials/signal, then reset");
    }

    Serial.println("\nReady. Press the button on GPIO43 to record 4 seconds.");
}

void loop() {
    // 1. Wait for the trigger.
    waitForButtonPress();
    Serial.println("\nButton pressed — recording now.");

    // 2. Capture immediately (LED is lit inside recordVideo for the 4 s).
    bool recorded = recordVideo(videoBuf);

    // 3. Email it (LED already off). The clip is only in RAM, hence retries.
    if (recorded) {
        emailWithRetries(videoBuf.data, videoBuf.length);
    } else {
        Serial.println("Recording produced no frames — nothing to send.");
    }

    // 4. Don't let a still-held button fire a second capture; then re-arm.
    waitForButtonRelease();
    Serial.println("Ready. Press the button again for another clip.");
}
