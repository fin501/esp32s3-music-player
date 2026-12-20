#include <FS.h>
#include <SD_MMC.h>
#include <LovyanGFX.hpp>
#include <Wire.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ElegantOTA.h>
#include <vector>
#include "Audio.h"

// ==========================================
// 1. LovyanGFX 螢幕驅動設定 (Waveshare 2.8" ST7789)
// ==========================================
class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ST7789 _panel_instance;
  lgfx::Bus_SPI       _bus_instance;
  lgfx::Light_PWM     _light_instance;

public:
  LGFX(void) {
    {
      auto cfg = _bus_instance.config();
      cfg.spi_host = SPI2_HOST;
      cfg.spi_mode = 0;
      cfg.freq_write = 40000000;
      cfg.pin_sclk = 40;
      cfg.pin_mosi = 45;
      cfg.pin_miso = -1;
      cfg.pin_dc   = 41;
      _bus_instance.config(cfg);
      _panel_instance.setBus(&_bus_instance);
    }
    {
      auto cfg = _panel_instance.config();
      cfg.pin_cs           = 42;
      cfg.pin_rst          = 39;
      cfg.pin_busy         = -1;
      cfg.panel_width      = 240;
      cfg.panel_height     = 320;
      cfg.offset_x         = 0;
      cfg.offset_y         = 0;
      cfg.invert           = true;
      cfg.rgb_order        = false;
      _panel_instance.config(cfg);
    }
    {
      auto cfg = _light_instance.config();
      cfg.pin_bl = 5;
      cfg.freq   = 44100;
      cfg.pwm_channel = 7;
      _light_instance.config(cfg);
      _panel_instance.setLight(&_light_instance);
    }
    setPanel(&_panel_instance);
  }
};

LGFX lcd;
LGFX_Sprite canvas(&lcd);
LGFX_Sprite photoCache(&lcd); // PSRAM 圖片快取，換頁不卡音樂

// ==========================================
// 2. 硬體腳位定義 (直接對照官方 Touch_CST3530.h)
// ==========================================
#define CST3530_ADDR                         0x58
#define CST3530_SDA_PIN                      1
#define CST3530_SCL_PIN                      3
#define CST3530_INT_PIN                      4
#define CST3530_RST_PIN                      2
#define CST3530_I2C_FREQ_HZ                  400000
#define CST3530_LCD_TOUCH_MAX_POINTS         5

#define ESP_LCD_TOUCH_CST3530_END_READ_REG   0xD00002AB
#define ESP_LCD_TOUCH_CST3530_DATA_REG       0xD0070000
#define ESP_LCD_TOUCH_CST3530_COORD_NEXT_REG 0xD0070900

#define SD_CLK  14
#define SD_CMD  17
#define SD_D0   16

#define I2S_BCLK 48
#define I2S_LRC  38
#define I2S_DOUT 47

// ==========================================
// 3. 配色主題 (Modern Dark UI)
// ==========================================
#define COL_BG        0x0841
#define COL_CARD      0x18E3
#define COL_ACCENT    0x05FF
#define COL_TEXT      0xFFFF
#define COL_SUBTEXT   0x9CD3
#define COL_BTN       0x2965
#define COL_OTA_ON    0xD986

// 進度條幾何設定
#define BAR_X         16
#define BAR_Y         146
#define BAR_W         208
#define BAR_H         6

// 頁面設定
#define TOTAL_PAGES   2  // 0: 音樂播放器, 1: 照片頁面

// ==========================================
// 4. 全域變數
// ==========================================
Audio audio;
WebServer server(80);
File uploadFile;

std::vector<String> playlist;
int currentTrack = 0;
int volumeLevel = 14;
bool isPlaying = false;
bool otaMode = false;
int discAngle = 0;

// 頁面與照片狀態
int currentPage = 0;
bool hasPhoto = false;
String photoStatus = "No JPG/PNG on SD";

// 觸控手勢與進度條拖曳狀態
unsigned long lastTouchPoll = 0;
unsigned long lastTouchAction = 0;
unsigned long lastUiRefresh = 0;
unsigned long lastSeekDraw = 0;

bool isTouching = false;
bool isSeeking = false;
int touchStartX = 0, touchStartY = 0;
int touchLastX = 0, touchLastY = 0;
int touchMissCount = 0;
float seekProgress = 0.0f;

