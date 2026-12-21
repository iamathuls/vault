// ----- File Manager: SD_MMC + optional LittleFS flash filesystem -----
#include <LittleFS.h>

static bool flashFSReady = false;
static bool fileManagerOnFlash = false;
static String fileManagerPath = "/";
static String fileManagerNames[6];
static bool fileManagerIsDir[6];
static uint16_t fileManagerCount = 0;
static uint16_t fileManagerPage = 0;
static uint16_t fileManagerTotal = 0;
static String fileViewerPath = "";
static bool fileViewerOnFlash = false;

static fs::FS *fileManagerFS() {
  if (fileManagerOnFlash) return flashFSReady ? (fs::FS *)&LittleFS : nullptr;
  return vaultStorageReady ? (fs::FS *)&SD_MMC : nullptr;
}

void initFileManagerStorage() {
  // Never format flash automatically: preserve any existing user data.
  flashFSReady = LittleFS.begin(false);
  Serial.printf("Internal flash filesystem (LittleFS): %s\\n", flashFSReady ? "ready" : "not available (no mounted LittleFS partition)");
}

static String fileManagerJoin(const String &base, const String &name) {
  if (base == "/") return "/" + name;
  return base + "/" + name;
}

static String fileManagerBaseName(const String &path) {
  int p = path.lastIndexOf('/');
  return p >= 0 ? path.substring(p + 1) : path;
}

static void fileManagerScanDirectory() {
  fileManagerCount = 0;
  fileManagerTotal = 0;
  fs::FS *fsys = fileManagerFS();
  if (!fsys) return;
  File dir = fsys->open(fileManagerPath.c_str());
  if (!dir || !dir.isDirectory()) { if (dir) dir.close(); return; }

  // Count all entries first, then collect the current six-entry page.
  File entry = dir.openNextFile();
  while (entry) {
    fileManagerTotal++;
    entry.close();
    entry = dir.openNextFile();
  }
  dir.close();

  uint16_t start = fileManagerPage * 6;
  dir = fsys->open(fileManagerPath.c_str());
  if (!dir) return;
  uint16_t index = 0;
  entry = dir.openNextFile();
  while (entry) {
    if (index >= start && fileManagerCount < 6) {
      fileManagerNames[fileManagerCount] = String(entry.name());
      // Some FS implementations return full paths; display only the leaf name.
      fileManagerNames[fileManagerCount] = fileManagerBaseName(fileManagerNames[fileManagerCount]);
      fileManagerIsDir[fileManagerCount] = entry.isDirectory();
      fileManagerCount++;
    }
    index++;
    entry.close();
    if (fileManagerCount >= 6) break;
    entry = dir.openNextFile();
  }
  dir.close();
}

void openFileManager() {
  fileManagerOnFlash = false;
  fileManagerPath = "/";
  fileManagerPage = 0;
  currentScreen = FILE_MANAGER_SCREEN;
  lastActivity = millis();
  drawFileManagerScreen();
}

void drawFileManagerScreen() {
  lcd.fillScreen(BG);
  drawHeader("FILE MANAGER");
  const uint16_t active = lcd.color565(0, 105, 85);
  lcd.fillRoundRect(5, 34, 112, 27, 6, fileManagerOnFlash ? PANEL : active);
  lcd.fillRoundRect(123, 34, 112, 27, 6, fileManagerOnFlash ? active : PANEL);
  lcd.setTextDatum(middle_center); lcd.setTextColor(WHITE, fileManagerOnFlash ? PANEL : active); lcd.setTextSize(1);
  lcd.drawString("INTERNAL", 61, 47);
  lcd.setTextColor(WHITE, fileManagerOnFlash ? active : PANEL);
  lcd.drawString("SD CARD", 179, 47);

  fs::FS *fsys = fileManagerFS();
  lcd.setTextDatum(middle_left); lcd.setTextColor(MUTED, BG); lcd.setTextSize(1);
  String source = fileManagerOnFlash ? "FLASH" : "SD";
  String pathLabel = source + ":" + fileManagerPath;
  if (pathLabel.length() > 31) pathLabel = "..." + pathLabel.substring(pathLabel.length() - 28);
  lcd.drawString(pathLabel, 8, 72);

  fileManagerScanDirectory();
  if (!fsys) {
    lcd.setTextDatum(middle_center); lcd.setTextColor(RED, BG);
    lcd.drawString(fileManagerOnFlash ? "LittleFS partition unavailable" : "SD card not mounted", 120, 155);
    lcd.setTextColor(MUTED, BG); lcd.drawString(fileManagerOnFlash ? "No flash filesystem to browse" : "Insert/check microSD card", 120, 176);
  } else if (fileManagerTotal == 0) {
    lcd.setTextDatum(middle_center); lcd.setTextColor(MUTED, BG); lcd.drawString("Folder is empty", 120, 158);
  } else {
    for (uint8_t i = 0; i < fileManagerCount; i++) {
      int y = 84 + i * 28;
      uint16_t fill = (i & 1) ? BG : PANEL;
      lcd.fillRoundRect(5, y, 230, 26, 4, fill);
      lcd.setTextDatum(middle_left); lcd.setTextColor(fileManagerIsDir[i] ? CYAN : WHITE, fill); lcd.setTextSize(1);
      String label = fileManagerNames[i];
      if (label.length() > 27) label = label.substring(0, 24) + "...";
      lcd.drawString(String(fileManagerIsDir[i] ? "[DIR] " : "      ") + label, 10, y + 13);
      if (!fileManagerIsDir[i] && label.endsWith(".bmp")) {
        lcd.setTextDatum(middle_right); lcd.setTextColor(GREEN, fill); lcd.drawString("BMP", 229, y + 13);
      }
    }
  }

  drawButton(5, 263, 53, 43, "UP", PANEL);
  drawButton(63, 263, 53, 43, "PREV", PANEL);
  drawButton(121, 263, 53, 43, "BACK", PANEL);
  drawButton(179, 263, 56, 43, "NEXT", PANEL);
  lcd.setTextDatum(middle_center); lcd.setTextColor(MUTED, BG); lcd.setTextSize(1);
  char pageText[24]; snprintf(pageText, sizeof(pageText), "%u / %u", fileManagerTotal ? fileManagerPage + 1 : 0, (fileManagerTotal + 5) / 6);
  lcd.drawString(pageText, 120, 316);
}

