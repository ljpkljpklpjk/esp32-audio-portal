#include <Arduino.h>
#include <DNSServer.h>
#include <FS.h>
#include <LittleFS.h>
#include <WebServer.h>
#include <WiFi.h>
#include <driver/i2s.h>

// ---------- Hardware config (MAX98357A) ----------
// Adjust pins to your board wiring.
constexpr int I2S_BCLK_PIN = 15;
constexpr int I2S_LRC_PIN = 16;
constexpr int I2S_DOUT_PIN = 17;

constexpr i2s_port_t AUDIO_I2S_PORT = I2S_NUM_0;

// ---------- WiFi captive portal config ----------
constexpr char AP_SSID[] = "ESP32-Audio-Portal";
constexpr char AP_PASSWORD[] = "12345678";
constexpr byte DNS_PORT = 53;
const IPAddress AP_IP(192, 168, 4, 1);
const IPAddress AP_GW(192, 168, 4, 1);
const IPAddress AP_MASK(255, 255, 255, 0);

DNSServer dnsServer;
WebServer server(80);

// ---------- RTOS command queue ----------
enum class AudioCmdType : uint8_t {
  PLAY_FILE,
  STOP
};

struct AudioCommand {
  AudioCmdType type;
  char path[64];
};

QueueHandle_t audioCmdQueue = nullptr;

// ---------- Simple WAV parser ----------
struct WavInfo {
  uint32_t sampleRate;
  uint16_t channels;
  uint16_t bitsPerSample;
  uint32_t dataOffset;
  uint32_t dataSize;
};

static bool hasWavExt(const String &name) {
  String lower = name;
  lower.toLowerCase();
  return lower.endsWith(".wav");
}

static void logLittleFSFiles() {
  File root = LittleFS.open("/");
  if (!root || !root.isDirectory()) {
    Serial.println("LittleFS root open failed or not a directory");
    return;
  }

  Serial.println("LittleFS file list:");
  File entry = root.openNextFile();
  int count = 0;
  while (entry) {
    Serial.printf(" - %s (%u bytes)\n", entry.name(), (unsigned int)entry.size());
    count++;
    entry = root.openNextFile();
  }
  Serial.printf("LittleFS total files: %d\n", count);
}

static bool parseWav(File &f, WavInfo &info) {
  if (!f || f.size() < 44) {
    return false;
  }

  char riff[4];
  f.readBytes(riff, 4);
  if (strncmp(riff, "RIFF", 4) != 0) {
    return false;
  }

  f.seek(8);
  char wave[4];
  f.readBytes(wave, 4);
  if (strncmp(wave, "WAVE", 4) != 0) {
    return false;
  }

  bool fmtFound = false;
  bool dataFound = false;

  while (f.available()) {
    char chunkId[4];
    if (f.readBytes(chunkId, 4) != 4) {
      break;
    }

    uint32_t chunkSize = 0;
    if (f.read((uint8_t *)&chunkSize, 4) != 4) {
      break;
    }

    if (strncmp(chunkId, "fmt ", 4) == 0) {
      uint16_t audioFormat = 0;
      f.read((uint8_t *)&audioFormat, 2);
      f.read((uint8_t *)&info.channels, 2);
      f.read((uint8_t *)&info.sampleRate, 4);
      f.seek(f.position() + 6);  // byteRate + blockAlign
      f.read((uint8_t *)&info.bitsPerSample, 2);

      if (chunkSize > 16) {
        f.seek(f.position() + (chunkSize - 16));
      }

      if (audioFormat != 1) {  // PCM only
        return false;
      }
      fmtFound = true;
    } else if (strncmp(chunkId, "data", 4) == 0) {
      info.dataOffset = f.position();
      info.dataSize = chunkSize;
      dataFound = true;
      break;
    } else {
      f.seek(f.position() + chunkSize);
    }
  }

  return fmtFound && dataFound;
}