// ==========================================
// 5. 微雪官方 V2 CST3530 觸控驅動
// ==========================================
static bool Touch2_I2C_Probe(uint8_t driver_addr) {
  Wire1.beginTransmission(driver_addr);
  return Wire1.endTransmission(true) == 0;
}

static bool Touch2_I2C_Read(uint8_t driver_addr, uint32_t reg_addr, uint8_t *reg_data, uint32_t length) {
  Wire1.beginTransmission(driver_addr);
  Wire1.write((uint8_t)((reg_addr >> 24) & 0xFF));
  Wire1.write((uint8_t)((reg_addr >> 16) & 0xFF));
  Wire1.write((uint8_t)((reg_addr >> 8) & 0xFF));
  Wire1.write((uint8_t)(reg_addr & 0xFF));
  if (Wire1.endTransmission(false)) {
    return false;
  }

  uint32_t read_len = Wire1.requestFrom(driver_addr, (size_t)length);
  if (read_len != length) {
    return false;
  }

  for (uint32_t i = 0; i < length; i++) {
    *reg_data++ = Wire1.read();
  }
  return true;
}

static bool Touch2_I2C_Write(uint8_t driver_addr, uint32_t reg_addr, const uint8_t *reg_data, uint32_t length) {
  Wire1.beginTransmission(driver_addr);
  Wire1.write((uint8_t)((reg_addr >> 24) & 0xFF));
  Wire1.write((uint8_t)((reg_addr >> 16) & 0xFF));
  Wire1.write((uint8_t)((reg_addr >> 8) & 0xFF));
  Wire1.write((uint8_t)(reg_addr & 0xFF));
  for (uint32_t i = 0; i < length; i++) {
    Wire1.write(*reg_data++);
  }
  if (Wire1.endTransmission(true)) {
    return false;
  }
  return true;
}

void initTouch(void) {
  Wire1.begin(CST3530_SDA_PIN, CST3530_SCL_PIN, CST3530_I2C_FREQ_HZ);
  pinMode(CST3530_INT_PIN, INPUT);
  pinMode(CST3530_RST_PIN, OUTPUT);

  digitalWrite(CST3530_RST_PIN, LOW);
  delay(100);
  digitalWrite(CST3530_RST_PIN, HIGH);
  delay(500);

  if (Touch2_I2C_Probe(CST3530_ADDR)) {
    Serial.println("Touch controller CST3530 initialized");
  } else {
    Serial.println("CST3530 not found at 0x58");
  }
}

bool readTouch(int &x, int &y) {
  uint8_t buf[51] = {0};

  if (!Touch2_I2C_Read(CST3530_ADDR, ESP_LCD_TOUCH_CST3530_DATA_REG, buf, 9)) {
    return false;
  }

  if ((buf[3] & 0x0F) == 0x00 || (buf[8] & 0xF0) == 0x00) {
    Touch2_I2C_Write(CST3530_ADDR, ESP_LCD_TOUCH_CST3530_END_READ_REG, NULL, 0);
    return false;
  }

  uint8_t touch_cnt = buf[3] & 0x0F;
  if (touch_cnt > CST3530_LCD_TOUCH_MAX_POINTS || touch_cnt == 0) {
    Touch2_I2C_Write(CST3530_ADDR, ESP_LCD_TOUCH_CST3530_END_READ_REG, NULL, 0);
    return false;
  }

  if (touch_cnt > 1) {
    Touch2_I2C_Read(CST3530_ADDR, ESP_LCD_TOUCH_CST3530_COORD_NEXT_REG, &buf[9], (touch_cnt - 1) * 5);
  }

  Touch2_I2C_Write(CST3530_ADDR, ESP_LCD_TOUCH_CST3530_END_READ_REG, NULL, 0);

  x = (uint16_t)(((buf[7] & 0x0F) << 8) + buf[4]);
  y = (uint16_t)(((buf[7] & 0xF0) << 4) + buf[5]);
  return true;
}

// ==========================================
// 6. 掃描 SD 卡 MP3 與載入照片快取
// ==========================================
void scanMP3Files() {
  playlist.clear();
  File root = SD_MMC.open("/");
  if (!root || !root.isDirectory()) return;

  File file = root.openNextFile();
  while (file) {
    if (!file.isDirectory()) {
      String name = file.name();
      String lower = name;
      lower.toLowerCase();
      if (lower.endsWith(".mp3")) {
        if (!name.startsWith("/")) name = "/" + name;
        playlist.push_back(name);
      }
    }
    file = root.openNextFile();
  }
}

