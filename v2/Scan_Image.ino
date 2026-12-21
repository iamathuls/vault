// ----- Scan Image screen (kept in the same sketch folder/tab set) -----

#define SCAN_W 256
#define SCAN_H 288
#define SCAN_BYTES (SCAN_W * SCAN_H / 2)   // 4 bits per pixel

static uint8_t *scanImg = nullptr;
static bool scanReady = false;
static bool scanSaved = false;

void wipeScanImage() {
  if (scanImg) {
    memset(scanImg, 0, SCAN_BYTES);
    free(scanImg);
    scanImg = nullptr;
  }
  scanReady = false;
  scanSaved = false;
}

static uint8_t scanPixel(int x, int y) {
  uint8_t b = scanImg[y * (SCAN_W / 2) + x / 2];
  return ((x & 1) ? (b & 0x0F) : (b >> 4)) * 17;
}

static void drawScanButtons() {
  drawButton(2, 290, 76, 29, "BACK", PANEL);
  if (scanReady) drawButton(82, 290, 76, 29, scanSaved ? "SAVED" : "SAVE",
                            scanSaved ? PANEL : lcd.color565(0, 105, 70));
  drawButton(162, 290, 76, 29, scanReady ? "RESCAN" : "SCAN",
             lcd.color565(0, 105, 125));
}

static void drawScanScreen(const char *msg) {
  lcd.fillScreen(BG);
  if (scanReady) {
    lgfx::rgb565_t line[240];
    for (int y = 0; y < SCAN_H; y++) {
      for (int x = 0; x < 240; x++) {
        uint8_t g = scanPixel(x + 8, y);       // centre 240 of 256 columns
        line[x] = lgfx::rgb565_t(g, g, g);
      }
      lcd.pushImage(0, y, 240, 1, line);
    }
  }
  if (msg && msg[0]) {
    lcd.fillRect(0, 0, 240, 22, PANEL);
    lcd.setTextDatum(middle_center);
    lcd.setTextSize(1);
    lcd.setTextColor(WHITE, PANEL);
    lcd.drawString(msg, 120, 11);
  }
  drawScanButtons();
}

void openScanScreen() {
  wipeScanImage();
  currentScreen = SCAN_IMAGE_SCREEN;
  lastActivity = millis();
  drawScanScreen("Tap SCAN, then place finger");
}

// Reads one sensor packet; returns payload length, or -1 on error
static int readScanPacket(uint8_t &pid, uint8_t *buf, int maxLen) {
  uint8_t b = 0, prev = 0;
  uint32_t start = millis();
  while (true) {                                // find header EF 01
    if (millis() - start > 2000 || FingerSerial.readBytes(&b, 1) != 1) return -1;
    if (prev == 0xEF && b == 0x01) break;
    prev = b;
  }
  uint8_t h[7];                                 // address(4), pid, length(2)
  if (FingerSerial.readBytes(h, 7) != 7) return -1;
  pid = h[4];
  int len = ((h[5] << 8) | h[6]) - 2;
  if (len < 0 || len > maxLen) return -1;
  if (len && FingerSerial.readBytes(buf, len) != (size_t)len) return -1;
  uint8_t c[2];
  if (FingerSerial.readBytes(c, 2) != 2) return -1;
  uint16_t sum = h[4] + h[5] + h[6];
  for (int i = 0; i < len; i++) sum += buf[i];
  return sum == ((c[0] << 8) | c[1]) ? len : -1;
}

static bool downloadScanImage() {
  const uint8_t upImage[] = {0xEF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF,
                             0x01, 0x00, 0x03, 0x0A, 0x00, 0x0E};
  while (FingerSerial.available()) FingerSerial.read();
  FingerSerial.setTimeout(1000);
  FingerSerial.write(upImage, sizeof(upImage));

  uint8_t pid = 0, buf[258];
  int len = readScanPacket(pid, buf, sizeof(buf));
  if (len < 1 || pid != 0x07 || buf[0] != 0x00) return false;

  int got = 0;
  do {
    len = readScanPacket(pid, buf, sizeof(buf));
    if (len < 0 || (pid != 0x02 && pid != 0x08) || got + len > SCAN_BYTES) return false;
    memcpy(scanImg + got, buf, len);
    got += len;
  } while (pid != 0x08);                        // 0x08 = last packet
  memset(buf, 0, sizeof(buf));
  return got == SCAN_BYTES;
}

static void doScan() {
  wipeScanImage();
  if (!fingerprintAvailable) { drawScanScreen("Sensor not detected"); return; }
  scanImg = (uint8_t *)malloc(SCAN_BYTES);
  if (!scanImg) { drawScanScreen("Not enough memory"); return; }

  drawScanScreen("Place finger on sensor...");
  if (!waitForFingerprintImage(10000)) {
    wipeScanImage();
    drawScanScreen("Timed out. Tap SCAN to retry");
    return;
  }
  drawScanScreen("Reading image, hold on...");
  scanReady = downloadScanImage();
  lastActivity = millis();
  if (!scanReady) {
    wipeScanImage();
    drawScanScreen("Read failed. Tap SCAN to retry");
    return;
  }
  drawScanScreen("");
}

// 8-bit grayscale BMP, full 256 x 288
static bool saveScanBMP(char *path, size_t pathLen) {
  if (!vaultStorageReady) return false;
  SD_MMC.mkdir("/fingerprints");
  int n = 1;
  for (; n <= 9999; n++) {
    snprintf(path, pathLen, "/fingerprints/scan_%04d.bmp", n);
    if (!SD_MMC.exists(path)) break;
  }
  if (n > 9999) return false;

  File f = SD_MMC.open(path, FILE_WRITE);
  if (!f) return false;

  const uint32_t offset = 54 + 1024;
  uint8_t h[54] = {'B', 'M'};
  writeU32LE(h + 2, offset + SCAN_W * SCAN_H);
  writeU32LE(h + 10, offset);
  writeU32LE(h + 14, 40);
  writeU32LE(h + 18, SCAN_W);
  writeU32LE(h + 22, (uint32_t)(-SCAN_H));      // top-down rows
  h[26] = 1;                                    // planes
  h[28] = 8;                                    // bits per pixel
  writeU32LE(h + 34, SCAN_W * SCAN_H);
  bool ok = f.write(h, sizeof(h)) == sizeof(h);

  for (int i = 0; ok && i < 256; i++) {
    uint8_t p[4] = {(uint8_t)i, (uint8_t)i, (uint8_t)i, 0};
    ok = f.write(p, 4) == 4;
  }
  uint8_t row[SCAN_W];
  for (int y = 0; ok && y < SCAN_H; y++) {
    for (int x = 0; x < SCAN_W; x++) row[x] = scanPixel(x, y);
    ok = f.write(row, SCAN_W) == SCAN_W;
  }
  memset(row, 0, sizeof(row));
  f.close();
  if (!ok) SD_MMC.remove(path);
  return ok;
}

void handleScanTouch(uint16_t x, uint16_t y) {
  if (y < 285) return;
  lastActivity = millis();
  if (x < 80) {
    wipeScanImage();
    currentScreen = SETTINGS_SCREEN;
    drawSettingsScreen();
  } else if (x >= 160) {
    doScan();
  } else if (scanReady && !scanSaved) {
    char path[40];
    scanSaved = saveScanBMP(path, sizeof(path));
    drawScanScreen(scanSaved ? path + 14 : "Save failed. Check SD card");
  }
}