static bool initI2S(uint32_t sampleRate, uint16_t channels, uint16_t bitsPerSample) {
  static bool installed = false;

  if (!installed) {
    i2s_config_t i2sConfig = {};
    i2sConfig.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX);
    i2sConfig.sample_rate = sampleRate;
    i2sConfig.bits_per_sample = (bitsPerSample == 8) ? I2S_BITS_PER_SAMPLE_16BIT
                                                      : (i2s_bits_per_sample_t)bitsPerSample;
    i2sConfig.channel_format = (channels == 1) ? I2S_CHANNEL_FMT_ONLY_LEFT : I2S_CHANNEL_FMT_RIGHT_LEFT;
    i2sConfig.communication_format = I2S_COMM_FORMAT_STAND_I2S;
    i2sConfig.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
    i2sConfig.dma_buf_count = 8;
    i2sConfig.dma_buf_len = 512;
    i2sConfig.use_apll = false;
    i2sConfig.tx_desc_auto_clear = true;
    i2sConfig.fixed_mclk = 0;

    i2s_pin_config_t pinConfig = {};
    pinConfig.bck_io_num = I2S_BCLK_PIN;
    pinConfig.ws_io_num = I2S_LRC_PIN;
    pinConfig.data_out_num = I2S_DOUT_PIN;
    pinConfig.data_in_num = I2S_PIN_NO_CHANGE;

    if (i2s_driver_install(AUDIO_I2S_PORT, &i2sConfig, 0, nullptr) != ESP_OK) {
      return false;
    }
    if (i2s_set_pin(AUDIO_I2S_PORT, &pinConfig) != ESP_OK) {
      return false;
    }
    installed = true;
  }

  const i2s_bits_per_sample_t outBits = (bitsPerSample == 8) ? I2S_BITS_PER_SAMPLE_16BIT
                                                              : (i2s_bits_per_sample_t)bitsPerSample;
  if (i2s_set_clk(AUDIO_I2S_PORT, sampleRate, outBits, (i2s_channel_t)channels) != ESP_OK) {
    return false;
  }
  i2s_zero_dma_buffer(AUDIO_I2S_PORT);
  return true;
}

static void sendJsonFileList() {
  String json = "[";
  File root = LittleFS.open("/");
  if (root && root.isDirectory()) {
    File entry = root.openNextFile();
    bool first = true;
    while (entry) {
      String name = entry.name();
      if (!entry.isDirectory() && hasWavExt(name)) {
        if (!first) {
          json += ",";
        }
        json += "\"" + name + "\"";
        first = false;
      }
      entry = root.openNextFile();
    }
  }
  json += "]";
  server.send(200, "application/json", json);
}