bool drawImageFromSD(const char* path, bool isPng) {
  File f = SD_MMC.open(path, FILE_READ);
  if (!f) return false;

  size_t len = f.size();
  if (len == 0 || len > 4 * 1024 * 1024) {
    f.close();
    return false;
  }

  // 優先使用 PSRAM 配置暫存區，避免佔用內部 SRAM
  uint8_t* buf = (uint8_t*)ps_malloc(len);
  if (!buf) buf = (uint8_t*)malloc(len);
  if (!buf) {
    f.close();
    return false;
  }

  size_t totalRead = 0;
  while (totalRead < len) {
    size_t n = f.read(buf + totalRead, len - totalRead);
    if (n == 0) break;
    totalRead += n;
  }
  f.close();

  bool ok = false;
  if (totalRead == len) {
    ok = isPng ? photoCache.drawPng(buf, (uint32_t)len, 0, 40)
               : photoCache.drawJpg(buf, (uint32_t)len, 0, 40);
  }

  free(buf);
  return ok;
}

void loadPhotoToCache() {
  photoCache.fillSprite(COL_BG);
  hasPhoto = false;

  String targetPath = "";
  bool isPng = false;

  // 優先找 /photo.jpg 或 /photo.png，找不到則自動載入 SD 卡內第一張 JPG/JPEG/PNG
  if (SD_MMC.exists("/photo.jpg")) {
    targetPath = "/photo.jpg";
    isPng = false;
  } else if (SD_MMC.exists("/photo.png")) {
    targetPath = "/photo.png";
    isPng = true;
  } else {
    File root = SD_MMC.open("/");
    if (root && root.isDirectory()) {
      File file = root.openNextFile();
      while (file) {
        if (!file.isDirectory()) {
          String name = file.name();
          if (!name.startsWith("/")) name = "/" + name;
          String lower = name;
          lower.toLowerCase();
          // 略過 macOS 隱藏檔 (._開頭)
          if (!name.startsWith("/._")) {
            if (lower.endsWith(".jpg") || lower.endsWith(".jpeg")) {
              targetPath = name;
              isPng = false;
              break;
            } else if (lower.endsWith(".png")) {
              targetPath = name;
              isPng = true;
              break;
            }
          }
        }
        file = root.openNextFile();
      }
    }
  }

  if (targetPath.length() > 0) {
    hasPhoto = drawImageFromSD(targetPath.c_str(), isPng);
    if (hasPhoto) {
      photoStatus = targetPath;
    } else {
      photoStatus = "Err: " + targetPath;
    }
  } else {
    photoStatus = "No JPG/PNG on SD";
  }
}

String formatTime(uint32_t sec) {
  char buf[10];
  snprintf(buf, sizeof(buf), "%02d:%02d", sec / 60, sec % 60);
  return String(buf);
}

// ==========================================
// 7. 繪製 UI (頁面 0: 播放器 / 頁面 1: 照片頁)
// ==========================================
void drawPageDots() {
  int startX = 112;
  int dotY = 313;
  for (int i = 0; i < TOTAL_PAGES; i++) {
    uint16_t col = (i == currentPage) ? COL_ACCENT : 0x4208;
    canvas.fillCircle(startX + i * 16, dotY, (i == currentPage) ? 3 : 2, col);
  }
}