static bool fileManagerOpenBMP(const String &path) {
  fs::FS *fsys = fileViewerOnFlash ? (fs::FS *)&LittleFS : (fs::FS *)&SD_MMC;
  if (!fsys) return false;
  File f = fsys->open(path.c_str(), FILE_READ);
  if (!f) return false;
  uint8_t h[54];
  if (f.read(h, sizeof(h)) != sizeof(h) || h[0] != 'B' || h[1] != 'M') { f.close(); return false; }
  uint32_t offset = (uint32_t)h[10] | ((uint32_t)h[11] << 8) | ((uint32_t)h[12] << 16) | ((uint32_t)h[13] << 24);
  int32_t width = (int32_t)((uint32_t)h[18] | ((uint32_t)h[19] << 8) | ((uint32_t)h[20] << 16) | ((uint32_t)h[21] << 24));
  int32_t height = (int32_t)((uint32_t)h[22] | ((uint32_t)h[23] << 8) | ((uint32_t)h[24] << 16) | ((uint32_t)h[25] << 24));
  uint16_t depth = h[28] | ((uint16_t)h[29] << 8);
  uint32_t compression = (uint32_t)h[30] | ((uint32_t)h[31] << 8) | ((uint32_t)h[32] << 16) | ((uint32_t)h[33] << 24);
  if (width != 256 || (height != 288 && height != -288) || depth != 8 || compression != 0 || offset < 54) { f.close(); return false; }
  uint8_t palette[1024];
  if (f.read(palette, sizeof(palette)) != sizeof(palette)) { f.close(); return false; }

  lcd.fillScreen(BG);
  lcd.setTextDatum(middle_center); lcd.setTextColor(WHITE, BG); lcd.setTextSize(1);
  String title = fileManagerBaseName(path);
  if (title.length() > 27) title = title.substring(0, 24) + "...";
  lcd.drawString(title, 120, 10);
  uint8_t row[256];
  lgfx::rgb565_t line[240];
  bool topDown = height < 0;
  for (int outY = 0; outY < 270; outY++) {
    int scaledY = (outY * 288) / 270;
    int srcY = topDown ? scaledY : (287 - scaledY);
    if (!f.seek(offset + (uint32_t)srcY * 256) || f.read(row, sizeof(row)) != sizeof(row)) { f.close(); return false; }
    for (int x = 0; x < 240; x++) {
      uint8_t idx = row[(x * 256) / 240];
      uint8_t g = palette[idx * 4]; // scan BMP palette is grayscale
      line[x] = lgfx::rgb565_t(g, g, g);
    }
    lcd.pushImage(0, outY + 18, 240, 1, line);
  }
  f.close();
  drawButton(72, 290, 96, 27, "BACK", PANEL);
  return true;
}

void handleFileManagerTouch(uint16_t x, uint16_t y) {
  lastActivity = millis();
  if (y >= 34 && y <= 62) {
    bool newFlash = x < 120;
    if (newFlash != fileManagerOnFlash) { fileManagerOnFlash = newFlash; fileManagerPath = "/"; fileManagerPage = 0; drawFileManagerScreen(); }
    return;
  }
  if (y >= 84 && y < 252) {
    uint8_t item = (y - 84) / 28;
    if (item >= fileManagerCount) return;
    String name = fileManagerNames[item];
    String path = fileManagerJoin(fileManagerPath, name);
    if (fileManagerIsDir[item]) {
      fileManagerPath = path; fileManagerPage = 0; drawFileManagerScreen(); return;
    }
    String lower = name; lower.toLowerCase();
    if (lower.endsWith(".bmp")) {
      fileViewerOnFlash = fileManagerOnFlash;
      fileViewerPath = path;
      currentScreen = FILE_IMAGE_SCREEN;
      if (!fileManagerOpenBMP(fileViewerPath)) { currentScreen = FILE_MANAGER_SCREEN; drawFileManagerScreen(); setStatus("Unsupported or damaged BMP", 1800); }
    } else if (!fileManagerOnFlash &&
               (lower.endsWith(".wav") || lower.endsWith(".mp3"))) {
      startAudioPlayback(path);
    }
    return;
  }
  if (y >= 263 && y <= 308) {
    if (x < 61) {
      if (fileManagerPath != "/") { int p = fileManagerPath.lastIndexOf('/'); fileManagerPath = (p <= 0) ? "/" : fileManagerPath.substring(0, p); fileManagerPage = 0; }
      drawFileManagerScreen();
    } else if (x < 119) {
      if (fileManagerPage > 0) fileManagerPage--;
      drawFileManagerScreen();
    } else if (x < 177) {
      currentScreen = SETTINGS_SCREEN; drawSettingsScreen();
    } else {
      if ((fileManagerPage + 1) * 6 < fileManagerTotal) fileManagerPage++;
      drawFileManagerScreen();
    }
  }
}

void handleFileImageTouch(uint16_t x, uint16_t y) {
  if (y >= 286) { currentScreen = FILE_MANAGER_SCREEN; drawFileManagerScreen(); lastActivity = millis(); }
}