static const char INDEX_HTML[] PROGMEM = R"HTML(
<!doctype html>
<html lang="en">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>ESP32 Audio Portal</title>
  <style>
    body{font-family:Segoe UI,Arial,sans-serif;background:#f4f7fb;color:#123;padding:24px;margin:0}
    .card{max-width:560px;margin:auto;background:#fff;border-radius:12px;padding:18px 18px 22px;box-shadow:0 8px 30px rgba(0,0,0,.07)}
    h1{margin:0 0 8px;font-size:24px}
    p{margin:0 0 14px;color:#456}
    button,select{font-size:16px;padding:10px 12px;border-radius:8px;border:1px solid #ccd6e0}
    button{cursor:pointer;background:#0f6fff;color:#fff;border:none}
    button:active{transform:scale(.99)}
    .row{display:flex;gap:10px;flex-wrap:wrap}
    #status{margin-top:12px;font-size:14px;color:#2d4d80}
  </style>
</head>
<body>
  <div class="card">
    <h1>Local Audio Controller</h1>
    <p>Choose a WAV file stored in LittleFS.</p>
    <div class="row">
      <select id="files" style="flex:1"></select>
      <button onclick="play()">Play</button>
      <button onclick="stop()">Stop</button>
    </div>
    <p id="status">Loading file list...</p>
  </div>
<script>
async function loadFiles(){
  const el = document.getElementById('files');
  const status = document.getElementById('status');
  const files = await fetch('/api/list').then(r=>r.json());
  el.innerHTML = '';
  if(!files.length){
    status.textContent='No .wav found in LittleFS';
    return;
  }
  files.forEach(f=>{
    const o=document.createElement('option'); o.value=f; o.textContent=f; el.appendChild(o);
  });
  status.textContent='Ready';
}
async function play(){
  const f=document.getElementById('files').value;
  const r=await fetch('/api/play?file='+encodeURIComponent(f));
  document.getElementById('status').textContent = await r.text();
}
async function stop(){
  const r=await fetch('/api/stop');
  document.getElementById('status').textContent = await r.text();
}
loadFiles();
</script>
</body>
</html>
)HTML";

static void queuePlayFile(const String &file) {
  AudioCommand cmd = {};
  cmd.type = AudioCmdType::PLAY_FILE;
  snprintf(cmd.path, sizeof(cmd.path), "%s", file.c_str());
  xQueueSend(audioCmdQueue, &cmd, 0);
}

static void queueStop() {
  AudioCommand cmd = {};
  cmd.type = AudioCmdType::STOP;
  xQueueSend(audioCmdQueue, &cmd, 0);
}

static void setupWebRoutes() {
  server.on("/", HTTP_GET, []() { server.send(200, "text/html; charset=utf-8", INDEX_HTML); });
  server.on("/api/list", HTTP_GET, sendJsonFileList);
  server.on("/api/play", HTTP_GET, []() {
    const String file = server.arg("file");
    if (file.isEmpty() || !hasWavExt(file)) {
      server.send(400, "text/plain; charset=utf-8", "Invalid file name");
      return;
    }
    String path = file;
    if (!path.startsWith("/")) {
      path = "/" + path;
    }
    if (!LittleFS.exists(path)) {
      server.send(404, "text/plain; charset=utf-8", "File not found");
      return;
    }
    queuePlayFile(path);
    server.send(200, "text/plain; charset=utf-8", "Queued: " + path);
  });
  server.on("/api/stop", HTTP_GET, []() {
    queueStop();
    server.send(200, "text/plain; charset=utf-8", "Stopped");
  });
  server.on("/api/debugfs", HTTP_GET, []() {
    String out;
    File root = LittleFS.open("/");
    if (!root || !root.isDirectory()) {
      server.send(500, "text/plain; charset=utf-8", "LittleFS root open failed");
      return;
    }
    File entry = root.openNextFile();
    while (entry) {
      out += entry.name();
      out += " (";
      out += String((unsigned int)entry.size());
      out += " bytes)\n";
      entry = root.openNextFile();
    }
    if (out.isEmpty()) {
      out = "No files found";
    }
    server.send(200, "text/plain; charset=utf-8", out);
  });

  // Captive portal helper endpoints for Android/iOS/Windows.
  server.on("/generate_204", HTTP_GET, []() { server.sendHeader("Location", "http://" + AP_IP.toString() + "/", true); server.send(302, "text/plain", ""); });
  server.on("/hotspot-detect.html", HTTP_GET, []() { server.sendHeader("Location", "http://" + AP_IP.toString() + "/", true); server.send(302, "text/plain", ""); });
  server.on("/ncsi.txt", HTTP_GET, []() { server.sendHeader("Location", "http://" + AP_IP.toString() + "/", true); server.send(302, "text/plain", ""); });
  server.onNotFound([]() {
    server.sendHeader("Location", "http://" + AP_IP.toString() + "/", true);
    server.send(302, "text/plain", "");
  });
  server.begin();
}

static void networkTask(void *param) {
  (void)param;
  for (;;) {
    dnsServer.processNextRequest();
    server.handleClient();
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

static void audioTask(void *param) {
  (void)param;
  AudioCommand cmd = {};

  for (;;) {
    if (xQueueReceive(audioCmdQueue, &cmd, portMAX_DELAY) != pdPASS) {
      continue;
    }

    if (cmd.type == AudioCmdType::STOP) {
      i2s_zero_dma_buffer(AUDIO_I2S_PORT);
      continue;
    }

    if (cmd.type != AudioCmdType::PLAY_FILE) {
      continue;
    }

    File f = LittleFS.open(cmd.path, FILE_READ);
    if (!f) {
      Serial.printf("Open file failed: %s\n", cmd.path);
      continue;
    }

    WavInfo wav = {};
    if (!parseWav(f, wav)) {
      Serial.printf("Invalid wav file: %s\n", cmd.path);
      f.close();
      continue;
    }

    if (!(wav.bitsPerSample == 8 || wav.bitsPerSample == 16) || wav.channels > 2) {
      Serial.println("Only 8/16-bit mono/stereo PCM WAV supported.");
      f.close();
      continue;
    }

    if (!initI2S(wav.sampleRate, wav.channels, wav.bitsPerSample)) {
      Serial.println("I2S init failed.");
      f.close();
      continue;
    }

    f.seek(wav.dataOffset);
    uint32_t remaining = wav.dataSize;
    static uint8_t buffer[1024];
    bool stopNow = false;

    while (remaining > 0) {
      AudioCommand incoming = {};
      if (xQueueReceive(audioCmdQueue, &incoming, 0) == pdPASS) {
        if (incoming.type == AudioCmdType::STOP) {
          stopNow = true;
          break;
        }
        if (incoming.type == AudioCmdType::PLAY_FILE) {
          xQueueSendToFront(audioCmdQueue, &incoming, 0);
          stopNow = true;
          break;
        }
      }

      const size_t toRead = (remaining > sizeof(buffer)) ? sizeof(buffer) : remaining;
      const size_t n = f.read(buffer, toRead);
      if (n == 0) {
        break;
      }

      remaining -= n;

      size_t written = 0;
      if (wav.bitsPerSample == 8) {
        // Convert unsigned 8-bit PCM to signed 16-bit for better compatibility.
        static int16_t out[1024];
        const size_t samples = n;
        for (size_t i = 0; i < samples; ++i) {
          out[i] = ((int)buffer[i] - 128) << 8;
        }
        i2s_write(AUDIO_I2S_PORT, out, samples * sizeof(int16_t), &written, portMAX_DELAY);
      } else {
        i2s_write(AUDIO_I2S_PORT, buffer, n, &written, portMAX_DELAY);
      }
    }

    f.close();
    i2s_zero_dma_buffer(AUDIO_I2S_PORT);
    if (stopNow) {
      Serial.println("Playback interrupted.");
    } else {
      Serial.println("Playback finished.");
    }
  }
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\nBooting...");

  if (!LittleFS.begin(true)) {
    Serial.println("LittleFS mount failed");
  } else {
    Serial.println("LittleFS ready");
    logLittleFSFiles();
  }

  audioCmdQueue = xQueueCreate(6, sizeof(AudioCommand));
  if (!audioCmdQueue) {
    Serial.println("Create queue failed");
    return;
  }

  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(AP_IP, AP_GW, AP_MASK);
  WiFi.softAP(AP_SSID, AP_PASSWORD);

  dnsServer.start(DNS_PORT, "*", AP_IP);
  setupWebRoutes();

  // Core 0: network portal + DNS. Core 1: audio streaming.
  xTaskCreatePinnedToCore(networkTask, "networkTask", 6144, nullptr, 2, nullptr, 0);
  xTaskCreatePinnedToCore(audioTask, "audioTask", 8192, nullptr, 3, nullptr, 1);

  Serial.printf("AP SSID: %s  IP: %s\n", AP_SSID, WiFi.softAPIP().toString().c_str());
}

void loop() {
  // Keep loop empty. Work is handled by RTOS tasks.
  vTaskDelay(pdMS_TO_TICKS(1000));
}