void drawPlayerPage() {
  canvas.fillSprite(COL_BG);

  // 頂部狀態欄
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(COL_SUBTEXT);
  canvas.setCursor(12, 8);
  if (playlist.size() > 0) {
    canvas.printf("TRACK %02d / %02d", currentTrack + 1, playlist.size());
  } else {
    canvas.print("NO SD / NO MP3");
  }

  canvas.setCursor(165, 8);
  canvas.setTextColor(otaMode ? COL_ACCENT : COL_SUBTEXT);
  canvas.printf("VOL:%02d", volumeLevel);

  // 中央黑膠唱片卡片
  canvas.fillRoundRect(14, 32, 212, 102, 14, COL_CARD);

  int cx = 66, cy = 83;
  canvas.fillCircle(cx, cy, 40, 0x0841);
  canvas.drawCircle(cx, cy, 36, 0x2965);
  canvas.drawCircle(cx, cy, 29, 0x2965);
  canvas.fillCircle(cx, cy, 16, isPlaying ? COL_ACCENT : 0x4208);
  canvas.fillCircle(cx, cy, 5, COL_CARD);

  if (isPlaying) {
    float rad = discAngle * 0.0174533f;
    int dx = cx + cos(rad) * 26;
    int dy = cy + sin(rad) * 26;
    canvas.fillCircle(dx, dy, 3, COL_ACCENT);
  }

  canvas.setFont(&fonts::efontTW_16);
  canvas.setTextColor(COL_TEXT);
  canvas.setCursor(116, 48);
  if (playlist.size() > 0) {
    String title = playlist[currentTrack];
    if (title.startsWith("/")) title = title.substring(1);
    if (title.endsWith(".mp3") || title.endsWith(".MP3")) {
      title = title.substring(0, title.length() - 4);
    }
    if (title.length() > 10) title = title.substring(0, 10) + "..";
    canvas.print(title);
  } else {
    canvas.print("請放入MP3");
  }

  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(isPlaying ? COL_ACCENT : COL_SUBTEXT);
  canvas.setCursor(116, 76);
  canvas.print(otaMode ? "OTA MODE" : (isPlaying ? "PLAYING" : "PAUSED"));

  canvas.setTextColor(COL_SUBTEXT);
  canvas.setCursor(116, 98);
  canvas.print("ESP32-S3 HiFi");

  // 進度條與時間（支援拖曳即時預覽，並相容 CBR / VBR MP3）
  uint32_t totSec = isPlaying ? audio.getAudioFileDuration() : 0;
  uint32_t curSec = 0;
  float progress = 0.0f;

  if (isSeeking) {
    progress = seekProgress;
    curSec = (uint32_t)(seekProgress * totSec);
  } else {
    curSec = isPlaying ? audio.getAudioCurrentTime() : 0;
    if (totSec > 0) {
      progress = (float)curSec / (float)totSec;
    } else if (isPlaying) {
      uint32_t fSize = audio.getFileSize();
      progress = (fSize > 0) ? (float)audio.getAudioFilePosition() / (float)fSize : 0.0f;
    }
  }
  if (progress < 0.0f) progress = 0.0f;
  if (progress > 1.0f) progress = 1.0f;

  canvas.fillRoundRect(BAR_X, BAR_Y, BAR_W, BAR_H, 3, 0x2965);
  int barFillW = (int)(BAR_W * progress);
  if (barFillW > 0) {
    canvas.fillRoundRect(BAR_X, BAR_Y, barFillW, BAR_H, 3, COL_ACCENT);
  }
  // 拖曳時進度點放大提示
  canvas.fillCircle(BAR_X + barFillW, BAR_Y + 3, isSeeking ? 7 : 5, isSeeking ? COL_ACCENT : COL_TEXT);
  if (isSeeking) {
    canvas.drawCircle(BAR_X + barFillW, BAR_Y + 3, 7, COL_TEXT);
  }

  canvas.setFont(&fonts::Font0);
  canvas.setTextColor(isSeeking ? COL_ACCENT : COL_SUBTEXT);
  canvas.setCursor(16, 158);
  canvas.print(formatTime(curSec));
  canvas.setTextColor(COL_SUBTEXT);
  canvas.setCursor(192, 158);
  canvas.print(formatTime(totSec));

  // 媒體控制三主鍵
  canvas.fillCircle(48, 210, 26, COL_BTN);
  canvas.fillTriangle(44, 210, 56, 202, 56, 218, COL_TEXT);
  canvas.fillRect(39, 202, 3, 16, COL_TEXT);

  canvas.fillCircle(120, 210, 34, isPlaying ? COL_ACCENT : COL_CARD);
  canvas.drawCircle(120, 210, 34, COL_ACCENT);
  if (isPlaying) {
    canvas.fillRoundRect(111, 198, 6, 24, 2, COL_BG);
    canvas.fillRoundRect(123, 198, 6, 24, 2, COL_BG);
  } else {
    canvas.fillTriangle(113, 197, 113, 223, 134, 210, COL_ACCENT);
  }

  canvas.fillCircle(192, 210, 26, COL_BTN);
  canvas.fillTriangle(196, 210, 184, 202, 184, 218, COL_TEXT);
  canvas.fillRect(198, 202, 3, 16, COL_TEXT);

  // 底部功能列：VOL- / WiFi OTA / VOL+
  canvas.fillRoundRect(14, 260, 52, 44, 10, COL_BTN);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(COL_TEXT);
  canvas.setCursor(26, 274);
  canvas.print("VOL-");

  canvas.fillRoundRect(74, 260, 92, 44, 10, otaMode ? COL_OTA_ON : COL_CARD);
  canvas.drawRoundRect(74, 260, 92, 44, 10, otaMode ? COL_OTA_ON : COL_ACCENT);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(COL_TEXT);
  if (otaMode) {
    canvas.setCursor(82, 266);
    canvas.print("192.168.4.1");
    canvas.setFont(&fonts::Font0);
    canvas.setCursor(84, 288);
    canvas.print("Tap to Close");
  } else {
    canvas.setCursor(88, 274);
    canvas.print("WiFi OTA");
  }

  canvas.fillRoundRect(174, 260, 52, 44, 10, COL_BTN);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(COL_TEXT);
  canvas.setCursor(185, 274);
  canvas.print("VOL+");

  drawPageDots();
  canvas.pushSprite(0, 0);
}

void drawPhotoPage() {
  if (hasPhoto) {
    photoCache.pushSprite(&canvas, 0, 0);
  } else {
    canvas.fillSprite(COL_BG);
    canvas.fillRoundRect(18, 95, 204, 130, 14, COL_CARD);
    canvas.setFont(&fonts::efontTW_16);
    canvas.setTextColor(COL_TEXT);
    canvas.setCursor(52, 118);
    canvas.print("尚未載入照片");
    canvas.setFont(&fonts::Font2);
    canvas.setTextColor(COL_ACCENT);
    canvas.setCursor(32, 152);
    String st = photoStatus;
    if (st.length() > 22) st = st.substring(0, 22) + "..";
    canvas.print(st);
    canvas.setTextColor(COL_SUBTEXT);
    canvas.setCursor(36, 174);
    canvas.print("Upload JPG/PNG via OTA");
  }

  // 頂部精簡狀態提示
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(isPlaying ? COL_ACCENT : COL_SUBTEXT);
  canvas.setCursor(12, 10);
  canvas.print(isPlaying ? "♪ PLAYING" : "GALLERY");

  canvas.setTextColor(COL_SUBTEXT);
  canvas.setCursor(150, 10);
  canvas.print("< SWIPE >");

  drawPageDots();
  canvas.pushSprite(0, 0);
}

void drawUI() {
  if (currentPage == 0) {
    drawPlayerPage();
  } else {
    drawPhotoPage();
  }
}

// ==========================================
// 8. 網頁管理介面 (SD 卡多檔上傳 + ElegantOTA)
// ==========================================
void handleRoot() {
  uint64_t totalMB = SD_MMC.totalBytes() / (1024 * 1024);
  uint64_t usedMB  = SD_MMC.usedBytes() / (1024 * 1024);

  String html = R"rawliteral(
<!DOCTYPE html><html><head><meta charset='utf-8'>
<meta name='viewport' content='width=device-width,initial-scale=1'>
<title>ESP32-S3 音樂與韌體中心</title>
<style>
  body{font-family:-apple-system,sans-serif;background:#0f172a;color:#f8fafc;margin:0;padding:16px;}
  .card{background:#1e293b;border-radius:14px;padding:16px;margin-bottom:16px;box-shadow:0 4px 12px rgba(0,0,0,0.3);}
  h2{margin:0 0 8px 0;font-size:20px;color:#38bdf8;}
  h3{margin:0 0 12px 0;font-size:16px;color:#e2e8f0;}
  .btn{display:inline-block;padding:12px 20px;background:#0284c7;color:#fff;text-decoration:none;border-radius:10px;font-weight:600;border:none;font-size:15px;cursor:pointer;}
  .btn-ota{background:linear-gradient(135deg,#0ea5e9,#2563eb);width:100%;text-align:center;box-sizing:border-box;}
  .file-item{display:flex;justify-content:space-between;align-items:center;padding:10px 0;border-bottom:1px solid #334155;}
  .del{color:#f87171;text-decoration:none;padding:4px 10px;background:#450a0a;border-radius:6px;font-size:13px;}
  input[type=file]{width:100%;padding:10px;background:#0f172a;border-radius:8px;color:#cbd5e1;margin-bottom:12px;box-sizing:border-box;}
</style></head><body>
<div class='card'>
  <h2>ESP32-S3 2.8 無線管理中心</h2>
  <p style='color:#94a3b8;font-size:14px;margin:4px 0 14px 0;'>SD 卡已使用: )rawliteral";

  html += String(usedMB) + " MB / " + String(totalMB) + " MB</p>";
  html += R"rawliteral(
  <a href='/update' class='btn btn-ota'>⚡ 進入韌體無線燒錄 (ElegantOTA)</a>
</div>
<div class='card'>
  <h3>📤 上傳音樂 (.mp3) 或照片 (photo.jpg)</h3>
  <form method='POST' action='/upload' enctype='multipart/form-data'>
    <input type='file' name='file' multiple required>
    <button type='submit' class='btn' style='width:100%;'>開始上傳到 SD 卡</button>
  </form>
</div>
<div class='card'>
  <h3>🎵 記憶卡檔案列表</h3>
)rawliteral";

  File root = SD_MMC.open("/");
  File f = root.openNextFile();
  int count = 0;
  while (f) {
    if (!f.isDirectory()) {
      count++;
      String name = f.name();
      if (!name.startsWith("/")) name = "/" + name;
      html += "<div class='file-item'><div><b>" + name + "</b><br><small style='color:#94a3b8;'>" + String(f.size() / 1024) + " KB</small></div>";
      html += "<a class='del' href='/delete?file=" + name + "' onclick='return confirm(\"確定刪除？\")'>刪除</a></div>";
    }
    f = root.openNextFile();
  }
  if (count == 0) html += "<p style='color:#64748b;'>目前記憶卡內沒有檔案</p>";
  html += "</div></body></html>";
  server.send(200, "text/html", html);
}

void handleDelete() {
  if (server.hasArg("file")) {
    String path = server.arg("file");
    if (SD_MMC.exists(path)) SD_MMC.remove(path);
    scanMP3Files();
    loadPhotoToCache();
    if (currentTrack >= (int)playlist.size()) currentTrack = 0;
    drawUI();
  }
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleUpload() {
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    String filename = upload.filename;
    if (!filename.startsWith("/")) filename = "/" + filename;
    uploadFile = SD_MMC.open(filename, FILE_WRITE);
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (uploadFile) uploadFile.write(upload.buf, upload.currentSize);
  } else if (upload.status == UPLOAD_FILE_END) {
    if (uploadFile) uploadFile.close();
    scanMP3Files();
    loadPhotoToCache();
    drawUI();
  }
}

void toggleOTA() {
  otaMode = !otaMode;
  if (otaMode) {
    isPlaying = false;
    audio.stopSong();
    WiFi.mode(WIFI_AP);
    WiFi.softAP("Touch28-OTA", "12345678");
    server.on("/", HTTP_GET, handleRoot);
    server.on("/delete", HTTP_GET, handleDelete);
    server.on("/upload", HTTP_POST, []() {
      server.sendHeader("Location", "/");
      server.send(303);
    }, handleUpload);
    ElegantOTA.begin(&server);
    server.begin();
  } else {
    server.stop();
    WiFi.mode(WIFI_OFF);
  }
  drawUI();
}

void playCurrentTrack() {
  if (playlist.size() == 0) return;
  audio.stopSong();
  audio.connecttoFS(SD_MMC, playlist[currentTrack].c_str());
  isPlaying = true;
  drawUI();
}

void audio_eof_mp3(const char *info) {
  if (playlist.size() > 0) {
    currentTrack = (currentTrack + 1) % playlist.size();
    playCurrentTrack();
  }
}

// 處理點擊按鈕 (僅在頁面 0 觸發)
void handlePlayerTap(int tx, int ty) {
  if (millis() - lastTouchAction < 220) return;
  lastTouchAction = millis();

  // 底部功能列 (Y: 255 ~ 310)
  if (ty >= 255 && ty <= 310) {
    if (tx < 70) { // VOL-
      if (volumeLevel > 0) volumeLevel--;
      audio.setVolume(volumeLevel);
      drawUI();
    } else if (tx >= 70 && tx <= 170) { // WiFi OTA
      toggleOTA();
    } else if (tx > 170) { // VOL+
      if (volumeLevel < 21) volumeLevel++;
      audio.setVolume(volumeLevel);
      drawUI();
    }
  }
  // 媒體控制三主鍵 (Y: 175 ~ 250)
  else if (!otaMode && ty >= 175 && ty <= 250 && playlist.size() > 0) {
    if (tx < 82) { // 上一首
      currentTrack = (currentTrack - 1 + playlist.size()) % playlist.size();
      playCurrentTrack();
    } else if (tx >= 82 && tx <= 158) { // 播放 / 暫停
      if (isPlaying) {
        isPlaying = false;
        audio.stopSong();
        drawUI();
      } else {
        playCurrentTrack();
      }
    } else if (tx > 158) { // 下一首
      currentTrack = (currentTrack + 1) % playlist.size();
      playCurrentTrack();
    }
  }
}

// ==========================================
// 9. 主程式 setup / loop
// ==========================================
void setup() {
  Serial.begin(115200);
  delay(300);

  lcd.init();
  lcd.setBrightness(220);

  canvas.setPsram(true);
  canvas.createSprite(240, 320);

  photoCache.setPsram(true);
  photoCache.createSprite(240, 320);

  initTouch();

  SD_MMC.setPins(SD_CLK, SD_CMD, SD_D0);
  if (SD_MMC.begin("/sdcard", true)) {
    scanMP3Files();
    loadPhotoToCache();
  }

  audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);
  audio.setVolume(volumeLevel);

  drawUI();
}

void loop() {
  if (otaMode) {
    server.handleClient();
    ElegantOTA.loop();
  } else if (isPlaying) {
    audio.loop();
    // 僅在音樂頁面且非拖曳進度條時自動刷新黑膠與時間
    if (currentPage == 0 && !isSeeking && millis() - lastUiRefresh > 500) {
      lastUiRefresh = millis();
      discAngle = (discAngle + 25) % 360;
      drawUI();
    }
  }

  // 每 25ms 輪詢一次觸控狀態機
  if (millis() - lastTouchPoll > 25) {
    lastTouchPoll = millis();
    int tx, ty;
    bool touched = readTouch(tx, ty);

    if (touched) {
      touchMissCount = 0;

      if (!isTouching) {
        // [按下瞬間]
        isTouching = true;
        touchStartX = tx;
        touchStartY = ty;
        touchLastX = tx;
        touchLastY = ty;

        // 判定是否點在進度條熱區 (頁面 0、播放中、Y 在 130~172)
        if (currentPage == 0 && !otaMode && isPlaying && ty >= 130 && ty <= 172) {
          isSeeking = true;
          seekProgress = constrain((float)(tx - BAR_X) / (float)BAR_W, 0.0f, 1.0f);
          drawUI();
        } else {
          isSeeking = false;
        }
      } else {
        // [持續拖曳中]
        touchLastX = tx;
        touchLastY = ty;

        if (isSeeking) {
          seekProgress = constrain((float)(tx - BAR_X) / (float)BAR_W, 0.0f, 1.0f);
          if (millis() - lastSeekDraw > 45) {
            lastSeekDraw = millis();
            drawUI();
          }
        }
      }
    } else if (isTouching) {
      // 連續 2 次讀不到觸控才判定為放開，避免滑動中途斷觸
      touchMissCount++;
      if (touchMissCount >= 2) {
        isTouching = false;
        touchMissCount = 0;

        if (isSeeking) {
          // [放開進度條 -> 執行檔案位元組位置跳轉]
          isSeeking = false;
          uint32_t fileSize = audio.getFileSize();
          if (isPlaying && fileSize > 0) {
            uint32_t targetPos = (uint32_t)((double)seekProgress * (double)fileSize);
            if (targetPos >= fileSize && fileSize > 1024) targetPos = fileSize - 1024;
            audio.setAudioFilePosition(targetPos);
          }
          lastUiRefresh = millis();
          drawUI();
        } else {
          int dx = touchLastX - touchStartX;
          int dy = touchLastY - touchStartY;

          // [水平滑動距離 >= 45px -> 左右切換頁面]
          if (abs(dx) >= 45 && abs(dx) > abs(dy)) {
            if (dx < 0) {
              currentPage = (currentPage + 1) % TOTAL_PAGES; // 左滑下一頁
            } else {
              currentPage = (currentPage - 1 + TOTAL_PAGES) % TOTAL_PAGES; // 右滑上一頁
            }
            drawUI();
          }
          // [短距離點擊 -> 觸發播放器按鈕]
          else if (abs(dx) < 25 && abs(dy) < 25 && currentPage == 0) {
            handlePlayerTap(touchLastX, touchLastY);
          }
        }
      }
    }
  }
}
