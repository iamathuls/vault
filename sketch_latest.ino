
#include <Arduino.h>
#include <Wire.h>
#include <LovyanGFX.hpp>
#include <SD_MMC.h>
#include <Preferences.h>
#include <esp_system.h>
#include <esp_heap_caps.h>
#include <esp_sleep.h>
#include <mbedtls/gcm.h>
#include <WiFi.h>
#include <WebServer.h>
#include <sys/time.h>
#include <time.h>
#include <HijelHID_BLEKeyboard.h>
#include <qrcode.h>  

// TFT: ILI9341V, 240 x 320
#define TFT_SCLK 12
#define TFT_MOSI 11
#define TFT_MISO 13
#define TFT_CS   10
#define TFT_DC   46
#define TFT_BL   45

// FT6336G capacitive touchscreen
#define TOUCH_SDA  16
#define TOUCH_SCL  15
#define TOUCH_RST  18
#define TOUCH_INT  17
#define TOUCH_ADDR 0x38


#define BATTERY_ADC_PIN 9
#define BATTERY_VOLTAGE_MULTIPLIER 1.99f

float batteryVoltage = 0.0f;
int batteryPercentage = 0;

float readBatteryVoltage() {
  uint32_t total = 0;

  // Average 20 ADC readings
  for (int i = 0; i < 20; i++) {
    total += analogReadMilliVolts(BATTERY_ADC_PIN);
  }

  float adcVoltage = (total / 20.0f) / 1000.0f;

  return adcVoltage * BATTERY_VOLTAGE_MULTIPLIER;
}

// Approximate voltage-to-percentage conversion.
// Values are interpolated between the reference points.
int getBatteryPercentage(float voltage) {
  const float voltagePoints[] = {
    3.30f, 3.50f, 3.60f, 3.70f, 3.80f,
    3.90f, 4.00f, 4.10f, 4.20f
  };

  const int percentagePoints[] = {
    0, 10, 20, 35, 50, 65, 80, 90, 100
  };

  if (voltage <= voltagePoints[0]) return 0;
  if (voltage >= voltagePoints[8]) return 100;

  for (int i = 0; i < 8; i++) {
    if (voltage <= voltagePoints[i + 1]) {
      float fraction =
        (voltage - voltagePoints[i]) /
        (voltagePoints[i + 1] - voltagePoints[i]);

      return percentagePoints[i] +
        (int)((percentagePoints[i + 1] -
               percentagePoints[i]) * fraction + 0.5f);
    }
  }

  return 0;
}

void updateBatteryReading() {
  batteryVoltage = readBatteryVoltage();
  batteryPercentage = getBatteryPercentage(batteryVoltage);

  Serial.printf(
    "Battery: %.2f V | %d%%\n",
    batteryVoltage,
    batteryPercentage
  );
}

// BLE HID keyboard: sends credentials to the currently focused field on a paired device.
HijelHID_BLEKeyboard bleKeyboard;
bool bleKeyboardStarted = false;

static const char *DEFAULT_DEV_PIN = "1234";
String vaultPIN = DEFAULT_DEV_PIN;
bool vaultConfigReady = false;

// ----- Encrypted storage prototype -----
// Stage 5 supports multiple encrypted records; existing legacy record is migrated on save.
static const char *VAULT_FILE = "/vault.dat";
static const char *VAULT_TEMP = "/vault.tmp";
static const char *VAULT_BACKUP = "/vault.bak";
static const char *VAULT_REPAIR_BACKUP = "/vault.pre-repair.bak";
static const char *VAULT_REPAIR_TEMP = "/vault.repair.tmp";
static const char *VAULT_REPAIR_OLD = "/vault.repair.old";
static const uint8_t VAULT_MAGIC[4] = {'V', 'L', 'T', '2'};
static const size_t VAULT_KEY_SIZE = 32;
static const size_t VAULT_NONCE_SIZE = 12;
static const size_t VAULT_TAG_SIZE = 16;
static const size_t VAULT_HEADER_SIZE = 20;
static const size_t MAX_VAULT_PLAINTEXT = 2048;
static const uint8_t MAX_ACCOUNTS = 150;

struct VaultAccount {
  String site;
  String user;
  String password;
};
VaultAccount vaultAccounts[MAX_ACCOUNTS];
uint8_t vaultAccountCount = 0;
int selectedAccount = 0;
const uint8_t ACCOUNTS_PER_PAGE = 7;
uint8_t accountsPage = 0;
String editSite = "";
String editUser = "";
String editPassword = "";
char generatedPassword[33] = {0};
bool generatedPasswordReady = false;
bool generatedPasswordCustom = false;
uint8_t customPasswordLength = 12;
bool customUseUpper = true, customUseLower = true, customUseNumbers = true, customUseSymbols = true;
uint8_t editField = 0; // 0=site, 1=username, 2=password
bool keyboardShift = false;
bool keyboardSymbols = false;
bool editingExistingAccount = false;
bool passwordVisible = false;
// Briefly reveal only the newest character while typing in the password field.
uint32_t passwordPreviewUntil = 0;
const uint32_t PASSWORD_PREVIEW_MS = 900;
String serialLineBuffer = "";

uint8_t vaultKey[VAULT_KEY_SIZE];
bool vaultStorageReady = false;
bool accountLoaded = false;
// True when /vault.dat exists but its structure cannot be read as VLT2.
bool vaultFileInvalid = false;
String accountSite = "";
String accountUser = "";
String accountPassword = "";

const uint32_t AUTO_LOCK_MS = 180000;

// ----- Display configuration -----

class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ILI9341 panel;
  lgfx::Bus_SPI bus;

public:
  LGFX() {
    auto b = bus.config();

    b.spi_host = SPI2_HOST;
    b.spi_mode = 0;
    b.freq_write = 40000000;
    b.freq_read = 16000000;
    b.spi_3wire = false;
    b.use_lock = true;
    b.dma_channel = SPI_DMA_CH_AUTO;
    b.pin_sclk = TFT_SCLK;
    b.pin_mosi = TFT_MOSI;
    b.pin_miso = TFT_MISO;
    b.pin_dc = TFT_DC;

    bus.config(b);
    panel.setBus(&bus);

    auto p = panel.config();
    p.pin_cs = TFT_CS;
    p.pin_rst = -1;
    p.pin_busy = -1;
    p.memory_width = 240;
    p.memory_height = 320;
    p.panel_width = 240;
    p.panel_height = 320;
    p.offset_x = 0;
    p.offset_y = 0;
    p.offset_rotation = 0;
    p.dummy_read_pixel = 8;
    p.dummy_read_bits = 1;
    p.readable = true;
    p.invert = true;
    p.rgb_order = false;
    p.dlen_16bit = false;
    p.bus_shared = false;

    panel.config(p);
    setPanel(&panel);
  }
};

LGFX lcd;

// ----- Screens -----

enum Screen {
  PIN_SCREEN,
  HOME_SCREEN,
  MY_ACCOUNTS_SCREEN,
  ACCOUNT_DETAIL_SCREEN,
  ADD_ACCOUNT_SCREEN,
  DELETE_CONFIRM_SCREEN,
  AOA_QR_SCREEN,
  PASSWORD_MODE_SCREEN,
  PASSWORD_CONFIG_SCREEN,
  GENERATE_SCREEN,
  SETTINGS_SCREEN,
  CHANGE_PIN_SCREEN,
  SYSTEM_INFO_SCREEN
};

Screen currentScreen = PIN_SCREEN;

// Two-step confirmation prevents accidental shutdown from the lock screen.
bool powerOffConfirm = false;

// ----- AOA (Add Over Air) local web interface -----
static const char *AOA_SSID = "Athul's_Vault_Wifi";
static char AOA_AP_PASSWORD[17] = {0};

static void generateAOAPassword() {
  static const char alphabet[] =
    "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789";

  const size_t alphabetLength = sizeof(alphabet) - 1;
  uint8_t randomBytes[16];
  esp_fill_random(randomBytes, sizeof(randomBytes));

  for (size_t i = 0; i < sizeof(randomBytes); ++i) {
    AOA_AP_PASSWORD[i] = alphabet[randomBytes[i] % alphabetLength];
  }

  AOA_AP_PASSWORD[16] = '\0';
  memset(randomBytes, 0, sizeof(randomBytes));
}

WebServer aoaServer(80);
bool aoaActive = false;
IPAddress aoaAuthenticatedIP(0, 0, 0, 0);
uint32_t aoaSessionUntil = 0;
uint32_t aoaPinLockoutUntil = 0;
uint8_t aoaBadPinAttempts = 0;
uint8_t aoaAccessLevel = 0; // 1 temporary add-only, 2 master administrator
String aoaTemporaryPIN = "";
const uint32_t AOA_SESSION_MS = 5UL * 60UL * 1000UL;
const uint32_t AOA_LOCKOUT_MS = 30UL * 1000UL;

// Clock is set by a master-authenticated phone through the AOA hotspot.
bool deviceClockIsSet = false;
uint32_t lastHeaderClockRefresh = 0;

// ----- State -----

String enteredPIN = "";
uint8_t pinChangeStep = 0;
String pinOldInput = "", pinNewInput = "", pinConfirmInput = "";
uint32_t pinPreviewUntil = 0;
const uint32_t PIN_PREVIEW_MS = 900;
String settingsMessage = "";
String statusMessage = "";

uint32_t statusUntil = 0;
uint32_t lastActivity = 0;


bool touchAvailable = false;
bool touchDown = false;

// Home-screen pull-down Quick Settings drawer.
bool quickDrawerOpen = false;
uint32_t quickDrawerOpenedAt = 0;
const uint32_t QUICK_DRAWER_TIMEOUT_MS = 10000;
bool quickSwipeTracking = false;
bool quickSliderDragging = false;
uint16_t quickSwipeStartX = 0;
uint16_t quickSwipeStartY = 0;
bool quickSwipeTapPending = false;
uint8_t screenBrightness = 255;


// ----- Colours -----

uint16_t BG, PANEL, WHITE, MUTED;
uint16_t CYAN, RED, GREEN, BORDER;

// ----- Forward declarations -----

void drawPINScreen();
void drawHomeScreen();
void drawQuickSettingsDrawer();
void handleQuickSettingsTouch(uint16_t x, uint16_t y);
void setScreenBrightness(uint8_t brightness);
void drawSettingsScreen();
void drawChangePINScreen();
void drawSystemInfoScreen();
void handleSettingsTouch(uint16_t x, uint16_t y);
void handleChangePINTouch(uint16_t x, uint16_t y);
void handleSystemInfoTouch(uint16_t x, uint16_t y);
bool initVaultConfig();
bool verifyVaultPIN(const String &candidate);
bool saveVaultPIN(const String &candidate);
void drawAOAQRScreen();
void handleAOAQRScreenTouch(uint16_t x, uint16_t y);
void lockVault();
void setStatus(const char *message, uint32_t duration = 1800);
void unlockVault();
void drawAccountsScreen();
void drawAccountDetailScreen();
void pasteCredentialOverBLE(const String &credential, const char *label);
void drawAddAccountScreen();
void drawGenerateScreen();
void handleGenerateTouch(uint16_t x, uint16_t y);
void drawPasswordModeScreen();
void handlePasswordModeTouch(uint16_t x, uint16_t y);
void drawPasswordConfigScreen();
void handlePasswordConfigTouch(uint16_t x, uint16_t y);
static void generateCustomPassword();
void handleAddAccountTouch(uint16_t x, uint16_t y);
bool initVaultStorage();
bool saveDemoAccount();
bool loadVaultAccount();
bool loadVaultAccounts();
bool saveAllAccounts();
void processSerialEntry();
void startAOA();
void stopAOA();
void serviceAOA();
void handleAOARoot();
void handleAOALogin();
void handleAOAAdd();
void handleAOAPing();
void handleAOANotFound();
void handleAOAManage();
void handleAOAView();
void handleAOAEdit();
void handleAOAUpdate();
void handleAOADelete();
bool aoaClientAuthenticated();
bool aoaIsAdmin();
int aoaAccountIndex();
String aoaHtmlEscape(const String &value);
String aoaPage(const String &body, const String &title = "AOA - Vault");
bool validAOAField(const String &value, size_t maxLen);

// =================================================
// ENCRYPTED MICROSD STORAGE (LEGACY + MULTI-ACCOUNT FORMAT)
// =================================================

static void writeU32LE(uint8_t *p, uint32_t n) {
  p[0] = n & 0xFF;
  p[1] = (n >> 8) & 0xFF;
  p[2] = (n >> 16) & 0xFF;
  p[3] = (n >> 24) & 0xFF;
}

static uint32_t readU32LE(const uint8_t *p) {
  return (uint32_t)p[0] |
         ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

bool initVaultStorage() {
  // Board's confirmed SDIO pins: CLK 38, CMD 40, D0 39.
  SD_MMC.setPins(38, 40, 39);
  if (!SD_MMC.begin("/sdcard", true, false)) {
    Serial.println("Vault storage: microSD mount failed.");
    return false;
  }

  Preferences prefs;
  if (!prefs.begin("vaultkey", false)) {
    Serial.println("Vault storage: cannot open NVS key namespace.");
    return false;
  }

  size_t keyLength = prefs.getBytesLength("aeskey");
  if (keyLength == VAULT_KEY_SIZE) {
    size_t got = prefs.getBytes("aeskey", vaultKey, VAULT_KEY_SIZE);
    prefs.end();
    if (got != VAULT_KEY_SIZE) {
      Serial.println("Vault storage: cannot read AES key.");
      return false;
    }
    Serial.println("Vault storage: existing AES key loaded from NVS.");
    return true;
  }

  if (keyLength != 0) {
    prefs.end();
    Serial.println("Vault storage: unexpected key length; refusing to overwrite.");
    return false;
  }

  // Create a random key only if one is not already present.
  esp_fill_random(vaultKey, sizeof(vaultKey));
  size_t wrote = prefs.putBytes("aeskey", vaultKey, sizeof(vaultKey));
  prefs.end();

  if (wrote != sizeof(vaultKey)) {
    memset(vaultKey, 0, sizeof(vaultKey));
    Serial.println("Vault storage: failed to save AES key.");
    return false;
  }

  Serial.println("Vault storage: new AES key created in NVS.");
  return true;
}

static bool decodeVaultFile(const char *path, bool allowKnownAnomaly, String &decoded, bool &hasAnomaly);

bool saveEncryptedPayload(const uint8_t *plain, size_t plainLen) {
  if (!vaultStorageReady || !plain || plainLen == 0 || plainLen > MAX_VAULT_PLAINTEXT) {
    return false;
  }

  uint8_t nonce[VAULT_NONCE_SIZE];
  uint8_t tag[VAULT_TAG_SIZE];
  uint8_t lenBytes[4];
  uint8_t aad[8];
  uint8_t *cipher = new uint8_t[plainLen];
  if (!cipher) return false;

  esp_fill_random(nonce, sizeof(nonce));
  writeU32LE(lenBytes, (uint32_t)plainLen);
  memcpy(aad, VAULT_MAGIC, 4);
  memcpy(aad + 4, lenBytes, 4);

  mbedtls_gcm_context ctx;
  mbedtls_gcm_init(&ctx);
  int rc = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, vaultKey, 256);
  if (rc == 0) {
    rc = mbedtls_gcm_crypt_and_tag(
      &ctx, MBEDTLS_GCM_ENCRYPT, plainLen,
      nonce, sizeof(nonce), aad, sizeof(aad),
      plain, cipher, sizeof(tag), tag
    );
  }
  mbedtls_gcm_free(&ctx);

  if (rc != 0) {
    memset(cipher, 0, plainLen);
    delete[] cipher;
    Serial.printf("Vault storage: AES-GCM encryption error %d.\n", rc);
    return false;
  }

  SD_MMC.remove(VAULT_TEMP);
  File f = SD_MMC.open(VAULT_TEMP, FILE_WRITE);
  if (!f) {
    memset(cipher, 0, plainLen);
    delete[] cipher;
    Serial.println("Vault storage: cannot create temporary file.");
    return false;
  }

  bool ok =
    f.write(VAULT_MAGIC, sizeof(VAULT_MAGIC)) == sizeof(VAULT_MAGIC) &&
    f.write(nonce, sizeof(nonce)) == sizeof(nonce) &&
    f.write(lenBytes, sizeof(lenBytes)) == sizeof(lenBytes) &&
    f.write(cipher, plainLen) == plainLen &&
    f.write(tag, sizeof(tag)) == sizeof(tag);
  f.flush();
  f.close();

  memset(cipher, 0, plainLen);
  delete[] cipher;

  if (!ok) {
    SD_MMC.remove(VAULT_TEMP);
    Serial.println("Vault storage: incomplete write.");
    return false;
  }

  // Authenticate and compare the temporary encrypted file before touching the current vault.
  String verifiedPayload;
  bool verifiedAnomaly = false;
  bool verified = decodeVaultFile(VAULT_TEMP, false, verifiedPayload, verifiedAnomaly) &&
                  !verifiedAnomaly && verifiedPayload.length() == plainLen &&
                  memcmp(verifiedPayload.c_str(), plain, plainLen) == 0;
  verifiedPayload = "";
  if (!verified) {
    SD_MMC.remove(VAULT_TEMP);
    Serial.println("Vault storage: temporary file verification failed; existing vault untouched.");
    return false;
  }

  // Keep previous file until the replacement has been written and authenticated.
  SD_MMC.remove(VAULT_BACKUP);
  bool hadOld = SD_MMC.exists(VAULT_FILE);
  if (hadOld && !SD_MMC.rename(VAULT_FILE, VAULT_BACKUP)) {
    SD_MMC.remove(VAULT_TEMP);
    Serial.println("Vault storage: couldn't preserve previous file.");
    return false;
  }

  if (!SD_MMC.rename(VAULT_TEMP, VAULT_FILE)) {
    if (hadOld) SD_MMC.rename(VAULT_BACKUP, VAULT_FILE);
    Serial.println("Vault storage: couldn't install new file.");
    return false;
  }

  SD_MMC.remove(VAULT_BACKUP);
  return true;
}

// Decode a vault file without changing it. The only accepted anomaly is the
// exact first-byte value observed during diagnosis (0x98 instead of 'V').
static bool decodeVaultFile(const char *path, bool allowKnownAnomaly,
                            String &decoded, bool &hasAnomaly) {
  decoded = "";
  hasAnomaly = false;
  File f = SD_MMC.open(path, FILE_READ);
  if (!f) {
    Serial.printf("Vault repair: cannot open %s for reading.\n", path);
    return false;
  }

  const size_t fileSize = f.size();
  if (fileSize < VAULT_HEADER_SIZE + VAULT_TAG_SIZE ||
      fileSize > VAULT_HEADER_SIZE + MAX_VAULT_PLAINTEXT + VAULT_TAG_SIZE) {
    f.close();
    Serial.printf("Vault repair: %s has invalid size %u.\n", path, (unsigned)fileSize);
    return false;
  }

  uint8_t magic[4] = {0};
  uint8_t nonce[VAULT_NONCE_SIZE] = {0};
  uint8_t lenBytes[4] = {0};
  uint8_t tag[VAULT_TAG_SIZE] = {0};
  bool ok = f.read(magic, sizeof(magic)) == sizeof(magic) &&
            f.read(nonce, sizeof(nonce)) == sizeof(nonce) &&
            f.read(lenBytes, sizeof(lenBytes)) == sizeof(lenBytes);
  if (!ok) {
    f.close();
    Serial.printf("Vault repair: couldn't read header from %s.\n", path);
    return false;
  }

  uint32_t len = readU32LE(lenBytes);
  const bool canonical = memcmp(magic, VAULT_MAGIC, sizeof(magic)) == 0;
  const bool anomaly = magic[0] == 0x98 &&
                       memcmp(magic + 1, VAULT_MAGIC + 1, 3) == 0;
  if ((!canonical && !(allowKnownAnomaly && anomaly)) ||
      len == 0 || len > MAX_VAULT_PLAINTEXT ||
      fileSize != VAULT_HEADER_SIZE + len + VAULT_TAG_SIZE) {
    f.close();
    Serial.printf("Vault repair: %s has an unexpected header or length.\n", path);
    return false;
  }

  uint8_t *cipher = new uint8_t[len];
  uint8_t *plain = new uint8_t[len + 1];
  if (!cipher || !plain) {
    if (cipher) delete[] cipher;
    if (plain) delete[] plain;
    f.close();
    Serial.println("Vault repair: insufficient memory to verify file.");
    return false;
  }

  ok = f.read(cipher, len) == len && f.read(tag, sizeof(tag)) == sizeof(tag);
  f.close();
  if (!ok) {
    memset(cipher, 0, len);
    memset(plain, 0, len + 1);
    delete[] cipher;
    delete[] plain;
    Serial.printf("Vault repair: incomplete read from %s.\n", path);
    return false;
  }

  // The original encryption code authenticated the canonical VLT2 magic as AAD.
  uint8_t aad[8];
  memcpy(aad, VAULT_MAGIC, 4);
  memcpy(aad + 4, lenBytes, 4);

  mbedtls_gcm_context ctx;
  mbedtls_gcm_init(&ctx);
  int rc = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, vaultKey, 256);
  if (rc == 0) {
    rc = mbedtls_gcm_auth_decrypt(&ctx, len, nonce, sizeof(nonce),
                                  aad, sizeof(aad), tag, sizeof(tag),
                                  cipher, plain);
  }
  mbedtls_gcm_free(&ctx);
  memset(cipher, 0, len);
  delete[] cipher;

  if (rc != 0) {
    memset(plain, 0, len + 1);
    delete[] plain;
    Serial.printf("Vault repair: AES-GCM authentication failed for %s.\n", path);
    return false;
  }

  plain[len] = '\0';
  decoded = String((char *)plain);
  memset(plain, 0, len + 1);
  delete[] plain;

  bool validPayload = decoded.startsWith("PV2\n");
  if (!validPayload) {
    int first = decoded.indexOf('|');
    int second = first < 0 ? -1 : decoded.indexOf('|', first + 1);
    validPayload = first > 0 && second > first + 1 && second < (int)decoded.length() - 1;
  }
  if (!validPayload) {
    decoded = "";
    Serial.printf("Vault repair: decrypted record structure invalid in %s.\n", path);
    return false;
  }

  hasAnomaly = anomaly;
  return true;
}

static bool copyFileExact(const char *fromPath, const char *toPath) {
  File in = SD_MMC.open(fromPath, FILE_READ);
  if (!in) return false;
  File out = SD_MMC.open(toPath, FILE_WRITE);
  if (!out) {
    in.close();
    return false;
  }

  uint8_t buffer[256];
  bool ok = true;
  while (in.available()) {
    int n = in.read(buffer, sizeof(buffer));
    if (n <= 0 || out.write(buffer, (size_t)n) != (size_t)n) {
      ok = false;
      break;
    }
  }
  out.flush();
  out.close();
  in.close();
  if (!ok) SD_MMC.remove(toPath);
  return ok;
}

static bool filesIdentical(const char *pathA, const char *pathB) {
  File a = SD_MMC.open(pathA, FILE_READ);
  File b = SD_MMC.open(pathB, FILE_READ);
  if (!a || !b) {
    if (a) a.close();
    if (b) b.close();
    return false;
  }
  if (a.size() != b.size()) {
    a.close(); b.close();
    return false;
  }
  uint8_t ba[128], bb[128];
  bool same = true;
  while (a.available() || b.available()) {
    int na = a.read(ba, sizeof(ba));
    int nb = b.read(bb, sizeof(bb));
    if (na != nb || na < 0 || (na > 0 && memcmp(ba, bb, (size_t)na) != 0)) {
      same = false;
      break;
    }
  }
  a.close(); b.close();
  return same;
}

// Repair only the known 0x98 -> 'V' header anomaly. It first validates the
// original, creates and byte-compares a backup, builds a corrected temporary
// file, verifies AES-GCM and record structure on that copy, then swaps files.
// The backup /vault.pre-repair.bak is deliberately retained after success.
static bool repairKnownHeaderAnomaly() {
  if (SD_MMC.exists(VAULT_REPAIR_BACKUP) || SD_MMC.exists(VAULT_REPAIR_OLD)) {
    Serial.println("Vault repair: safety backup/old file already exists; refusing to overwrite it.");
    return false;
  }

  String originalDecoded;
  bool originalHasAnomaly = false;
  if (!decodeVaultFile(VAULT_FILE, true, originalDecoded, originalHasAnomaly) ||
      !originalHasAnomaly) {
    originalDecoded = "";
    Serial.println("Vault repair: original did not pass anomaly validation; no repair made.");
    return false;
  }
  originalDecoded = "";

  if (SD_MMC.exists(VAULT_REPAIR_TEMP)) SD_MMC.remove(VAULT_REPAIR_TEMP);
  if (!copyFileExact(VAULT_FILE, VAULT_REPAIR_BACKUP) ||
      !filesIdentical(VAULT_FILE, VAULT_REPAIR_BACKUP)) {
    SD_MMC.remove(VAULT_REPAIR_BACKUP);
    Serial.println("Vault repair: could not create and verify an exact backup; original untouched.");
    return false;
  }
  Serial.println("Vault repair: exact backup created at /vault.pre-repair.bak.");

  File in = SD_MMC.open(VAULT_FILE, FILE_READ);
  File out = SD_MMC.open(VAULT_REPAIR_TEMP, FILE_WRITE);
  if (!in || !out) {
    if (in) in.close();
    if (out) out.close();
    SD_MMC.remove(VAULT_REPAIR_TEMP);
    Serial.println("Vault repair: could not open source/temp; original untouched.");
    return false;
  }

  int firstByte = in.read();
  bool ok = firstByte == 0x98 && out.write((uint8_t)'V') == 1;
  uint8_t buffer[256];
  while (ok && in.available()) {
    int n = in.read(buffer, sizeof(buffer));
    if (n <= 0 || out.write(buffer, (size_t)n) != (size_t)n) ok = false;
  }
  out.flush();
  out.close();
  in.close();

  String tempDecoded;
  bool tempHasAnomaly = false;
  if (!ok || !decodeVaultFile(VAULT_REPAIR_TEMP, false, tempDecoded, tempHasAnomaly) || tempHasAnomaly) {
    tempDecoded = "";
    SD_MMC.remove(VAULT_REPAIR_TEMP);
    Serial.println("Vault repair: corrected temporary file failed verification; original untouched.");
    return false;
  }
  tempDecoded = "";
  Serial.println("Vault repair: corrected temporary file passed AES-GCM and record validation.");

  if (!SD_MMC.rename(VAULT_FILE, VAULT_REPAIR_OLD)) {
    SD_MMC.remove(VAULT_REPAIR_TEMP);
    Serial.println("Vault repair: couldn't stage original file; original remains in place.");
    return false;
  }
  if (!SD_MMC.rename(VAULT_REPAIR_TEMP, VAULT_FILE)) {
    bool restored = SD_MMC.rename(VAULT_REPAIR_OLD, VAULT_FILE);
    Serial.printf("Vault repair: couldn't install corrected file; restore %s.\n", restored ? "succeeded" : "FAILED - keep SD card unchanged");
    return false;
  }

  String installedDecoded;
  bool installedAnomaly = false;
  bool installedOk = decodeVaultFile(VAULT_FILE, false, installedDecoded, installedAnomaly) && !installedAnomaly;
  installedDecoded = "";
  if (!installedOk) {
    SD_MMC.remove(VAULT_FILE);
    bool restored = SD_MMC.rename(VAULT_REPAIR_OLD, VAULT_FILE);
    Serial.printf("Vault repair: installed file failed final verification; original restore %s.\n", restored ? "succeeded" : "FAILED - keep SD card unchanged");
    return false;
  }

  SD_MMC.remove(VAULT_REPAIR_OLD);
  Serial.println("Vault repair: SUCCESS. /vault.dat is repaired and verified.");
  Serial.println("Vault repair: original retained at /vault.pre-repair.bak.");
  return true;
}

static bool addParsedAccount(const String &line) {
  if (vaultAccountCount >= MAX_ACCOUNTS) return false;
  int first = line.indexOf('|');
  int second = first < 0 ? -1 : line.indexOf('|', first + 1);
  if (first <= 0 || second <= first + 1 || second >= (int)line.length() - 1) return false;
  vaultAccounts[vaultAccountCount].site = line.substring(0, first);
  vaultAccounts[vaultAccountCount].user = line.substring(first + 1, second);
  vaultAccounts[vaultAccountCount].password = line.substring(second + 1);
  vaultAccountCount++;
  return true;
}

bool loadVaultAccounts() {
  vaultAccountCount = 0;
  accountLoaded = false;
  vaultFileInvalid = false;
  accountSite = "";
  accountUser = "";
  accountPassword = "";
  if (!vaultStorageReady) return false;

  String decoded;
  bool hasAnomaly = false;
  if (!decodeVaultFile(VAULT_FILE, true, decoded, hasAnomaly)) {
    vaultFileInvalid = SD_MMC.exists(VAULT_FILE);
    if (!vaultFileInvalid) Serial.println("Vault: no saved account file yet.");
    return false;
  }

  if (hasAnomaly) {
    Serial.println("Vault repair: authenticated anomaly confirmed; starting backed-up repair.");
    if (repairKnownHeaderAnomaly()) {
      String repairedDecoded;
      bool repairedAnomaly = false;
      if (decodeVaultFile(VAULT_FILE, false, repairedDecoded, repairedAnomaly) && !repairedAnomaly) {
        decoded = repairedDecoded;
        Serial.println("Vault repair: repaired record loaded successfully.");
      } else {
        Serial.println("Vault repair: post-repair reload failed; using authenticated original data where possible.");
      }
    } else {
      Serial.println("Vault repair: automatic repair was not completed; authenticated data remains readable.");
    }
  }

  bool parsed = true;
  if (decoded.startsWith("PV2\n")) {
    int pos = 4;
    while (pos < (int)decoded.length() && vaultAccountCount < MAX_ACCOUNTS) {
      int nl = decoded.indexOf('\n', pos);
      if (nl < 0) nl = decoded.length();
      String line = decoded.substring(pos, nl);
      if (line.length() && !addParsedAccount(line)) { parsed = false; break; }
      pos = nl + 1;
    }
    if (vaultAccountCount == 0 && decoded == "PV2\n") parsed = true;
    else if (vaultAccountCount == 0) parsed = false;
  } else {
    parsed = addParsedAccount(decoded); // existing legacy single-record file
  }
  decoded = "";
  if (!parsed) {
    vaultAccountCount = 0;
    vaultFileInvalid = true;
    Serial.println("Vault: decrypted account list is invalid; file preserved.");
    return false;
  }

  if (vaultAccountCount == 0) {
    selectedAccount = 0; accountSite = ""; accountUser = ""; accountPassword = "";
    accountLoaded = false; vaultFileInvalid = false;
    Serial.println("Vault: valid empty vault loaded.");
    return true;
  }
  if (selectedAccount >= vaultAccountCount) selectedAccount = 0;
  accountSite = vaultAccounts[selectedAccount].site;
  accountUser = vaultAccounts[selectedAccount].user;
  accountPassword = vaultAccounts[selectedAccount].password;
  accountLoaded = true;
  vaultFileInvalid = false;
  Serial.printf("Vault: loaded %u encrypted account(s).\n", vaultAccountCount);
  return true;
}

bool loadVaultAccount() {
  selectedAccount = 0;
  return loadVaultAccounts();
}

bool saveAllAccounts() {
  if (!vaultStorageReady || vaultAccountCount > MAX_ACCOUNTS) return false;
  String payload = "PV2\n";
  for (uint8_t i = 0; i < vaultAccountCount; i++) {
    const VaultAccount &a = vaultAccounts[i];
    if (!a.site.length() || !a.user.length() || !a.password.length() ||
        a.site.indexOf('|') >= 0 || a.user.indexOf('|') >= 0 || a.password.indexOf('|') >= 0 ||
        a.site.indexOf('\n') >= 0 || a.user.indexOf('\n') >= 0 || a.password.indexOf('\n') >= 0) {
      Serial.println("Vault: refusing invalid account field.");
      return false;
    }
    payload += a.site + "|" + a.user + "|" + a.password + "\n";
  }
  if (payload.length() > MAX_VAULT_PLAINTEXT) {
    Serial.println("Vault: account list is too large.");
    payload = "";
    return false;
  }
  bool ok = saveEncryptedPayload((const uint8_t *)payload.c_str(), payload.length());
  payload = "";
  if (ok) {
    Serial.println("Vault: all accounts saved with AES-GCM encryption.");
    loadVaultAccounts();
  }
  return ok;
}

bool saveDemoAccount() {
  if (!vaultStorageReady) {
    Serial.println("Vault: storage isn't ready.");
    return false;
  }

  if (SD_MMC.exists(VAULT_FILE)) {
    Serial.println("Vault: file already exists; refusing to overwrite it with demo data.");
    return false;
  }

  // Dummy-only data. This is not a real credential.
  const char demo[] = "example.com|demo_user|not-a-real-password";
  bool ok = saveEncryptedPayload((const uint8_t *)demo, strlen(demo));
  if (ok) {
    Serial.println("Vault: dummy account saved encrypted.");
    loadVaultAccount();
  }
  return ok;
}

// =================================================
// TOUCHSCREEN
// =================================================

uint8_t readTouchRegister(uint8_t reg) {
  Wire.beginTransmission(TOUCH_ADDR);
  Wire.write(reg);

  if (Wire.endTransmission(false) != 0) {
    return 0;
  }

  if (Wire.requestFrom(TOUCH_ADDR, (uint8_t)1) != 1) {
    return 0;
  }

  return Wire.read();
}

bool readTouch(uint16_t &x, uint16_t &y) {
  uint8_t count = readTouchRegister(0x02);

  if (count == 0 || count > 2) {
    return false;
  }

  Wire.beginTransmission(TOUCH_ADDR);
  Wire.write(0x03);

  if (Wire.endTransmission(false) != 0) {
    return false;
  }

  if (Wire.requestFrom(TOUCH_ADDR, (uint8_t)4) != 4) {
    return false;
  }

  uint8_t data[4];

  for (int i = 0; i < 4; i++) {
    data[i] = Wire.read();
  }

  uint16_t rawX = ((data[0] & 0x0F) << 8) | data[1];
  uint16_t rawY = ((data[2] & 0x0F) << 8) | data[3];

  // Your confirmed touch-coordinate correction.
  if (rawX > 239 || rawY > 319) {
    return false;
  }

  x = 239 - rawX;
  y = 319 - rawY;

  return true;
}

// =================================================
// DRAWING HELPERS
// =================================================

void drawButton(
  int x, int y, int w, int h,
  const char *label,
  uint16_t fill,
  uint16_t textColour = WHITE
) {
  lcd.fillRoundRect(x, y, w, h, 7, fill);
  lcd.drawRoundRect(x, y, w, h, 7, BORDER);

  lcd.setTextDatum(middle_center);
  lcd.setTextColor(textColour, fill);
  lcd.setTextSize(2);
  lcd.drawString(label, x + w / 2, y + h / 2);
}

void drawBatteryIndicator() {
  // Battery status strip inside Quick Settings, below the brightness control.
  uint16_t barColour;
  if (batteryPercentage < 20) {
    barColour = RED;
  } else if (batteryPercentage > 85) {
    barColour = GREEN;
  } else if (batteryPercentage >= 70) {
    barColour = lcd.color565(255, 220, 40); // Yellow: 70-85%
  } else {
    barColour = lcd.color565(255, 145, 35); // Orange: 20-70%
  }
  lcd.fillRoundRect(24, 139, 192, 4, 2, barColour);
}

void drawHeaderClock() {
  lcd.fillRect(158, 3, 43, 34, PANEL);
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(deviceClockIsSet ? GREEN : MUTED, PANEL);
  lcd.setTextSize(1);
  if (!deviceClockIsSet) {
    lcd.drawString("--:--", 179, 20);
    return;
  }
  time_t now = time(nullptr);
  struct tm localTimeInfo;
  if (now < 1704067200 || !localtime_r(&now, &localTimeInfo)) {
    deviceClockIsSet = false;
    lcd.drawString("--:--", 179, 20);
    return;
  }
  char clockText[6];
  strftime(clockText, sizeof(clockText), "%H:%M", &localTimeInfo);
  lcd.drawString(clockText, 179, 20);
}

/*void drawHeader(const char *title) {
  lcd.fillScreen(BG);
  lcd.fillRect(0, 0, 240, 40, PANEL);

  lcd.setTextDatum(middle_center);
  lcd.setTextColor(CYAN, PANEL);
  lcd.setTextSize(2);
  lcd.drawString(title, 120, 20);

  lcd.drawFastHLine(12, 41, 216, BORDER);
}*/
void drawHeader(const char *title) {
  // Keep the screen header clean; battery status is shown in Quick Settings.
  (void)title;
  lcd.fillScreen(BG);
}

void drawPINStatus() {
  if (statusMessage.length() == 0) return;

  if ((int32_t)(millis() - statusUntil) >= 0) {
    statusMessage = "";
    return;
  }

  lcd.fillRect(10, 99, 220, 17, BG);
  lcd.setTextDatum(middle_center);
  lcd.setTextSize(1);
  lcd.setTextColor(RED, BG);
  lcd.drawString(statusMessage, 120, 107);
}

void setStatus(const char *message, uint32_t duration) {
  statusMessage = message;
  statusUntil = millis() + duration;
}

// =================================================
// FINGERPRINT-FIRST LOCK SCREEN
// =================================================



// =================================================
// PIN SCREEN
// =================================================

void drawPINDots() {
  for (int i = 0; i < 4; i++) {
    int x = 78 + i * 28;

    lcd.fillCircle(x, 78, 7, PANEL);
    lcd.drawCircle(x, 78, 7, CYAN);

    if (i < (int)enteredPIN.length()) {
      lcd.fillCircle(x, 78, 4, CYAN);
    }
  }
}

void drawPINScreen() {
  drawHeader("SECURE VAULT");

  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, BG);
  lcd.setTextSize(2);
  lcd.drawString("Enter the PIN", 120, 56);

  drawPINDots();

  const char *keys[4][3] = {
    {"1", "2", "3"},
    {"4", "5", "6"},
    {"7", "8", "9"},
    {"C", "0", "<"}
  };

  int xs[3] = {20, 92, 164};
  int ys[4] = {119, 154, 189, 224};

  for (int r = 0; r < 4; r++) {
    for (int c = 0; c < 3; c++) {
      uint16_t fill = PANEL;
      uint16_t text = WHITE;

      if (r == 3 && c == 0) {
        fill = lcd.color565(95, 35, 40);
        text = lcd.color565(255, 205, 205);
      }

      drawButton(
        xs[c], ys[r], 56, 29,
        keys[r][c], fill, text
      );
    }
  }

  drawButton(
    20, 265, 200, 36, "UNLOCK",
    lcd.color565(0, 105, 125), WHITE
  );

  drawPINStatus();
}

void refreshPINScreen() {
  drawPINDots();
  drawPINStatus();
}

void enterDigit(char digit) {
  if (enteredPIN.length() < 4) {
    enteredPIN += digit;
    lastActivity = millis();
    refreshPINScreen();
  }
}

void clearPIN() {
  enteredPIN = "";
  statusMessage = "";
  drawPINScreen();
}

void unlockVault() {
  if (enteredPIN.length() != 4) {
    setStatus("Enter all four digits", 1800);
    refreshPINScreen();
    return;
  }

  if (verifyVaultPIN(enteredPIN)) {
    enteredPIN = "";
    statusMessage = "";

    currentScreen = HOME_SCREEN;
    lastActivity = millis();

    Serial.println("Vault unlocked with PIN.");
    drawHomeScreen();
  } else {
    enteredPIN = "";
    setStatus("Incorrect PIN", 1800);
    drawPINScreen();
    Serial.println("Incorrect PIN.");
  }
}

// =================================================
// FINGERPRINT PROCESSING
// =================================================





// Polls the sensor without an enrolment/search loop.
// A finger must be removed before another attempt.


// =================================================
// AOA - TEMPORARY ADD-ONLY PIN + MASTER ADMIN
// =================================================
String aoaHtmlEscape(const String &v) {
  String o; o.reserve(v.length()+8);
  for(size_t i=0;i<v.length();i++){char c=v[i];if(c=='&')o+="&amp;";else if(c=='<')o+="&lt;";else if(c=='>')o+="&gt;";else if(c=='"')o+="&quot;";else if(c=='\'')o+="&#39;";else o+=c;}
  return o;
}
String aoaPage(const String &body,const String &title) {
  String h;h.reserve(body.length()+900);
  h+=F("<!doctype html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'><meta http-equiv='Cache-Control' content='no-store'><title>");
  h+=aoaHtmlEscape(title);
  h+=F("</title><style>body{font-family:Arial;background:#0f1623;color:#f5f8ff;margin:0;padding:18px}main{max-width:520px;margin:auto;background:#233042;padding:18px;border-radius:14px}h2,h3{color:#46dcf0}label{display:block;margin:14px 0 5px}input{box-sizing:border-box;width:100%;padding:12px;border-radius:7px;border:1px solid #789;background:#101a28;color:white;font-size:16px}button,.btn{display:inline-block;box-sizing:border-box;margin-top:12px;padding:11px;border:0;border-radius:8px;background:#087e91;color:white;font-weight:bold;text-decoration:none;text-align:center}.wide{width:100%}.danger{background:#9b3038}.secondary{background:#45566c}.item{background:#172333;border:1px solid #40536b;border-radius:9px;padding:12px;margin:10px 0;overflow-wrap:anywhere}.note{font-size:13px;color:#b0bed0;line-height:1.45}.ok{color:#5ae696}.err{color:#ff777d}.actions{display:flex;gap:8px;flex-wrap:wrap}.actions>*{flex:1;min-width:70px}.value{overflow-wrap:anywhere;white-space:pre-wrap}</style></head><body><main><h2>ES3C28P Vault</h2>");
  h+=body;h+=F("</main><script>setInterval(()=>fetch('/ping',{cache:'no-store'}).catch(()=>{}),20000);</script></body></html>");return h;
}
bool aoaClientAuthenticated(){
  if(!aoaActive||!aoaAccessLevel||aoaAuthenticatedIP==IPAddress(0,0,0,0))return false;
  if((int32_t)(millis()-aoaSessionUntil)>=0){aoaAuthenticatedIP=IPAddress(0,0,0,0);aoaAccessLevel=0;return false;}
  return aoaServer.client().remoteIP()==aoaAuthenticatedIP;
}
bool aoaIsAdmin(){return aoaClientAuthenticated()&&aoaAccessLevel==2;}
int aoaAccountIndex(){
  if(!aoaServer.hasArg("id"))return -1;String v=aoaServer.arg("id");if(!v.length()||v.length()>3)return -1;
  for(size_t i=0;i<v.length();i++)if(v[i]<'0'||v[i]>'9')return -1;
  int n=v.toInt();return(n>=0&&n<vaultAccountCount&&n<MAX_ACCOUNTS)?n:-1;
}
bool validAOAField(const String &v,size_t m){
  if(!v.length()||v.length()>m)return false;for(size_t i=0;i<v.length();i++)if(v[i]=='|'||v[i]=='\n'||v[i]=='\r'||v[i]=='\0')return false;return true;
}
void handleAOARoot(){
  lastActivity=millis();String b;
  if(aoaClientAuthenticated()){
    b=aoaAccessLevel==2?F("<p class='ok'>Master PIN verified — administrator access.</p>"):F("<p class='ok'>Temporary PIN verified — add-only access.</p>");
    b+=F("<form method='POST' action='/add'><label>Website / service</label><input name='site' maxlength='40' required><label>Username</label><input name='user' maxlength='40' required><label>Password</label><input name='pass' type='password' maxlength='64' required><button class='wide'>Save new credential</button></form>");
    if(aoaAccessLevel==2)b+=F("<a class='btn wide' href='/manage'>Manage saved credentials</a><a class='btn secondary wide' href='/clock'>Sync device clock</a><p class='note'>Master PIN allows viewing, adding, editing and deleting credentials.</p>");
    else b+=F("<p class='note'>Temporary PIN allows adding only. Existing credentials cannot be viewed, modified or deleted.</p>");
  }else{
    b=F("<p class='note'>Use the temporary PIN shown on the device for add-only access, or the device master PIN for full management.</p><form method='POST' action='/login'><label>Access PIN</label><input name='pin' type='password' inputmode='numeric' maxlength='12' required><button class='wide'>Sign in</button></form><p class='note'>Temporary PIN: add only. Master PIN: full access.</p>");
  }
  aoaServer.sendHeader("Cache-Control","no-store, no-cache, must-revalidate");aoaServer.send(200,"text/html",aoaPage(b,"Vault sign in"));
}
void handleAOALogin(){
  lastActivity=millis();if(!aoaActive){aoaServer.send(503,"text/plain","AOA disabled");return;}
  if((int32_t)(millis()-aoaPinLockoutUntil)<0){aoaServer.send(429,"text/html",aoaPage(F("<p class='err'>Too many attempts. Wait 30 seconds.</p><a class='btn' href='/'>Back</a>")));return;}
  String p=aoaServer.arg("pin");uint8_t level=0;
  if(p.length()&&verifyVaultPIN(p))level=2;else if(p.length()==6&&p==aoaTemporaryPIN)level=1;p="";
  if(level){aoaBadPinAttempts=0;aoaAuthenticatedIP=aoaServer.client().remoteIP();aoaAccessLevel=level;aoaSessionUntil=millis()+AOA_SESSION_MS;aoaServer.sendHeader("Cache-Control","no-store");aoaServer.sendHeader("Location","/",true);aoaServer.send(303,"text/plain","PIN accepted.");return;}
  if(++aoaBadPinAttempts>=5){aoaBadPinAttempts=0;aoaPinLockoutUntil=millis()+AOA_LOCKOUT_MS;}
  aoaServer.send(401,"text/html",aoaPage(F("<p class='err'>Incorrect PIN.</p><a class='btn' href='/'>Try again</a>")));
}
void handleAOAAdd(){
  lastActivity=millis();if(!aoaClientAuthenticated()){aoaServer.send(401,"text/html",aoaPage(F("<p class='err'>Session expired.</p><a href='/'>Sign in</a>")));return;}
  String site=aoaServer.arg("site"),user=aoaServer.arg("user"),pass=aoaServer.arg("pass");
  if(!validAOAField(site,40)||!validAOAField(user,40)||!validAOAField(pass,64)){site="";user="";pass="";aoaServer.send(400,"text/html",aoaPage(F("<p class='err'>Invalid fields. Nothing saved.</p><a href='/'>Back</a>")));return;}
  bool loaded=loadVaultAccounts();if(!loaded&&(vaultFileInvalid||SD_MMC.exists(VAULT_FILE))){site="";user="";pass="";aoaServer.send(500,"text/html",aoaPage(F("<p class='err'>Vault validation failed. No changes made.</p>")));return;}
  if(!SD_MMC.exists(VAULT_FILE))vaultAccountCount=0;
  if(!vaultStorageReady||vaultAccountCount>=MAX_ACCOUNTS){site="";user="";pass="";aoaServer.send(409,"text/html",aoaPage(F("<p class='err'>Storage unavailable or capacity reached.</p>")));return;}
  vaultAccounts[vaultAccountCount].site=site;vaultAccounts[vaultAccountCount].user=user;vaultAccounts[vaultAccountCount].password=pass;vaultAccountCount++;
  bool ok=saveAllAccounts();site="";user="";pass="";
  if(!ok){if(vaultAccountCount) vaultAccountCount--;vaultAccounts[vaultAccountCount].site="";vaultAccounts[vaultAccountCount].user="";vaultAccounts[vaultAccountCount].password="";aoaServer.send(500,"text/html",aoaPage(F("<p class='err'>Save failed. Previous vault retained.</p>")));return;}
  aoaSessionUntil=millis()+AOA_SESSION_MS;aoaServer.sendHeader("Cache-Control","no-store");aoaServer.send(200,"text/html",aoaPage(F("<p class='ok'>Credential saved and encrypted.</p><a class='btn' href='/'>Add another</a>")));
}
void handleAOAManage(){
  lastActivity=millis();if(!aoaIsAdmin()){aoaServer.send(403,"text/plain","Master PIN required");return;}
  bool ok=loadVaultAccounts();if(!ok&&(vaultFileInvalid||SD_MMC.exists(VAULT_FILE))){aoaServer.send(500,"text/html",aoaPage(F("<p class='err'>Vault validation failed.</p>")));return;}if(!SD_MMC.exists(VAULT_FILE))vaultAccountCount=0;
  String b=F("<p class='ok'>Master access — credentials are shown below.</p>");b+=F("<p class='note'>");b+=String(vaultAccountCount);b+=F(" stored credential(s).</p>");
  int page=aoaServer.hasArg("page")?((int)aoaServer.arg("page").toInt()):0;if(page<0)page=0;const int per=12;int pages=max(1,((int)vaultAccountCount+per-1)/per);if(page>=pages)page=pages-1;
  for(int i=page*per;i<min((int)vaultAccountCount,(page+1)*per);i++){
    b+=F("<div class='item'><b>");b+=String(i+1);b+=F(". ");b+=aoaHtmlEscape(vaultAccounts[i].site);b+=F("</b><br><span class='note'>");b+=aoaHtmlEscape(vaultAccounts[i].user);b+=F("</span><div class='actions'><a class='btn' href='/view?id=");b+=String(i);b+=F("'>View</a><a class='btn secondary' href='/edit?id=");b+=String(i);b+=F("'>Edit</a><form method='POST' action='/delete'><input type='hidden' name='id' value='");b+=String(i);b+=F("'><button class='danger wide' onclick=\"return confirm('Delete permanently?')\">Delete</button></form></div></div>");
  }
  if(page>0){b+=F("<a class='btn secondary' href='/manage?page=");b+=String(page-1);b+=F("'>Previous</a>");}
  if(page+1<pages){b+=F("<a class='btn secondary' href='/manage?page=");b+=String(page+1);b+=F("'>Next</a>");}
  b+=F("<a class='btn wide' href='/'>Back to add page</a>");aoaServer.sendHeader("Cache-Control","no-store, no-cache, must-revalidate");aoaServer.send(200,"text/html",aoaPage(b,"Manage credentials"));
}
void handleAOAView(){
  if(!aoaIsAdmin()){aoaServer.send(403,"text/plain","Master PIN required");return;}if(!loadVaultAccounts()&&(vaultFileInvalid||SD_MMC.exists(VAULT_FILE))){aoaServer.send(500,"text/plain","Vault invalid");return;}
  int i=aoaAccountIndex();if(i<0){aoaServer.send(404,"text/plain","Not found");return;}const VaultAccount&a=vaultAccounts[i];String b=F("<div class='item'><b>Website</b><p>");b+=aoaHtmlEscape(a.site);b+=F("</p><b>Username</b><p>");b+=aoaHtmlEscape(a.user);b+=F("</p><b>Password</b><p>");b+=aoaHtmlEscape(a.password);b+=F("</p></div><a class='btn' href='/edit?id=");b+=String(i);b+=F("'>Edit</a><a class='btn secondary' href='/manage'>Back</a>");aoaServer.sendHeader("Cache-Control","no-store");aoaServer.send(200,"text/html",aoaPage(b,"View credential"));
}
void handleAOAEdit(){
  if(!aoaIsAdmin()){aoaServer.send(403,"text/plain","Master PIN required");return;}if(!loadVaultAccounts()&&(vaultFileInvalid||SD_MMC.exists(VAULT_FILE))){aoaServer.send(500,"text/plain","Vault invalid");return;}
  int i=aoaAccountIndex();if(i<0){aoaServer.send(404,"text/plain","Not found");return;}const VaultAccount&a=vaultAccounts[i];String b=F("<form method='POST' action='/update'><input type='hidden' name='id' value='");b+=String(i);b+=F("'><label>Website</label><input name='site' maxlength='40' required value='");b+=aoaHtmlEscape(a.site);b+=F("'><label>Username</label><input name='user' maxlength='40' required value='");b+=aoaHtmlEscape(a.user);b+=F("'><label>Password</label><input name='pass' maxlength='64' required value='");b+=aoaHtmlEscape(a.password);b+=F("'><button class='wide'>Save changes</button></form><a class='btn secondary wide' href='/manage'>Cancel</a>");aoaServer.sendHeader("Cache-Control","no-store, no-cache, must-revalidate");aoaServer.send(200,"text/html",aoaPage(b,"Edit credential"));
}
void handleAOAUpdate(){
  if(!aoaIsAdmin()){aoaServer.send(403,"text/plain","Master PIN required");return;}if(!loadVaultAccounts()&&(vaultFileInvalid||SD_MMC.exists(VAULT_FILE))){aoaServer.send(500,"text/plain","Vault invalid");return;}
  int i=aoaAccountIndex();String site=aoaServer.arg("site"),user=aoaServer.arg("user"),pass=aoaServer.arg("pass");if(i<0||!validAOAField(site,40)||!validAOAField(user,40)||!validAOAField(pass,64)){site="";user="";pass="";aoaServer.send(400,"text/plain","Invalid form");return;}
  VaultAccount old=vaultAccounts[i];vaultAccounts[i].site=site;vaultAccounts[i].user=user;vaultAccounts[i].password=pass;site="";user="";pass="";
  if(!saveAllAccounts()){vaultAccounts[i]=old;old.site="";old.user="";old.password="";aoaServer.send(500,"text/html",aoaPage(F("<p class='err'>Save failed; original retained.</p><a href='/manage'>Back</a>")));return;}
  old.site="";old.user="";old.password="";aoaSessionUntil=millis()+AOA_SESSION_MS;aoaServer.sendHeader("Cache-Control","no-store");aoaServer.send(200,"text/html",aoaPage(F("<p class='ok'>Credential updated.</p><a class='btn' href='/manage'>Back to credentials</a>")));
}
void handleAOADelete(){
  if(!aoaIsAdmin()){aoaServer.send(403,"text/plain","Master PIN required");return;}if(!loadVaultAccounts()&&(vaultFileInvalid||SD_MMC.exists(VAULT_FILE))){aoaServer.send(500,"text/plain","Vault invalid");return;}
  int i=aoaAccountIndex();if(i<0){aoaServer.send(404,"text/plain","Not found");return;}VaultAccount old=vaultAccounts[i];
  for(int n=i;n<(int)vaultAccountCount-1;n++)vaultAccounts[n]=vaultAccounts[n+1];vaultAccountCount--;vaultAccounts[vaultAccountCount].site="";vaultAccounts[vaultAccountCount].user="";vaultAccounts[vaultAccountCount].password="";
  if(!saveAllAccounts()){for(int n=vaultAccountCount;n>i;n--)vaultAccounts[n]=vaultAccounts[n-1];vaultAccounts[i]=old;vaultAccountCount++;old.site="";old.user="";old.password="";aoaServer.send(500,"text/html",aoaPage(F("<p class='err'>Delete failed; original retained.</p><a href='/manage'>Back</a>")));return;}
  old.site="";old.user="";old.password="";aoaSessionUntil=millis()+AOA_SESSION_MS;aoaServer.sendHeader("Cache-Control","no-store");aoaServer.send(200,"text/html",aoaPage(F("<p class='ok'>Credential deleted.</p><a class='btn' href='/manage'>Back to credentials</a>")));
}
void handleAOAPing(){if(aoaClientAuthenticated()){lastActivity=millis();aoaServer.sendHeader("Cache-Control","no-store");aoaServer.send(204,"text/plain","");}else aoaServer.send(401,"text/plain","Session expired");}
void handleAOAClockPage() {
  lastActivity = millis();
  if (!aoaIsAdmin()) { aoaServer.send(403, "text/plain", "Master PIN required"); return; }
  String b = F("<p class='note'>Set the vault clock from this phone. The date and time are taken from your phone and can be adjusted before syncing.</p><label>Phone date and time</label><input id='phoneTime' type='datetime-local' step='1'><button class='wide' type='button' onclick='syncClock()'>Sync clock to device</button><p id='result' class='note'>Device time zone: India Standard Time (IST).</p><a class='btn secondary wide' href='/'>Back</a><script>const el=document.getElementById('phoneTime');const d=new Date();const pad=n=>String(n).padStart(2,'0');el.value=d.getFullYear()+'-'+pad(d.getMonth()+1)+'-'+pad(d.getDate())+'T'+pad(d.getHours())+':'+pad(d.getMinutes())+':'+pad(d.getSeconds());async function syncClock(){const ms=Date.parse(el.value);const out=document.getElementById('result');if(!Number.isFinite(ms)){out.textContent='Please enter a valid date and time.';return;}out.textContent='Synchronizing...';try{const r=await fetch('/sync-clock',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'epoch='+Math.floor(ms/1000),cache:'no-store'});out.textContent=await r.text();}catch(e){out.textContent='Could not contact the vault. Check the hotspot connection.';}}</script>");
  aoaServer.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
  aoaServer.send(200, "text/html", aoaPage(b, "Sync device clock"));
}

void handleAOASyncClock() {
  lastActivity = millis();
  if (!aoaIsAdmin()) { aoaServer.send(403, "text/plain", "Master PIN required"); return; }
  if (!aoaServer.hasArg("epoch")) { aoaServer.send(400, "text/plain", "Missing phone time"); return; }
  String raw = aoaServer.arg("epoch");
  if (raw.length() != 10) { aoaServer.send(400, "text/plain", "Invalid timestamp"); return; }
  for (size_t i = 0; i < raw.length(); ++i) {
    if (raw[i] < '0' || raw[i] > '9') { aoaServer.send(400, "text/plain", "Invalid timestamp"); return; }
  }
  long long epoch = strtoll(raw.c_str(), nullptr, 10);
  if (epoch < 1704067200LL || epoch > 4102444799LL) {
    aoaServer.send(400, "text/plain", "Date is outside the supported range");
    return;
  }
  struct timeval tv;
  tv.tv_sec = (time_t)epoch;
  tv.tv_usec = 0;
  if (settimeofday(&tv, nullptr) != 0) {
    aoaServer.send(500, "text/plain", "Clock update failed");
    return;
  }
  deviceClockIsSet = true;
  lastHeaderClockRefresh = 0;
  aoaSessionUntil = millis() + AOA_SESSION_MS;
  aoaServer.sendHeader("Cache-Control", "no-store");
  aoaServer.send(200, "text/plain", "Clock synchronized successfully. Device time is now set to IST.");
}

void handleAOANotFound(){aoaServer.send(404,"text/plain","Not found");}
void startAOA(){
  if(aoaActive){currentScreen=AOA_QR_SCREEN;drawAOAQRScreen();setStatus("AOA hotspot already active",1800);return;}
  if(!vaultStorageReady){setStatus("Vault storage unavailable",2200);drawHomeScreen();return;}
  bool loaded=loadVaultAccounts();if(!loaded&&(vaultFileInvalid||SD_MMC.exists(VAULT_FILE))){setStatus("Vault storage unavailable",2200);drawHomeScreen();return;}
  generateAOAPassword();char digits[7];snprintf(digits,sizeof(digits),"%06lu",(unsigned long)(esp_random()%1000000UL));aoaTemporaryPIN=String(digits);memset(digits,0,sizeof(digits));
  WiFi.mode(WIFI_AP);WiFi.setSleep(false);
  if(!WiFi.softAP(AOA_SSID,AOA_AP_PASSWORD,6,false,2)){aoaTemporaryPIN="";memset(AOA_AP_PASSWORD,0,sizeof(AOA_AP_PASSWORD));WiFi.mode(WIFI_OFF);setStatus("AOA hotspot failed",2200);drawHomeScreen();return;}
  aoaAuthenticatedIP=IPAddress(0,0,0,0);aoaAccessLevel=0;aoaSessionUntil=0;aoaBadPinAttempts=0;aoaPinLockoutUntil=0;aoaServer.begin();aoaActive=true;lastActivity=millis();
  Serial.println("AOA started. Temporary PIN is displayed on the device, not logged to Serial.");Serial.printf("AOA SSID: %s\n",AOA_SSID);Serial.printf("AOA password: %s\n",AOA_AP_PASSWORD);Serial.printf("AOA URL: http://%s/\n",WiFi.softAPIP().toString().c_str());
  currentScreen=AOA_QR_SCREEN;drawAOAQRScreen();setStatus("Scan QR to join AOA Wi-Fi",3500);
}
void stopAOA(){
  if(!aoaActive)return;aoaServer.stop();WiFi.softAPdisconnect(true);WiFi.mode(WIFI_OFF);aoaActive=false;aoaAuthenticatedIP=IPAddress(0,0,0,0);aoaAccessLevel=0;aoaSessionUntil=0;aoaBadPinAttempts=0;aoaPinLockoutUntil=0;aoaTemporaryPIN="";memset(AOA_AP_PASSWORD,0,sizeof(AOA_AP_PASSWORD));Serial.println("AOA stopped; temporary PIN and sessions cleared.");
}
void serviceAOA(){if(aoaActive)aoaServer.handleClient();}

// =================================================
// AOA WI-FI QR SCREEN
// QR payload follows the standard Wi-Fi QR format. Scanning it lets a phone
// offer to join the WPA2 hotspot without manually typing the password.
// =================================================

void drawAOAQRScreen() {
  drawHeader("AOA WI-FI CONNECT");
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, BG);
  lcd.setTextSize(1);
  lcd.drawString("Scan this QR to connect", 120, 52);

  String wifiQR = String("WIFI:T:WPA;S:") + AOA_SSID + ";P:" + AOA_AP_PASSWORD + ";;";
  QRCode qr;
  uint8_t qrBuffer[200];
  qrcode_initText(&qr, qrBuffer, 4, ECC_LOW, wifiQR.c_str());

  // Version 4 is 33 x 33 modules. Four-module quiet zone on each side.
  const int moduleSize = 4;
  const int quiet = 4 * moduleSize;
  const int qrPixels = qr.size * moduleSize;
  const int totalPixels = qrPixels + 2 * quiet;
  const int left = (240 - totalPixels) / 2;
  const int top = 61;
  lcd.fillRect(left, top, totalPixels, totalPixels, WHITE);
  for (uint8_t yy = 0; yy < qr.size; yy++) {
    for (uint8_t xx = 0; xx < qr.size; xx++) {
      if (qrcode_getModule(&qr, xx, yy)) {
        lcd.fillRect(left + quiet + xx * moduleSize,
                     top + quiet + yy * moduleSize,
                     moduleSize, moduleSize, BG);
      }
    }
  }

  lcd.setTextColor(CYAN, BG);
  lcd.setTextSize(1);
  lcd.drawString("TEMP PIN: " + aoaTemporaryPIN, 120, 246);
  lcd.setTextColor(MUTED, BG);
  lcd.drawString("Open http://192.168.4.1", 120, 262);
  drawButton(12, 274, 102, 36, "BACK", PANEL);
  drawButton(126, 274, 102, 36, "STOP AOA", lcd.color565(120, 35, 40));
}

void handleAOAQRScreenTouch(uint16_t x, uint16_t y) {
  if (y >= 270 && y <= 315 && x >= 126) {
    stopAOA();
    currentScreen = HOME_SCREEN;
    setStatus("AOA hotspot stopped", 1800);
    drawHomeScreen();
    return;
  }
  if (y >= 270 && y <= 315 && x <= 114) {
    currentScreen = HOME_SCREEN;
    lastActivity = millis();
    drawHomeScreen();
    return;
  }
}

// =================================================
// TEMPORARY HOME SCREEN
// =================================================

// Full-width home-screen brand title.
void drawVaultBrand() {
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, BG);
  lcd.setTextSize(2);
  lcd.drawString("Hardware Vault", 120, 67);
}

void drawHomeIcon(uint8_t type, int cx, int cy) {
  const uint16_t ink = CYAN;
  if (type == 0) { // My Accounts: folder / records
    lcd.drawRoundRect(cx - 19, cy - 12, 38, 27, 4, ink);
    lcd.drawFastHLine(cx - 17, cy - 5, 34, ink);
    lcd.drawLine(cx - 12, cy - 16, cx + 2, cy - 16, ink);
    lcd.drawLine(cx - 12, cy - 16, cx - 8, cy - 12, ink);
    lcd.drawFastHLine(cx - 10, cy + 2, 20, ink);
  } else if (type == 1) { // Add Account: plus
    lcd.drawCircle(cx, cy, 18, ink);
    lcd.fillRoundRect(cx - 3, cy - 12, 6, 24, 2, ink);
    lcd.fillRoundRect(cx - 12, cy - 3, 24, 6, 2, ink);
  } else if (type == 2) { // Generate: spark / key
    lcd.drawCircle(cx - 5, cy, 9, ink);
    lcd.drawCircle(cx - 5, cy, 3, ink);
    lcd.drawFastHLine(cx + 4, cy, 20, ink);
    lcd.drawFastVLine(cx + 13, cy, 8, ink);
    lcd.drawFastVLine(cx + 20, cy, 5, ink);
    lcd.drawLine(cx + 7, cy - 11, cx + 13, cy - 17, ink);
    lcd.drawLine(cx + 13, cy - 17, cx + 19, cy - 11, ink);
    lcd.drawLine(cx + 19, cy - 11, cx + 13, cy - 5, ink);
    lcd.drawLine(cx + 13, cy - 5, cx + 7, cy - 11, ink);
  } else { // Settings: gear-like control
    lcd.drawCircle(cx, cy, 15, ink);
    lcd.drawCircle(cx, cy, 6, ink);
    for (int a = 0; a < 8; ++a) {
      float angle = a * 0.785398f;
      int x1 = cx + (int)(16 * cosf(angle));
      int y1 = cy + (int)(16 * sinf(angle));
      int x2 = cx + (int)(21 * cosf(angle));
      int y2 = cy + (int)(21 * sinf(angle));
      lcd.drawLine(x1, y1, x2, y2, ink);
    }
  }
}

void drawHomeTile(int x, int y, const char *label, uint8_t iconType) {
  lcd.fillRoundRect(x, y, 88, 82, 9, PANEL);
  lcd.drawRoundRect(x, y, 88, 82, 9, BORDER);
  drawHomeIcon(iconType, x + 44, y + 29);
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, PANEL);
  lcd.setTextSize(1);
  lcd.drawString(label, x + 44, y + 66);
}


void setScreenBrightness(uint8_t brightness) {
  // GPIO45 is wired directly to the TFT backlight control on this board.
  // LovyanGFX setBrightness() has no configured backlight pin here, so use
  // ESP32 LEDC PWM through Arduino's analogWrite() instead.
  screenBrightness = brightness;
  analogWrite(TFT_BL, screenBrightness);
}

void drawQuickSettingsDrawer() {
  // Draw over the home screen without changing the current screen.
  lcd.fillRoundRect(6, 7, 228, 158, 10, PANEL);
  lcd.drawRoundRect(6, 7, 228, 158, 10, BORDER);
  lcd.fillRoundRect(105, 13, 30, 3, 2, MUTED);

  const uint16_t onFill = lcd.color565(0, 105, 85);
  const uint16_t offFill = lcd.color565(48, 61, 78);
  // Keep each indicator independent: BT follows BLE HID, Wi-Fi follows AOA only.
  const uint16_t btFill = bleKeyboardStarted ? onFill : offFill;
  const uint16_t wifiFill = aoaActive ? onFill : offFill;

  // Three compact icon-only controls in one row. Only active controls are green.
  const int tileY = 25, tileW = 58, tileH = 42;
  const int btX = 23, wifiX = 91, powerX = 159;
  lcd.fillRoundRect(btX, tileY, tileW, tileH, 7, btFill);
  lcd.drawRoundRect(btX, tileY, tileW, tileH, 7, BORDER);
  lcd.fillRoundRect(wifiX, tileY, tileW, tileH, 7, wifiFill);
  lcd.drawRoundRect(wifiX, tileY, tileW, tileH, 7, BORDER);
  const uint16_t powerFill = powerOffConfirm
    ? lcd.color565(150, 35, 42)
    : offFill;
  lcd.fillRoundRect(powerX, tileY, tileW, tileH, 7, powerFill);
  lcd.drawRoundRect(powerX, tileY, tileW, tileH, 7, BORDER);

  // Bluetooth rune.
  const int bx = btX + tileW / 2, by = tileY + tileH / 2;
  lcd.drawLine(bx, by - 14, bx, by + 14, WHITE);
  lcd.drawLine(bx, by - 14, bx + 10, by - 5, WHITE);
  lcd.drawLine(bx + 10, by - 5, bx - 8, by + 9, WHITE);
  lcd.drawLine(bx - 8, by - 8, bx + 10, by + 5, WHITE);
  lcd.drawLine(bx + 10, by + 5, bx, by + 14, WHITE);

  // Wi-Fi arcs and signal dot.
  const int wx = wifiX + tileW / 2, wy = tileY + 27;
  lcd.drawArc(wx, wy, 17, 17, 225, 315, WHITE);
  lcd.drawArc(wx, wy, 11, 11, 225, 315, WHITE);
  lcd.drawArc(wx, wy, 5, 5, 225, 315, WHITE);
  lcd.fillCircle(wx, wy, 2, WHITE);

  // Power symbol: complete circular outline with a clean top opening.
  const int px = powerX + tileW / 2, py = tileY + tileH / 2 + 2;
  lcd.drawCircle(px, py, 12, WHITE);
  lcd.fillRect(px - 4, py - 15, 9, 7, powerFill);
  lcd.drawFastVLine(px, py - 16, 16, WHITE);

  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, PANEL);
  lcd.setTextSize(1);
  lcd.drawString("SCREEN BRIGHTNESS", 120, 82);
  lcd.fillRoundRect(24, 101, 192, 9, 4, BG);
  int knobX = 28 + ((int)screenBrightness * 184) / 255;
  lcd.fillRoundRect(24, 101, knobX - 24, 9, 4, CYAN);
  lcd.fillCircle(knobX, 105, 7, WHITE);
  lcd.drawCircle(knobX, 105, 7, CYAN);
  drawBatteryIndicator();
}

void handleQuickSettingsTouch(uint16_t x, uint16_t y) {
  quickDrawerOpenedAt = millis();
  if (y >= 25 && y <= 67) {
    if (x >= 18 && x <= 85) {
      if (bleKeyboardStarted) {
        bleKeyboard.end();
        bleKeyboardStarted = false;
        setStatus("Bluetooth turned off", 1800);
      } else {
        bleKeyboard.begin();
        bleKeyboardStarted = true;
        setStatus("Bluetooth on - pair your phone", 2200);
      }
      drawQuickSettingsDrawer();
      return;
    }
    if (x >= 88 && x <= 153) {
      if (aoaActive) {
        stopAOA();
        currentScreen = HOME_SCREEN;
        quickDrawerOpen = true;
        drawQuickSettingsDrawer();
      } else {
        quickDrawerOpen = false;
        startAOA(); // Starts the hotspot and opens the QR/PIN screen.
      }
      return;
    }
  }

  if (x >= 156 && x <= 220 && y >= 25 && y <= 67) {
    if (!powerOffConfirm) {
      // First tap arms shutdown and highlights the power tile red.
      powerOffConfirm = true;
      drawQuickSettingsDrawer();
    } else {
      // Second tap confirms and enters deep sleep.
      quickDrawerOpen = false;
      quickSliderDragging = false;
      enterVaultDeepSleep();
    }
    return;
  }

  if (y >= 94 && y <= 119) {
    quickSliderDragging = true;
    int clampedX = constrain((int)x, 28, 212);
    setScreenBrightness((uint8_t)map(clampedX, 28, 212, 0, 255));
    drawQuickSettingsDrawer();
    return;
  }

  if (y > 164 || y < 15) {
    quickDrawerOpen = false;
    quickSliderDragging = false;
    powerOffConfirm = false;
    drawHomeScreen();
  }
}

void drawHomeScreen() {
  drawHeader("HOME");
  drawVaultBrand();

  // Four square-style touch tiles in a balanced 2 x 2 layout.
  drawHomeTile(20, 91, "MY ACCOUNTS", 0);
  drawHomeTile(132, 91, "ADD ACCOUNT", 1);
  drawHomeTile(20, 181, "GENERATE", 2);
  drawHomeTile(132, 181, "SETTINGS", 3);

  lcd.setTextDatum(middle_center);
  lcd.setTextColor(MUTED, BG);
  lcd.setTextSize(1);
  lcd.drawString(aoaActive ? "AOA hotspot active" : (vaultStorageReady ? "Encrypted storage ready" : "Storage unavailable"), 120, 280);
  if (bleKeyboardStarted) lcd.drawString(bleKeyboard.isConnected() ? "Bluetooth connected" : "Bluetooth on - pair your phone", 120, 296);
}



bool initVaultConfig() {
  Preferences p;
  if (!p.begin("vaultcfg", false)) return false;
  String stored = p.getString("pin", "");
  if (stored.length() == 4) vaultPIN = stored;
  else {
    vaultPIN = DEFAULT_DEV_PIN;
    if (p.putString("pin", vaultPIN) != vaultPIN.length()) { p.end(); return false; }
  }
  p.end();
  Serial.printf("PIN config: %s; stored length=%u digits\\n", vaultPIN.length() == 4 ? "loaded" : "invalid", (unsigned)vaultPIN.length());
  return true;
}
bool verifyVaultPIN(const String &candidate) {
  return vaultConfigReady && candidate.length() == 4 && candidate == vaultPIN;
}
bool saveVaultPIN(const String &candidate) {
  if (candidate.length() != 4) return false;
  Preferences p;
  if (!p.begin("vaultcfg", false)) return false;
  size_t n = p.putString("pin", candidate);
  p.end();
  if (n == 0) {
    Serial.println("PIN config: NVS write failed.");
    return false;
  }
  vaultPIN = candidate;
  Serial.printf("PIN config: updated in NVS (%u digits).\\n", (unsigned)candidate.length());
  return true;
}
void drawSettingsTile(int x, int y, const char *label, uint8_t iconType, uint16_t fill) {
  const uint16_t ink = CYAN;
  lcd.fillRoundRect(x, y, 96, 74, 9, fill);
  lcd.drawRoundRect(x, y, 96, 74, 9, BORDER);
  const int cx = x + 48, cy = y + 25;

  if (iconType == 0) { // PIN / shield
    lcd.drawLine(cx, cy - 17, cx + 14, cy - 11, ink);
    lcd.drawLine(cx + 14, cy - 11, cx + 12, cy + 5, ink);
    lcd.drawLine(cx + 12, cy + 5, cx, cy + 16, ink);
    lcd.drawLine(cx, cy + 16, cx - 12, cy + 5, ink);
    lcd.drawLine(cx - 12, cy + 5, cx - 14, cy - 11, ink);
    lcd.drawLine(cx - 14, cy - 11, cx, cy - 17, ink);
    lcd.drawCircle(cx, cy, 3, ink);
  } else if (iconType == 1) { // System details / info
    lcd.drawCircle(cx, cy, 16, ink);
    lcd.fillCircle(cx, cy - 8, 2, ink);
    lcd.drawFastVLine(cx, cy - 2, 13, ink);
  } else if (iconType == 2) { // Bluetooth
    lcd.drawLine(cx, cy - 17, cx, cy + 17, ink);
    lcd.drawLine(cx, cy - 17, cx + 12, cy - 6, ink);
    lcd.drawLine(cx + 12, cy - 6, cx - 10, cy + 10, ink);
    lcd.drawLine(cx - 10, cy - 10, cx + 12, cy + 6, ink);
    lcd.drawLine(cx + 12, cy + 6, cx, cy + 17, ink);
  } else if (iconType == 3) { // Wi-Fi / AOA
    lcd.drawArc(cx, cy + 9, 17, 17, 225, 315, ink);
    lcd.drawArc(cx, cy + 9, 11, 11, 225, 315, ink);
    lcd.drawArc(cx, cy + 9, 5, 5, 225, 315, ink);
    lcd.fillCircle(cx, cy + 9, 2, ink);
  } else if (iconType == 4) { // Lock
    lcd.drawRoundRect(cx - 13, cy - 1, 26, 19, 4, ink);
    lcd.drawArc(cx, cy - 2, 9, 9, 180, 360, ink);
    lcd.fillCircle(cx, cy + 7, 2, ink);
  } else { // Back
    lcd.drawFastHLine(cx - 15, cy, 27, ink);
    lcd.drawLine(cx - 15, cy, cx - 5, cy - 10, ink);
    lcd.drawLine(cx - 15, cy, cx - 5, cy + 10, ink);
  }

  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, fill);
  lcd.setTextSize(1);
  lcd.drawString(label, cx, y + 58);
}

void drawSettingsScreen() {
  drawHeader("SETTINGS");
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, BG);
  lcd.setTextSize(2);
  lcd.drawString("SETTINGS", 120, 22);

  const uint16_t activeFill = lcd.color565(0, 105, 85);
  const uint16_t lockFill = lcd.color565(75, 38, 45);
  drawSettingsTile(16, 45, "CHANGE PIN", 0, PANEL);
  drawSettingsTile(128, 45, "SYSTEM INFO", 1, PANEL);
  drawSettingsTile(16, 127, bleKeyboardStarted ? "BT ON" : "BLUETOOTH", 2, bleKeyboardStarted ? activeFill : PANEL);
  drawSettingsTile(128, 127, aoaActive ? "AOA ON" : "AOA / WIFI", 3, aoaActive ? activeFill : PANEL);
  drawSettingsTile(16, 209, "LOCK VAULT", 4, lockFill);
  drawSettingsTile(128, 209, "BACK", 5, PANEL);
}
void drawChangePINScreen() {
  drawHeader("CHANGE PIN");
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, BG);
  lcd.setTextSize(2);
  if (pinChangeStep == 0) {
    lcd.drawString("ENTER CURRENT PIN", 120, 57);
  } else if (pinChangeStep == 1) {
    lcd.drawString("ENTER NEW 4-DIGIT", 120, 48);
    lcd.drawString("PIN", 120, 68);
  } else {
    lcd.drawString("CONFIRM NEW PIN", 120, 57);
  }

  String entered = pinChangeStep == 0 ? pinOldInput : (pinChangeStep == 1 ? pinNewInput : pinConfirmInput);
  String masked = "";
  for (size_t i = 0; i < 4; ++i) {
    if (i < entered.length()) masked += '*';
    else masked += '_';
  }
  if (entered.length() && pinPreviewUntil != 0 && (int32_t)(pinPreviewUntil - millis()) > 0) {
    masked.setCharAt(entered.length() - 1, entered[entered.length() - 1]);
  }

  const uint16_t inputFill = lcd.color565(18, 28, 42);
  lcd.fillRoundRect(20, 82, 200, 30, 5, inputFill);
  lcd.drawRoundRect(20, 82, 200, 30, 5, CYAN);
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, inputFill);
  lcd.setTextSize(2);
  lcd.drawString(masked, 120, 97);

  const char *keys[4][3]={{"1","2","3"},{"4","5","6"},{"7","8","9"},{"C","0","<"}};
  int xs[3]={20,92,164}, ys[4]={119,154,189,224};
  for(int r=0;r<4;r++) for(int c=0;c<3;c++) drawButton(xs[c],ys[r],56,29,keys[r][c],PANEL,WHITE);

  // Large icon-only actions: cancel on the left, continue/save on the right.
  const uint16_t cancelFill = lcd.color565(105, 35, 45);
  const uint16_t nextFill = lcd.color565(0, 105, 125);
  lcd.fillRoundRect(20, 265, 92, 36, 7, cancelFill);
  lcd.drawRoundRect(20, 265, 92, 36, 7, BORDER);
  lcd.drawLine(56, 275, 76, 291, WHITE);
  lcd.drawLine(76, 275, 56, 291, WHITE);

  lcd.fillRoundRect(128, 265, 92, 36, 7, nextFill);
  lcd.drawRoundRect(128, 265, 92, 36, 7, BORDER);
  lcd.drawLine(150, 283, 177, 283, WHITE);
  lcd.fillTriangle(177, 275, 190, 283, 177, 291, WHITE);

  if(settingsMessage.length()) {
    lcd.setTextDatum(middle_center);
    lcd.setTextSize(1);
    lcd.setTextColor(RED, BG);
    lcd.drawString(settingsMessage, 120, 114);
  }
}
void drawSystemInfoScreen() {
  drawHeader("SYSTEM DETAILS");
  const uint16_t card = PANEL;
  const uint16_t accent = CYAN;
  const uint16_t dim = MUTED;
  char line[72];

  // Compact information rows. SD card occupies the previously unused top row.
  auto infoRow = [&](int y, const char *label, const char *value, uint8_t iconType) {
    lcd.fillRoundRect(10, y, 220, 34, 5, card);
    lcd.drawRoundRect(10, y, 220, 34, 5, BORDER);
    if (iconType == 0) { // SD card
      lcd.drawRoundRect(18, y + 7, 17, 21, 2, accent);
      lcd.drawLine(21,y+11,21,y+16,accent);
      lcd.drawLine(25,y+11,25,y+16,accent);
      lcd.drawLine(29,y+11,29,y+16,accent);
      lcd.drawLine(21,y+21,32,y+21,accent);
    } else if (iconType == 1) { // SRAM chip
      lcd.drawRoundRect(18, y + 9, 18, 16, 2, accent);
      lcd.drawLine(22,y+13,32,y+13,accent);
      lcd.drawLine(22,y+17,32,y+17,accent);
      lcd.drawLine(22,y+21,28,y+21,accent);
    } else if (iconType == 2) { // RTC clock
      lcd.drawCircle(27, y + 17, 9, accent);
      lcd.drawLine(27,y+17,27,y+11,accent);
      lcd.drawLine(27,y+17,32,y+19,accent);
    } else { // Flash storage
      lcd.drawRoundRect(18, y + 9, 18, 16, 2, accent);
      lcd.drawLine(21,y+13,32,y+13,accent);
      lcd.drawLine(21,y+17,32,y+17,accent);
      lcd.drawLine(21,y+21,28,y+21,accent);
    }
    lcd.setTextDatum(middle_left);
    lcd.setTextColor(WHITE, card);
    lcd.setTextSize(1);
    lcd.drawString(label, 44, y + 11);
    lcd.setTextColor(dim, card);
    lcd.drawString(value, 44, y + 24);
  };

  if (vaultStorageReady) {
    const uint64_t sdCardBytes = SD_MMC.cardSize();
    const uint64_t sdTotalBytes = SD_MMC.totalBytes();
    const uint64_t sdUsedBytes = SD_MMC.usedBytes();
    const uint64_t sdFreeBytes = sdTotalBytes > sdUsedBytes ? sdTotalBytes - sdUsedBytes : 0;
    snprintf(line, sizeof(line), "Card %llu GB | Free %llu MB",
             (unsigned long long)(sdCardBytes / 1073741824ULL),
             (unsigned long long)(sdFreeBytes / 1048576ULL));
  } else {
    snprintf(line, sizeof(line), "Not mounted / not detected");
  }
  infoRow(43, "SD CARD", line, 0);

  const uint32_t sramTotal = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
  const uint32_t sramFree = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  snprintf(line, sizeof(line), "Free %lu KB / Total %lu KB",
           (unsigned long)(sramFree/1024), (unsigned long)(sramTotal/1024));
  infoRow(80, "SRAM - internal", line, 1);

#ifdef MALLOC_CAP_RTCRAM
  const uint32_t rtcTotal = heap_caps_get_total_size(MALLOC_CAP_RTCRAM);
  const uint32_t rtcFree = heap_caps_get_free_size(MALLOC_CAP_RTCRAM);
  snprintf(line, sizeof(line), "Free %lu KB / Total %lu KB",
           (unsigned long)(rtcFree/1024), (unsigned long)(rtcTotal/1024));
  if (rtcTotal == 0) snprintf(line, sizeof(line), "Not exposed by this core");
#else
  snprintf(line, sizeof(line), "Not exposed by this core");
#endif
  infoRow(117, "RTC SRAM", line, 2);

  const uint32_t flashTotal = ESP.getFlashChipSize();
  const uint32_t otaFree = ESP.getFreeSketchSpace();
  snprintf(line, sizeof(line), "Chip %lu MB | OTA free %lu KB",
           (unsigned long)(flashTotal/1048576), (unsigned long)(otaFree/1024));
  infoRow(154, "External SPI Flash", line, 3);

  bool credentialsOk = vaultStorageReady && loadVaultAccounts();
  lcd.fillRoundRect(10, 199, 220, 55, 6, card);
  lcd.drawRoundRect(10, 199, 220, 55, 6, BORDER);
  // Key icon and count only; omit the descriptive label.
  lcd.drawCircle(91, 226, 10, accent);
  lcd.drawCircle(91, 226, 4, accent);
  lcd.drawLine(101,226,121,226,accent);
  lcd.drawLine(114,226,114,231,accent);
  lcd.drawLine(120,226,120,230,accent);
  lcd.setTextDatum(middle_left);
  lcd.setTextColor(credentialsOk ? accent : RED, card);
  lcd.setTextSize(3);
  snprintf(line, sizeof(line), "%u", credentialsOk ? vaultAccountCount : 0);
  lcd.drawString(credentialsOk ? line : "--", 137, 226);

  // Icon-only back control.
  lcd.fillRoundRect(99, 270, 42, 38, 7, PANEL);
  lcd.drawRoundRect(99, 270, 42, 38, 7, BORDER);
  lcd.drawLine(126,289,112,289,WHITE);
  lcd.drawLine(112,289,119,282,WHITE);
  lcd.drawLine(112,289,119,296,WHITE);
}

void handleSettingsTouch(uint16_t x, uint16_t y) {
  if (x >= 16 && x <= 112 && y >= 45 && y <= 119) {
    pinOldInput = ""; pinNewInput = ""; pinConfirmInput = "";
    pinChangeStep = 0; pinPreviewUntil = 0; settingsMessage = "";
    currentScreen = CHANGE_PIN_SCREEN; lastActivity = millis();
    drawChangePINScreen(); return;
  }
  if (x >= 128 && x <= 224 && y >= 45 && y <= 119) {
    currentScreen = SYSTEM_INFO_SCREEN; lastActivity = millis();
    drawSystemInfoScreen(); return;
  }
  if (x >= 16 && x <= 112 && y >= 127 && y <= 201) {
    if (bleKeyboardStarted) {
      bleKeyboard.end(); bleKeyboardStarted = false;
      setStatus("Bluetooth turned off", 2000);
      Serial.println("BLE HID stopped from Settings.");
    } else {
      bleKeyboard.begin(); bleKeyboardStarted = true;
      setStatus("Bluetooth on - pair your phone", 2200);
      Serial.println("BLE HID started from Settings.");
    }
    lastActivity = millis(); drawSettingsScreen(); return;
  }
  if (x >= 128 && x <= 224 && y >= 127 && y <= 201) {
    if (aoaActive) {
      stopAOA();
      currentScreen = SETTINGS_SCREEN;
      drawSettingsScreen();
    } else {
      startAOA(); // Starts hotspot and opens the AOA QR/PIN screen.
    }
    lastActivity = millis(); return;
  }
  if (x >= 16 && x <= 112 && y >= 209 && y <= 283) {
    lockVault(); return;
  }
  if (x >= 128 && x <= 224 && y >= 209 && y <= 283) {
    currentScreen = HOME_SCREEN; lastActivity = millis();
    drawHomeScreen(); return;
  }
}

void handleChangePINTouch(uint16_t x,uint16_t y) {
  // Cancel (X) returns to Settings without changing the stored PIN.
  if (y >= 265 && y <= 301 && x >= 20 && x <= 112) {
    pinOldInput = ""; pinNewInput = ""; pinConfirmInput = "";
    pinChangeStep = 0; pinPreviewUntil = 0; settingsMessage = "";
    currentScreen = SETTINGS_SCREEN;
    lastActivity = millis();
    drawSettingsScreen();
    return;
  }

  String *v=pinChangeStep==0?&pinOldInput:(pinChangeStep==1?&pinNewInput:&pinConfirmInput);
  int col=x<76?0:(x<148?1:(x<=220?2:-1));
  int row=y<149?0:(y<184?1:(y<219?2:(y<254?3:-1)));
  if(col>=0&&row>=0){
    bool digitAdded = false;
    if(row<3){const char d[3][3]={{'1','2','3'},{'4','5','6'},{'7','8','9'}};if(v->length()<4){*v+=d[row][col];digitAdded=true;}}
    else if(col==0){*v="";pinPreviewUntil=0;}
    else if(col==1&&v->length()<4){*v+='0';digitAdded=true;}
    else if(col==2&&v->length()){v->remove(v->length()-1);pinPreviewUntil=0;}
    if(digitAdded)pinPreviewUntil=millis()+PIN_PREVIEW_MS;
    settingsMessage = "";
    drawChangePINScreen();return;
  }

  // Continue (▶) validates the current step or saves the confirmed PIN.
  if(y>=265&&y<=301&&x>=128&&x<=220){
    pinPreviewUntil=0;
    if(v->length()!=4)settingsMessage="Enter exactly 4 digits";
    else if(pinChangeStep==0){if(!verifyVaultPIN(pinOldInput))settingsMessage="Current PIN is incorrect";else{pinChangeStep=1;settingsMessage="";}}
    else if(pinChangeStep==1){pinChangeStep=2;settingsMessage="";}
    else if(pinNewInput!=pinConfirmInput){pinChangeStep=1;pinConfirmInput="";settingsMessage="PINs do not match";}
    else if(saveVaultPIN(pinNewInput)){pinOldInput="";pinNewInput="";pinConfirmInput="";pinChangeStep=0;currentScreen=SETTINGS_SCREEN;drawSettingsScreen();setStatus("PIN updated",2000);return;}
    else settingsMessage="Could not save PIN";
    drawChangePINScreen();
  }
}

void handleSystemInfoTouch(uint16_t x,uint16_t y) {
  if (x >= 95 && x <= 145 && y >= 267 && y <= 311) {
    currentScreen = SETTINGS_SCREEN;
    drawSettingsScreen();
  }
}












static void secureClearGeneratedPassword() {
  volatile char *p = generatedPassword;
  for (size_t i = 0; i < sizeof(generatedPassword); ++i) p[i] = 0;
  generatedPasswordReady = false;
}
static uint32_t secureRandomBelow(uint32_t upperExclusive) {
  const uint32_t threshold = (uint32_t)(-upperExclusive) % upperExclusive;
  uint32_t value;
  do { value = esp_random(); } while (value < threshold);
  return value % upperExclusive;
}
static void generateSecurePassword() {
  // Define individual character sets
  static const char upper[]   = "ABCDEFGHJKLMNPQRSTUVWXYZ";
  static const char lower[]   = "abcdefghijkmnopqrstuvwxyz";
  static const char numbers[] = "23456789";
  static const char symbols[] = "!@#$%&*_-";
  static const char fullAlphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789!@#$%&*_-";
  
  const uint32_t upperLen = sizeof(upper) - 1;
  const uint32_t lowerLen = sizeof(lower) - 1;
  const uint32_t numLen   = sizeof(numbers) - 1;
  const uint32_t symLen   = sizeof(symbols) - 1;
  const uint32_t fullLen  = sizeof(fullAlphabet) - 1;

  secureClearGeneratedPassword();

  // 1. Guarantee at least one character from each required category
  generatedPassword[0] = upper[secureRandomBelow(upperLen)];
  generatedPassword[1] = lower[secureRandomBelow(lowerLen)];
  generatedPassword[2] = numbers[secureRandomBelow(numLen)];
  generatedPassword[3] = symbols[secureRandomBelow(symLen)];

  // 2. Fill the remaining 8 slots randomly from the full alphabet (total 12 chars)
  for (size_t i = 4; i < 12; ++i) {
    generatedPassword[i] = fullAlphabet[secureRandomBelow(fullLen)];
  }
  generatedPassword[12] = '\0';

  // 3. Shuffle the characters using a Fisher-Yates shuffle so the 
  // guaranteed types aren't always locked into the first 4 positions.
  for (size_t i = 12 - 1; i > 0; --i) {
    size_t j = secureRandomBelow(i + 1);
    char temp = generatedPassword[i];
    generatedPassword[i] = generatedPassword[j];
    generatedPassword[j] = temp;
  }

  generatedPasswordReady = true; generatedPasswordCustom = false;
}
static void generateCustomPassword() {
  static const char *sets[4] = {"ABCDEFGHJKLMNPQRSTUVWXYZ","abcdefghijkmnopqrstuvwxyz","23456789","!@#$%&*_-"};
  bool use[4] = {customUseUpper,customUseLower,customUseNumbers,customUseSymbols};
  size_t lens[4] = {24,25,8,9}; char alphabet[80]; size_t alen=0,count=0;
  secureClearGeneratedPassword();
  for(int s=0;s<4;++s) if(use[s]) { for(size_t j=0;j<lens[s];++j) alphabet[alen++]=sets[s][j]; generatedPassword[count++]=sets[s][secureRandomBelow(lens[s])]; }
  if(!count||customPasswordLength<count||customPasswordLength>32){setStatus("Select character types",1800);drawPasswordConfigScreen();return;}
  for(size_t i=count;i<customPasswordLength;++i)generatedPassword[i]=alphabet[secureRandomBelow(alen)];
  generatedPassword[customPasswordLength]='\0';
  for(size_t i=customPasswordLength-1;i>0;--i){size_t j=secureRandomBelow(i+1);char t=generatedPassword[i];generatedPassword[i]=generatedPassword[j];generatedPassword[j]=t;}
  memset(alphabet,0,sizeof(alphabet));generatedPasswordReady=true;generatedPasswordCustom=true;
}
static void openGeneratedPasswordSaveForm() {
  if (!generatedPasswordReady) { setStatus("Generate a password first", 1800); drawGenerateScreen(); return; }
  editSite = ""; editUser = ""; editPassword = String(generatedPassword);
  editField = 0; editingExistingAccount = false; passwordVisible = false;
  keyboardShift = false; keyboardSymbols = false;
  currentScreen = ADD_ACCOUNT_SCREEN; lastActivity = millis(); drawAddAccountScreen();
}
void drawPasswordModeScreen(){drawHeader("PASSWORD OPTIONS");lcd.setTextDatum(middle_center);lcd.setTextColor(MUTED,BG);lcd.setTextSize(1);lcd.drawString("Choose how to create your password",120,72);drawButton(20,105,200,52,"DEFAULT-12 CHAR",lcd.color565(0,105,70));drawButton(20,174,200,52,"CUSTOM",lcd.color565(0,105,125));drawButton(20,254,200,38,"BACK",PANEL);}
void handlePasswordModeTouch(uint16_t x,uint16_t y){if(x<20||x>220)return;if(y>=105&&y<=157){generateSecurePassword();currentScreen=GENERATE_SCREEN;lastActivity=millis();drawGenerateScreen();return;}if(y>=174&&y<=226){currentScreen=PASSWORD_CONFIG_SCREEN;lastActivity=millis();drawPasswordConfigScreen();return;}if(y>=254&&y<=292){currentScreen=HOME_SCREEN;lastActivity=millis();drawHomeScreen();return;}}
void drawPasswordConfigScreen(){drawHeader("CUSTOM PASSWORD");lcd.setTextDatum(middle_center);lcd.setTextColor(WHITE,BG);lcd.setTextSize(1);lcd.drawString("LENGTH",120,62);drawButton(24,75,54,34,"-",PANEL);lcd.setTextColor(CYAN,BG);lcd.setTextSize(2);lcd.drawString(String(customPasswordLength),120,92);drawButton(162,75,54,34,"+",PANEL);const char*labels[4]={"Uppercase A-Z","Lowercase a-z","Numbers 0-9","Symbols !@#$"};bool on[4]={customUseUpper,customUseLower,customUseNumbers,customUseSymbols};for(int i=0;i<4;++i){int y=119+i*34;lcd.fillRoundRect(14,y,212,29,5,PANEL);lcd.setTextDatum(middle_left);lcd.setTextColor(WHITE,PANEL);lcd.setTextSize(1);lcd.drawString(labels[i],22,y+15);drawButton(166,y+2,52,25,on[i]?"ON":"OFF",on[i]?lcd.color565(0,105,70):lcd.color565(100,40,40));}drawButton(12,264,132,38,"GENERATE",lcd.color565(0,105,70));drawButton(154,264,74,38,"BACK",PANEL);}
void handlePasswordConfigTouch(uint16_t x,uint16_t y){if(y>=75&&y<=109){if(x>=24&&x<=78&&customPasswordLength>4)customPasswordLength--;else if(x>=162&&x<=216&&customPasswordLength<32)customPasswordLength++;lastActivity=millis();drawPasswordConfigScreen();return;}if(y>=119&&y<=248&&x>=166&&x<=218){int row=(y-119)/34;bool*f[4]={&customUseUpper,&customUseLower,&customUseNumbers,&customUseSymbols};int active=(int)customUseUpper+(int)customUseLower+(int)customUseNumbers+(int)customUseSymbols;if(*f[row]&&active==1){setStatus("Keep at least one type ON",1800);drawPasswordConfigScreen();return;}*f[row]=!*f[row];lastActivity=millis();drawPasswordConfigScreen();return;}if(y>=264&&y<=302){if(x>=12&&x<=144){generateCustomPassword();if(generatedPasswordReady){currentScreen=GENERATE_SCREEN;lastActivity=millis();drawGenerateScreen();}return;}if(x>=154&&x<=228){currentScreen=PASSWORD_MODE_SCREEN;lastActivity=millis();drawPasswordModeScreen();return;}}}
// Small vector-only controls used by the password generator screens.
void drawPasswordIconButton(int x, int y, int w, int h, uint8_t type,
                            uint16_t fill, const char *caption = nullptr) {
  lcd.fillRoundRect(x, y, w, h, 6, fill);
  lcd.drawRoundRect(x, y, w, h, 6, BORDER);
  int cx = x + w / 2;
  int cy = y + (caption ? h / 2 - 7 : h / 2);
  uint16_t ink = WHITE;
  switch (type) {
    case 0: // default / sparkle
      lcd.drawLine(cx,cy-12,cx,cy+12,ink); lcd.drawLine(cx-12,cy,cx+12,cy,ink);
      lcd.drawLine(cx-8,cy-8,cx+8,cy+8,ink); lcd.drawLine(cx-8,cy+8,cx+8,cy-8,ink);
      lcd.fillCircle(cx,cy,3,fill); break;
    case 1: // custom sliders
      lcd.drawLine(cx-13,cy-8,cx+13,cy-8,ink); lcd.drawLine(cx-13,cy,cx+13,cy,ink);
      lcd.drawLine(cx-13,cy+8,cx+13,cy+8,ink);
      lcd.drawCircle(cx-5,cy-8,3,ink); lcd.drawCircle(cx+6,cy,3,ink); lcd.drawCircle(cx-1,cy+8,3,ink); break;
    case 2: // back
      lcd.drawLine(cx+11,cy,cx-10,cy,ink); lcd.drawLine(cx-10,cy,cx-1,cy-9,ink);
      lcd.drawLine(cx-10,cy,cx-1,cy+9,ink); break;
    case 3: // send / BLE
    case 7: // Bluetooth toggle
      lcd.drawLine(cx-5,cy-13,cx+7,cy-2,ink); lcd.drawLine(cx+7,cy-2,cx-5,cy+10,ink);
      lcd.drawLine(cx-5,cy-13,cx-5,cy+13,ink); lcd.drawLine(cx-5,cy+1,cx+7,cy+12,ink);
      lcd.drawLine(cx-5,cy+1,cx+7,cy-12,ink); break;
    case 4: // save
      lcd.drawRoundRect(cx-12,cy-12,24,24,2,ink); lcd.drawRect(cx-7,cy-12,14,8,ink);
      lcd.drawRect(cx-7,cy+2,14,10,ink); break;
    case 5: // regenerate
      lcd.drawCircle(cx,cy,10,ink); lcd.drawLine(cx+2,cy-13,cx+11,cy-11,ink);
      lcd.drawLine(cx+11,cy-11,cx+7,cy-3,ink); lcd.drawLine(cx-2,cy+13,cx-11,cy+11,ink);
      lcd.drawLine(cx-11,cy+11,cx-7,cy+3,ink); break;
    case 6: // cancel
    case 12: // off / cross
      lcd.drawLine(cx-10,cy-10,cx+10,cy+10,ink); lcd.drawLine(cx+10,cy-10,cx-10,cy+10,ink); break;
    case 8: // plus
      lcd.drawLine(cx-10,cy,cx+10,cy,ink); lcd.drawLine(cx,cy-10,cx,cy+10,ink); break;
    case 9: // minus
      lcd.drawLine(cx-10,cy,cx+10,cy,ink); break;
    case 10: // generate / dice
      lcd.drawRoundRect(cx-11,cy-11,22,22,4,ink);
      lcd.fillCircle(cx-5,cy-5,2,ink); lcd.fillCircle(cx+5,cy+5,2,ink);
      lcd.fillCircle(cx+5,cy-5,2,ink); lcd.fillCircle(cx-5,cy+5,2,ink); break;
    case 11: // enabled check
      lcd.drawLine(cx-11,cy,cx-3,cy+8,ink); lcd.drawLine(cx-3,cy+8,cx+12,cy-9,ink); break;
  }
  if (caption) {
    lcd.setTextDatum(middle_center); lcd.setTextColor(WHITE, fill); lcd.setTextSize(1);
    lcd.drawString(caption, cx, y + h - 12);
  }
}

void drawGenerateScreen() {
  drawHeader("GENERATE PASSWORD");
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(MUTED, BG); lcd.setTextSize(1);
  lcd.drawString(String(strlen(generatedPassword)) + " CHARACTER PASSWORD", 120, 48);
  lcd.fillRoundRect(10, 62, 220, 49, 6, PANEL);
  lcd.drawRoundRect(10, 62, 220, 49, 6, BORDER);
  lcd.setTextColor(WHITE, PANEL); lcd.setTextSize(2);
  lcd.drawString(generatedPasswordReady ? String(generatedPassword) : String("----------"), 120, 87);

  // Six icon-only actions: send, save, regenerate, Bluetooth, cancel and back.
  const uint16_t teal = lcd.color565(0,105,125);
  const uint16_t green = lcd.color565(0,105,70);
  const uint16_t red = lcd.color565(120,35,40);
  drawPasswordIconButton(12, 127, 66, 55, 3, teal);
  drawPasswordIconButton(87, 127, 66, 55, 4, green);
  drawPasswordIconButton(162,127, 66, 55, 5, PANEL);
  drawPasswordIconButton(12, 193, 66, 55, 7, bleKeyboardStarted ? green : PANEL);
  drawPasswordIconButton(87, 193, 66, 55, 6, red);
  drawPasswordIconButton(162,193, 66, 55, 2, PANEL);

  lcd.setTextDatum(middle_center);
  lcd.setTextColor(statusMessage.length() && (int32_t)(millis()-statusUntil)<0 ? GREEN : MUTED, BG);
  lcd.setTextSize(1);
  lcd.drawString(statusMessage.length() && (int32_t)(millis()-statusUntil)<0
                   ? statusMessage : "Send  Save  Refresh  Bluetooth  Cancel  Back", 120, 272);
}

void handleGenerateTouch(uint16_t x, uint16_t y) {
  if (y >= 127 && y <= 182) {
    if (x >= 12 && x <= 78) {
      if (!generatedPasswordReady) { setStatus("No password generated",1800); drawGenerateScreen(); return; }
      if (!bleKeyboardStarted) { setStatus("Turn Bluetooth on first",2200); drawGenerateScreen(); return; }
      if (!bleKeyboard.isConnected()) { setStatus("Pair Vault in phone Bluetooth",2600); drawGenerateScreen(); return; }
      bleKeyboard.print(String(generatedPassword));
      lastActivity=millis(); setStatus("Password sent over Bluetooth",1800); drawGenerateScreen(); return;
    }
    if (x >= 87 && x <= 153) { openGeneratedPasswordSaveForm(); return; }
    if (x >= 162 && x <= 228) {
      if (generatedPasswordCustom) generateCustomPassword(); else generateSecurePassword();
      lastActivity=millis(); drawGenerateScreen(); return;
    }
  }
  if (y >= 193 && y <= 248) {
    if (x >= 12 && x <= 78) {
      if (!bleKeyboardStarted) {
        bleKeyboard.begin(); bleKeyboardStarted=true;
        Serial.println("BLE HID keyboard started from Generate Password screen.");
        setStatus("Bluetooth on - pair your phone",2400);
      } else if (bleKeyboard.isConnected()) setStatus("Bluetooth connected",1800);
      else setStatus("Bluetooth on - pair your phone",2200);
      lastActivity=millis(); drawGenerateScreen(); return;
    }
    if (x >= 87 && x <= 153) {
      secureClearGeneratedPassword(); currentScreen=HOME_SCREEN;
      lastActivity=millis(); drawHomeScreen(); return;
    }
    if (x >= 162 && x <= 228) {
      currentScreen = generatedPasswordCustom ? PASSWORD_CONFIG_SCREEN : PASSWORD_MODE_SCREEN;
      lastActivity=millis();
      if (generatedPasswordCustom) drawPasswordConfigScreen(); else drawPasswordModeScreen();
      return;
    }
  }
}

void drawPasswordModeScreen() {
  drawHeader("PASSWORD OPTIONS");
  lcd.setTextDatum(middle_center); lcd.setTextColor(MUTED,BG); lcd.setTextSize(1);
  lcd.drawString("Select a password generation mode",120,54);
  drawPasswordIconButton(20, 75, 200, 76, 0, lcd.color565(0,105,70), "DEFAULT - 12 CHAR");
  drawPasswordIconButton(20, 164, 200, 76, 1, lcd.color565(0,105,125), "CUSTOM PASSWORD");
  drawPasswordIconButton(99, 263, 42, 40, 2, PANEL);
}

void handlePasswordModeTouch(uint16_t x,uint16_t y) {
  if (x >= 20 && x <= 220 && y >= 75 && y <= 151) {
    generateSecurePassword(); currentScreen=GENERATE_SCREEN; lastActivity=millis(); drawGenerateScreen(); return;
  }
  if (x >= 20 && x <= 220 && y >= 164 && y <= 240) {
    currentScreen=PASSWORD_CONFIG_SCREEN; lastActivity=millis(); drawPasswordConfigScreen(); return;
  }
  if (x >= 95 && x <= 145 && y >= 260 && y <= 307) {
    currentScreen=HOME_SCREEN; lastActivity=millis(); drawHomeScreen(); return;
  }
}

void drawPasswordConfigScreen() {
  drawHeader("CUSTOM PASSWORD");
  lcd.setTextDatum(middle_center); lcd.setTextColor(WHITE,BG); lcd.setTextSize(1);
  lcd.drawString("PASSWORD LENGTH",120,51);
  lcd.fillRoundRect(20,61,200,39,6,PANEL); lcd.drawRoundRect(20,61,200,39,6,BORDER);
  drawPasswordIconButton(25,66,34,29,9,PANEL);
  lcd.setTextColor(CYAN,PANEL); lcd.setTextSize(2); lcd.drawString(String(customPasswordLength),120,80);
  drawPasswordIconButton(181,66,34,29,8,PANEL);

  const char* labels[4]={"Uppercase A-Z","Lowercase a-z","Numbers 0-9","Symbols !@#$"};
  bool on[4]={customUseUpper,customUseLower,customUseNumbers,customUseSymbols};
  for(int i=0;i<4;++i) {
    int rowY=107+i*36;
    lcd.fillRoundRect(14,rowY,212,31,5,PANEL); lcd.drawRoundRect(14,rowY,212,31,5,BORDER);
    lcd.setTextDatum(middle_left); lcd.setTextColor(WHITE,PANEL); lcd.setTextSize(1);
    lcd.drawString(labels[i],24,rowY+16);
    drawPasswordIconButton(177,rowY+3,34,25,on[i]?11:12,on[i]?lcd.color565(0,105,70):lcd.color565(100,40,40));
  }
  drawPasswordIconButton(24,258,86,47,10,lcd.color565(0,105,70));
  drawPasswordIconButton(130,258,86,47,2,PANEL);
}

void handlePasswordConfigTouch(uint16_t x,uint16_t y) {
  if (y>=66&&y<=95) {
    if (x>=25&&x<=59&&customPasswordLength>4) customPasswordLength--;
    else if (x>=181&&x<=215&&customPasswordLength<32) customPasswordLength++;
    lastActivity=millis(); drawPasswordConfigScreen(); return;
  }
  if (y>=107&&y<=246&&x>=177&&x<=211) {
    int row=(y-107)/36;
    if(row<0||row>3)return;
    bool*f[4]={&customUseUpper,&customUseLower,&customUseNumbers,&customUseSymbols};
    int active=(int)customUseUpper+(int)customUseLower+(int)customUseNumbers+(int)customUseSymbols;
    if(*f[row]&&active==1){setStatus("Keep at least one type ON",1800);drawPasswordConfigScreen();return;}
    *f[row]=!*f[row];lastActivity=millis();drawPasswordConfigScreen();return;
  }
  if(y>=258&&y<=305) {
    if(x>=24&&x<=110) {
      generateCustomPassword();
      if(generatedPasswordReady){currentScreen=GENERATE_SCREEN;lastActivity=millis();drawGenerateScreen();}
      return;
    }
    if(x>=130&&x<=216) {
      currentScreen=PASSWORD_MODE_SCREEN;lastActivity=millis();drawPasswordModeScreen();return;
    }
  }
}


// TFT: ILI9341V, 240 x 320
#define TFT_SCLK 12
#define TFT_MOSI 11
#define TFT_MISO 13
#define TFT_CS   10
#define TFT_DC   46
#define TFT_BL   45

// FT6336G capacitive touchscreen
#define TOUCH_SDA  16
#define TOUCH_SCL  15
#define TOUCH_RST  18
#define TOUCH_INT  17
#define TOUCH_ADDR 0x38


#define BATTERY_ADC_PIN 9
#define BATTERY_VOLTAGE_MULTIPLIER 1.99f

float batteryVoltage = 0.0f;
int batteryPercentage = 0;

float readBatteryVoltage() {
  uint32_t total = 0;

  // Average 20 ADC readings
  for (int i = 0; i < 20; i++) {
    total += analogReadMilliVolts(BATTERY_ADC_PIN);
  }

  float adcVoltage = (total / 20.0f) / 1000.0f;

  return adcVoltage * BATTERY_VOLTAGE_MULTIPLIER;
}

// Approximate voltage-to-percentage conversion.
// Values are interpolated between the reference points.
int getBatteryPercentage(float voltage) {
  const float voltagePoints[] = {
    3.30f, 3.50f, 3.60f, 3.70f, 3.80f,
    3.90f, 4.00f, 4.10f, 4.20f
  };

  const int percentagePoints[] = {
    0, 10, 20, 35, 50, 65, 80, 90, 100
  };

  if (voltage <= voltagePoints[0]) return 0;
  if (voltage >= voltagePoints[8]) return 100;

  for (int i = 0; i < 8; i++) {
    if (voltage <= voltagePoints[i + 1]) {
      float fraction =
        (voltage - voltagePoints[i]) /
        (voltagePoints[i + 1] - voltagePoints[i]);

      return percentagePoints[i] +
        (int)((percentagePoints[i + 1] -
               percentagePoints[i]) * fraction + 0.5f);
    }
  }

  return 0;
}

void updateBatteryReading() {
  batteryVoltage = readBatteryVoltage();
  batteryPercentage = getBatteryPercentage(batteryVoltage);

  Serial.printf(
    "Battery: %.2f V | %d%%\n",
    batteryVoltage,
    batteryPercentage
  );
}

// BLE HID keyboard: sends credentials to the currently focused field on a paired device.
HijelHID_BLEKeyboard bleKeyboard;
bool bleKeyboardStarted = false;

static const char *DEFAULT_DEV_PIN = "1234";
String vaultPIN = DEFAULT_DEV_PIN;
bool vaultConfigReady = false;

// ----- Encrypted storage prototype -----
// Stage 5 supports multiple encrypted records; existing legacy record is migrated on save.
static const char *VAULT_FILE = "/vault.dat";
static const char *VAULT_TEMP = "/vault.tmp";
static const char *VAULT_BACKUP = "/vault.bak";
static const char *VAULT_REPAIR_BACKUP = "/vault.pre-repair.bak";
static const char *VAULT_REPAIR_TEMP = "/vault.repair.tmp";
static const char *VAULT_REPAIR_OLD = "/vault.repair.old";
static const uint8_t VAULT_MAGIC[4] = {'V', 'L', 'T', '2'};
static const size_t VAULT_KEY_SIZE = 32;
static const size_t VAULT_NONCE_SIZE = 12;
static const size_t VAULT_TAG_SIZE = 16;
static const size_t VAULT_HEADER_SIZE = 20;
static const size_t MAX_VAULT_PLAINTEXT = 2048;
static const uint8_t MAX_ACCOUNTS = 150;

struct VaultAccount {
  String site;
  String user;
  String password;
};
VaultAccount vaultAccounts[MAX_ACCOUNTS];
uint8_t vaultAccountCount = 0;
int selectedAccount = 0;
const uint8_t ACCOUNTS_PER_PAGE = 7;
uint8_t accountsPage = 0;
String editSite = "";
String editUser = "";
String editPassword = "";
char generatedPassword[33] = {0};
bool generatedPasswordReady = false;
bool generatedPasswordCustom = false;
uint8_t customPasswordLength = 12;
bool customUseUpper = true, customUseLower = true, customUseNumbers = true, customUseSymbols = true;
uint8_t editField = 0; // 0=site, 1=username, 2=password
bool keyboardShift = false;
bool keyboardSymbols = false;
bool editingExistingAccount = false;
bool passwordVisible = false;
// Briefly reveal only the newest character while typing in the password field.
uint32_t passwordPreviewUntil = 0;
const uint32_t PASSWORD_PREVIEW_MS = 900;
String serialLineBuffer = "";

uint8_t vaultKey[VAULT_KEY_SIZE];
bool vaultStorageReady = false;
bool accountLoaded = false;
// True when /vault.dat exists but its structure cannot be read as VLT2.
bool vaultFileInvalid = false;
String accountSite = "";
String accountUser = "";
String accountPassword = "";

const uint32_t AUTO_LOCK_MS = 180000;

// ----- Display configuration -----

class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ILI9341 panel;
  lgfx::Bus_SPI bus;

public:
  LGFX() {
    auto b = bus.config();

    b.spi_host = SPI2_HOST;
    b.spi_mode = 0;
    b.freq_write = 40000000;
    b.freq_read = 16000000;
    b.spi_3wire = false;
    b.use_lock = true;
    b.dma_channel = SPI_DMA_CH_AUTO;
    b.pin_sclk = TFT_SCLK;
    b.pin_mosi = TFT_MOSI;
    b.pin_miso = TFT_MISO;
    b.pin_dc = TFT_DC;

    bus.config(b);
    panel.setBus(&bus);

    auto p = panel.config();
    p.pin_cs = TFT_CS;
    p.pin_rst = -1;
    p.pin_busy = -1;
    p.memory_width = 240;
    p.memory_height = 320;
    p.panel_width = 240;
    p.panel_height = 320;
    p.offset_x = 0;
    p.offset_y = 0;
    p.offset_rotation = 0;
    p.dummy_read_pixel = 8;
    p.dummy_read_bits = 1;
    p.readable = true;
    p.invert = true;
    p.rgb_order = false;
    p.dlen_16bit = false;
    p.bus_shared = false;

    panel.config(p);
    setPanel(&panel);
  }
};

LGFX lcd;

// ----- Screens -----

enum Screen {
  PIN_SCREEN,
  HOME_SCREEN,
  MY_ACCOUNTS_SCREEN,
  ACCOUNT_DETAIL_SCREEN,
  ADD_ACCOUNT_SCREEN,
  DELETE_CONFIRM_SCREEN,
  AOA_QR_SCREEN,
  PASSWORD_MODE_SCREEN,
  PASSWORD_CONFIG_SCREEN,
  GENERATE_SCREEN,
  SETTINGS_SCREEN,
  CHANGE_PIN_SCREEN,
  SYSTEM_INFO_SCREEN
};

Screen currentScreen = PIN_SCREEN;

// Two-step confirmation prevents accidental shutdown from the lock screen.
bool powerOffConfirm = false;

// ----- AOA (Add Over Air) local web interface -----
static const char *AOA_SSID = "Athul's_Vault_Wifi";
static char AOA_AP_PASSWORD[17] = {0};

static void generateAOAPassword() {
  static const char alphabet[] =
    "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789";

  const size_t alphabetLength = sizeof(alphabet) - 1;
  uint8_t randomBytes[16];
  esp_fill_random(randomBytes, sizeof(randomBytes));

  for (size_t i = 0; i < sizeof(randomBytes); ++i) {
    AOA_AP_PASSWORD[i] = alphabet[randomBytes[i] % alphabetLength];
  }

  AOA_AP_PASSWORD[16] = '\0';
  memset(randomBytes, 0, sizeof(randomBytes));
}

WebServer aoaServer(80);
bool aoaActive = false;
IPAddress aoaAuthenticatedIP(0, 0, 0, 0);
uint32_t aoaSessionUntil = 0;
uint32_t aoaPinLockoutUntil = 0;
uint8_t aoaBadPinAttempts = 0;
uint8_t aoaAccessLevel = 0; // 1 temporary add-only, 2 master administrator
String aoaTemporaryPIN = "";
const uint32_t AOA_SESSION_MS = 5UL * 60UL * 1000UL;
const uint32_t AOA_LOCKOUT_MS = 30UL * 1000UL;

// Clock is set by a master-authenticated phone through the AOA hotspot.
bool deviceClockIsSet = false;
uint32_t lastHeaderClockRefresh = 0;

// ----- State -----

String enteredPIN = "";
uint8_t pinChangeStep = 0;
String pinOldInput = "", pinNewInput = "", pinConfirmInput = "";
uint32_t pinPreviewUntil = 0;
const uint32_t PIN_PREVIEW_MS = 900;
String settingsMessage = "";
String statusMessage = "";

uint32_t statusUntil = 0;
uint32_t lastActivity = 0;


bool touchAvailable = false;
bool touchDown = false;

// Home-screen pull-down Quick Settings drawer.
bool quickDrawerOpen = false;
uint32_t quickDrawerOpenedAt = 0;
const uint32_t QUICK_DRAWER_TIMEOUT_MS = 10000;
bool quickSwipeTracking = false;
bool quickSliderDragging = false;
uint16_t quickSwipeStartX = 0;
uint16_t quickSwipeStartY = 0;
bool quickSwipeTapPending = false;
uint8_t screenBrightness = 255;


// ----- Colours -----

uint16_t BG, PANEL, WHITE, MUTED;
uint16_t CYAN, RED, GREEN, BORDER;

// ----- Forward declarations -----

void drawPINScreen();
void drawHomeScreen();
void drawQuickSettingsDrawer();
void handleQuickSettingsTouch(uint16_t x, uint16_t y);
void setScreenBrightness(uint8_t brightness);
void drawSettingsScreen();
void drawChangePINScreen();
void drawSystemInfoScreen();
void handleSettingsTouch(uint16_t x, uint16_t y);
void handleChangePINTouch(uint16_t x, uint16_t y);
void handleSystemInfoTouch(uint16_t x, uint16_t y);
bool initVaultConfig();
bool verifyVaultPIN(const String &candidate);
bool saveVaultPIN(const String &candidate);
void drawAOAQRScreen();
void handleAOAQRScreenTouch(uint16_t x, uint16_t y);
void lockVault();
void setStatus(const char *message, uint32_t duration = 1800);
void unlockVault();
void drawAccountsScreen();
void drawAccountDetailScreen();
void pasteCredentialOverBLE(const String &credential, const char *label);
void drawAddAccountScreen();
void drawGenerateScreen();
void handleGenerateTouch(uint16_t x, uint16_t y);
void drawPasswordModeScreen();
void handlePasswordModeTouch(uint16_t x, uint16_t y);
void drawPasswordConfigScreen();
void handlePasswordConfigTouch(uint16_t x, uint16_t y);
static void generateCustomPassword();
void handleAddAccountTouch(uint16_t x, uint16_t y);
bool initVaultStorage();
bool saveDemoAccount();
bool loadVaultAccount();
bool loadVaultAccounts();
bool saveAllAccounts();
void processSerialEntry();
void startAOA();
void stopAOA();
void serviceAOA();
void handleAOARoot();
void handleAOALogin();
void handleAOAAdd();
void handleAOAPing();
void handleAOANotFound();
void handleAOAManage();
void handleAOAView();
void handleAOAEdit();
void handleAOAUpdate();
void handleAOADelete();
bool aoaClientAuthenticated();
bool aoaIsAdmin();
int aoaAccountIndex();
String aoaHtmlEscape(const String &value);
String aoaPage(const String &body, const String &title = "AOA - Vault");
bool validAOAField(const String &value, size_t maxLen);

// =================================================
// ENCRYPTED MICROSD STORAGE (LEGACY + MULTI-ACCOUNT FORMAT)
// =================================================

static void writeU32LE(uint8_t *p, uint32_t n) {
  p[0] = n & 0xFF;
  p[1] = (n >> 8) & 0xFF;
  p[2] = (n >> 16) & 0xFF;
  p[3] = (n >> 24) & 0xFF;
}

static uint32_t readU32LE(const uint8_t *p) {
  return (uint32_t)p[0] |
         ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

bool initVaultStorage() {
  // Board's confirmed SDIO pins: CLK 38, CMD 40, D0 39.
  SD_MMC.setPins(38, 40, 39);
  if (!SD_MMC.begin("/sdcard", true, false)) {
    Serial.println("Vault storage: microSD mount failed.");
    return false;
  }

  Preferences prefs;
  if (!prefs.begin("vaultkey", false)) {
    Serial.println("Vault storage: cannot open NVS key namespace.");
    return false;
  }

  size_t keyLength = prefs.getBytesLength("aeskey");
  if (keyLength == VAULT_KEY_SIZE) {
    size_t got = prefs.getBytes("aeskey", vaultKey, VAULT_KEY_SIZE);
    prefs.end();
    if (got != VAULT_KEY_SIZE) {
      Serial.println("Vault storage: cannot read AES key.");
      return false;
    }
    Serial.println("Vault storage: existing AES key loaded from NVS.");
    return true;
  }

  if (keyLength != 0) {
    prefs.end();
    Serial.println("Vault storage: unexpected key length; refusing to overwrite.");
    return false;
  }

  // Create a random key only if one is not already present.
  esp_fill_random(vaultKey, sizeof(vaultKey));
  size_t wrote = prefs.putBytes("aeskey", vaultKey, sizeof(vaultKey));
  prefs.end();

  if (wrote != sizeof(vaultKey)) {
    memset(vaultKey, 0, sizeof(vaultKey));
    Serial.println("Vault storage: failed to save AES key.");
    return false;
  }

  Serial.println("Vault storage: new AES key created in NVS.");
  return true;
}

static bool decodeVaultFile(const char *path, bool allowKnownAnomaly, String &decoded, bool &hasAnomaly);

bool saveEncryptedPayload(const uint8_t *plain, size_t plainLen) {
  if (!vaultStorageReady || !plain || plainLen == 0 || plainLen > MAX_VAULT_PLAINTEXT) {
    return false;
  }

  uint8_t nonce[VAULT_NONCE_SIZE];
  uint8_t tag[VAULT_TAG_SIZE];
  uint8_t lenBytes[4];
  uint8_t aad[8];
  uint8_t *cipher = new uint8_t[plainLen];
  if (!cipher) return false;

  esp_fill_random(nonce, sizeof(nonce));
  writeU32LE(lenBytes, (uint32_t)plainLen);
  memcpy(aad, VAULT_MAGIC, 4);
  memcpy(aad + 4, lenBytes, 4);

  mbedtls_gcm_context ctx;
  mbedtls_gcm_init(&ctx);
  int rc = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, vaultKey, 256);
  if (rc == 0) {
    rc = mbedtls_gcm_crypt_and_tag(
      &ctx, MBEDTLS_GCM_ENCRYPT, plainLen,
      nonce, sizeof(nonce), aad, sizeof(aad),
      plain, cipher, sizeof(tag), tag
    );
  }
  mbedtls_gcm_free(&ctx);

  if (rc != 0) {
    memset(cipher, 0, plainLen);
    delete[] cipher;
    Serial.printf("Vault storage: AES-GCM encryption error %d.\n", rc);
    return false;
  }

  SD_MMC.remove(VAULT_TEMP);
  File f = SD_MMC.open(VAULT_TEMP, FILE_WRITE);
  if (!f) {
    memset(cipher, 0, plainLen);
    delete[] cipher;
    Serial.println("Vault storage: cannot create temporary file.");
    return false;
  }

  bool ok =
    f.write(VAULT_MAGIC, sizeof(VAULT_MAGIC)) == sizeof(VAULT_MAGIC) &&
    f.write(nonce, sizeof(nonce)) == sizeof(nonce) &&
    f.write(lenBytes, sizeof(lenBytes)) == sizeof(lenBytes) &&
    f.write(cipher, plainLen) == plainLen &&
    f.write(tag, sizeof(tag)) == sizeof(tag);
  f.flush();
  f.close();

  memset(cipher, 0, plainLen);
  delete[] cipher;

  if (!ok) {
    SD_MMC.remove(VAULT_TEMP);
    Serial.println("Vault storage: incomplete write.");
    return false;
  }

  // Authenticate and compare the temporary encrypted file before touching the current vault.
  String verifiedPayload;
  bool verifiedAnomaly = false;
  bool verified = decodeVaultFile(VAULT_TEMP, false, verifiedPayload, verifiedAnomaly) &&
                  !verifiedAnomaly && verifiedPayload.length() == plainLen &&
                  memcmp(verifiedPayload.c_str(), plain, plainLen) == 0;
  verifiedPayload = "";
  if (!verified) {
    SD_MMC.remove(VAULT_TEMP);
    Serial.println("Vault storage: temporary file verification failed; existing vault untouched.");
    return false;
  }

  // Keep previous file until the replacement has been written and authenticated.
  SD_MMC.remove(VAULT_BACKUP);
  bool hadOld = SD_MMC.exists(VAULT_FILE);
  if (hadOld && !SD_MMC.rename(VAULT_FILE, VAULT_BACKUP)) {
    SD_MMC.remove(VAULT_TEMP);
    Serial.println("Vault storage: couldn't preserve previous file.");
    return false;
  }

  if (!SD_MMC.rename(VAULT_TEMP, VAULT_FILE)) {
    if (hadOld) SD_MMC.rename(VAULT_BACKUP, VAULT_FILE);
    Serial.println("Vault storage: couldn't install new file.");
    return false;
  }

  SD_MMC.remove(VAULT_BACKUP);
  return true;
}

// Decode a vault file without changing it. The only accepted anomaly is the
// exact first-byte value observed during diagnosis (0x98 instead of 'V').
static bool decodeVaultFile(const char *path, bool allowKnownAnomaly,
                            String &decoded, bool &hasAnomaly) {
  decoded = "";
  hasAnomaly = false;
  File f = SD_MMC.open(path, FILE_READ);
  if (!f) {
    Serial.printf("Vault repair: cannot open %s for reading.\n", path);
    return false;
  }

  const size_t fileSize = f.size();
  if (fileSize < VAULT_HEADER_SIZE + VAULT_TAG_SIZE ||
      fileSize > VAULT_HEADER_SIZE + MAX_VAULT_PLAINTEXT + VAULT_TAG_SIZE) {
    f.close();
    Serial.printf("Vault repair: %s has invalid size %u.\n", path, (unsigned)fileSize);
    return false;
  }

  uint8_t magic[4] = {0};
  uint8_t nonce[VAULT_NONCE_SIZE] = {0};
  uint8_t lenBytes[4] = {0};
  uint8_t tag[VAULT_TAG_SIZE] = {0};
  bool ok = f.read(magic, sizeof(magic)) == sizeof(magic) &&
            f.read(nonce, sizeof(nonce)) == sizeof(nonce) &&
            f.read(lenBytes, sizeof(lenBytes)) == sizeof(lenBytes);
  if (!ok) {
    f.close();
    Serial.printf("Vault repair: couldn't read header from %s.\n", path);
    return false;
  }

  uint32_t len = readU32LE(lenBytes);
  const bool canonical = memcmp(magic, VAULT_MAGIC, sizeof(magic)) == 0;
  const bool anomaly = magic[0] == 0x98 &&
                       memcmp(magic + 1, VAULT_MAGIC + 1, 3) == 0;
  if ((!canonical && !(allowKnownAnomaly && anomaly)) ||
      len == 0 || len > MAX_VAULT_PLAINTEXT ||
      fileSize != VAULT_HEADER_SIZE + len + VAULT_TAG_SIZE) {
    f.close();
    Serial.printf("Vault repair: %s has an unexpected header or length.\n", path);
    return false;
  }

  uint8_t *cipher = new uint8_t[len];
  uint8_t *plain = new uint8_t[len + 1];
  if (!cipher || !plain) {
    if (cipher) delete[] cipher;
    if (plain) delete[] plain;
    f.close();
    Serial.println("Vault repair: insufficient memory to verify file.");
    return false;
  }

  ok = f.read(cipher, len) == len && f.read(tag, sizeof(tag)) == sizeof(tag);
  f.close();
  if (!ok) {
    memset(cipher, 0, len);
    memset(plain, 0, len + 1);
    delete[] cipher;
    delete[] plain;
    Serial.printf("Vault repair: incomplete read from %s.\n", path);
    return false;
  }

  // The original encryption code authenticated the canonical VLT2 magic as AAD.
  uint8_t aad[8];
  memcpy(aad, VAULT_MAGIC, 4);
  memcpy(aad + 4, lenBytes, 4);

  mbedtls_gcm_context ctx;
  mbedtls_gcm_init(&ctx);
  int rc = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, vaultKey, 256);
  if (rc == 0) {
    rc = mbedtls_gcm_auth_decrypt(&ctx, len, nonce, sizeof(nonce),
                                  aad, sizeof(aad), tag, sizeof(tag),
                                  cipher, plain);
  }
  mbedtls_gcm_free(&ctx);
  memset(cipher, 0, len);
  delete[] cipher;

  if (rc != 0) {
    memset(plain, 0, len + 1);
    delete[] plain;
    Serial.printf("Vault repair: AES-GCM authentication failed for %s.\n", path);
    return false;
  }

  plain[len] = '\0';
  decoded = String((char *)plain);
  memset(plain, 0, len + 1);
  delete[] plain;

  bool validPayload = decoded.startsWith("PV2\n");
  if (!validPayload) {
    int first = decoded.indexOf('|');
    int second = first < 0 ? -1 : decoded.indexOf('|', first + 1);
    validPayload = first > 0 && second > first + 1 && second < (int)decoded.length() - 1;
  }
  if (!validPayload) {
    decoded = "";
    Serial.printf("Vault repair: decrypted record structure invalid in %s.\n", path);
    return false;
  }

  hasAnomaly = anomaly;
  return true;
}

static bool copyFileExact(const char *fromPath, const char *toPath) {
  File in = SD_MMC.open(fromPath, FILE_READ);
  if (!in) return false;
  File out = SD_MMC.open(toPath, FILE_WRITE);
  if (!out) {
    in.close();
    return false;
  }

  uint8_t buffer[256];
  bool ok = true;
  while (in.available()) {
    int n = in.read(buffer, sizeof(buffer));
    if (n <= 0 || out.write(buffer, (size_t)n) != (size_t)n) {
      ok = false;
      break;
    }
  }
  out.flush();
  out.close();
  in.close();
  if (!ok) SD_MMC.remove(toPath);
  return ok;
}

static bool filesIdentical(const char *pathA, const char *pathB) {
  File a = SD_MMC.open(pathA, FILE_READ);
  File b = SD_MMC.open(pathB, FILE_READ);
  if (!a || !b) {
    if (a) a.close();
    if (b) b.close();
    return false;
  }
  if (a.size() != b.size()) {
    a.close(); b.close();
    return false;
  }
  uint8_t ba[128], bb[128];
  bool same = true;
  while (a.available() || b.available()) {
    int na = a.read(ba, sizeof(ba));
    int nb = b.read(bb, sizeof(bb));
    if (na != nb || na < 0 || (na > 0 && memcmp(ba, bb, (size_t)na) != 0)) {
      same = false;
      break;
    }
  }
  a.close(); b.close();
  return same;
}

// Repair only the known 0x98 -> 'V' header anomaly. It first validates the
// original, creates and byte-compares a backup, builds a corrected temporary
// file, verifies AES-GCM and record structure on that copy, then swaps files.
// The backup /vault.pre-repair.bak is deliberately retained after success.
static bool repairKnownHeaderAnomaly() {
  if (SD_MMC.exists(VAULT_REPAIR_BACKUP) || SD_MMC.exists(VAULT_REPAIR_OLD)) {
    Serial.println("Vault repair: safety backup/old file already exists; refusing to overwrite it.");
    return false;
  }

  String originalDecoded;
  bool originalHasAnomaly = false;
  if (!decodeVaultFile(VAULT_FILE, true, originalDecoded, originalHasAnomaly) ||
      !originalHasAnomaly) {
    originalDecoded = "";
    Serial.println("Vault repair: original did not pass anomaly validation; no repair made.");
    return false;
  }
  originalDecoded = "";

  if (SD_MMC.exists(VAULT_REPAIR_TEMP)) SD_MMC.remove(VAULT_REPAIR_TEMP);
  if (!copyFileExact(VAULT_FILE, VAULT_REPAIR_BACKUP) ||
      !filesIdentical(VAULT_FILE, VAULT_REPAIR_BACKUP)) {
    SD_MMC.remove(VAULT_REPAIR_BACKUP);
    Serial.println("Vault repair: could not create and verify an exact backup; original untouched.");
    return false;
  }
  Serial.println("Vault repair: exact backup created at /vault.pre-repair.bak.");

  File in = SD_MMC.open(VAULT_FILE, FILE_READ);
  File out = SD_MMC.open(VAULT_REPAIR_TEMP, FILE_WRITE);
  if (!in || !out) {
    if (in) in.close();
    if (out) out.close();
    SD_MMC.remove(VAULT_REPAIR_TEMP);
    Serial.println("Vault repair: could not open source/temp; original untouched.");
    return false;
  }

  int firstByte = in.read();
  bool ok = firstByte == 0x98 && out.write((uint8_t)'V') == 1;
  uint8_t buffer[256];
  while (ok && in.available()) {
    int n = in.read(buffer, sizeof(buffer));
    if (n <= 0 || out.write(buffer, (size_t)n) != (size_t)n) ok = false;
  }
  out.flush();
  out.close();
  in.close();

  String tempDecoded;
  bool tempHasAnomaly = false;
  if (!ok || !decodeVaultFile(VAULT_REPAIR_TEMP, false, tempDecoded, tempHasAnomaly) || tempHasAnomaly) {
    tempDecoded = "";
    SD_MMC.remove(VAULT_REPAIR_TEMP);
    Serial.println("Vault repair: corrected temporary file failed verification; original untouched.");
    return false;
  }
  tempDecoded = "";
  Serial.println("Vault repair: corrected temporary file passed AES-GCM and record validation.");

  if (!SD_MMC.rename(VAULT_FILE, VAULT_REPAIR_OLD)) {
    SD_MMC.remove(VAULT_REPAIR_TEMP);
    Serial.println("Vault repair: couldn't stage original file; original remains in place.");
    return false;
  }
  if (!SD_MMC.rename(VAULT_REPAIR_TEMP, VAULT_FILE)) {
    bool restored = SD_MMC.rename(VAULT_REPAIR_OLD, VAULT_FILE);
    Serial.printf("Vault repair: couldn't install corrected file; restore %s.\n", restored ? "succeeded" : "FAILED - keep SD card unchanged");
    return false;
  }

  String installedDecoded;
  bool installedAnomaly = false;
  bool installedOk = decodeVaultFile(VAULT_FILE, false, installedDecoded, installedAnomaly) && !installedAnomaly;
  installedDecoded = "";
  if (!installedOk) {
    SD_MMC.remove(VAULT_FILE);
    bool restored = SD_MMC.rename(VAULT_REPAIR_OLD, VAULT_FILE);
    Serial.printf("Vault repair: installed file failed final verification; original restore %s.\n", restored ? "succeeded" : "FAILED - keep SD card unchanged");
    return false;
  }

  SD_MMC.remove(VAULT_REPAIR_OLD);
  Serial.println("Vault repair: SUCCESS. /vault.dat is repaired and verified.");
  Serial.println("Vault repair: original retained at /vault.pre-repair.bak.");
  return true;
}

static bool addParsedAccount(const String &line) {
  if (vaultAccountCount >= MAX_ACCOUNTS) return false;
  int first = line.indexOf('|');
  int second = first < 0 ? -1 : line.indexOf('|', first + 1);
  if (first <= 0 || second <= first + 1 || second >= (int)line.length() - 1) return false;
  vaultAccounts[vaultAccountCount].site = line.substring(0, first);
  vaultAccounts[vaultAccountCount].user = line.substring(first + 1, second);
  vaultAccounts[vaultAccountCount].password = line.substring(second + 1);
  vaultAccountCount++;
  return true;
}

bool loadVaultAccounts() {
  vaultAccountCount = 0;
  accountLoaded = false;
  vaultFileInvalid = false;
  accountSite = "";
  accountUser = "";
  accountPassword = "";
  if (!vaultStorageReady) return false;

  String decoded;
  bool hasAnomaly = false;
  if (!decodeVaultFile(VAULT_FILE, true, decoded, hasAnomaly)) {
    vaultFileInvalid = SD_MMC.exists(VAULT_FILE);
    if (!vaultFileInvalid) Serial.println("Vault: no saved account file yet.");
    return false;
  }

  if (hasAnomaly) {
    Serial.println("Vault repair: authenticated anomaly confirmed; starting backed-up repair.");
    if (repairKnownHeaderAnomaly()) {
      String repairedDecoded;
      bool repairedAnomaly = false;
      if (decodeVaultFile(VAULT_FILE, false, repairedDecoded, repairedAnomaly) && !repairedAnomaly) {
        decoded = repairedDecoded;
        Serial.println("Vault repair: repaired record loaded successfully.");
      } else {
        Serial.println("Vault repair: post-repair reload failed; using authenticated original data where possible.");
      }
    } else {
      Serial.println("Vault repair: automatic repair was not completed; authenticated data remains readable.");
    }
  }

  bool parsed = true;
  if (decoded.startsWith("PV2\n")) {
    int pos = 4;
    while (pos < (int)decoded.length() && vaultAccountCount < MAX_ACCOUNTS) {
      int nl = decoded.indexOf('\n', pos);
      if (nl < 0) nl = decoded.length();
      String line = decoded.substring(pos, nl);
      if (line.length() && !addParsedAccount(line)) { parsed = false; break; }
      pos = nl + 1;
    }
    if (vaultAccountCount == 0 && decoded == "PV2\n") parsed = true;
    else if (vaultAccountCount == 0) parsed = false;
  } else {
    parsed = addParsedAccount(decoded); // existing legacy single-record file
  }
  decoded = "";
  if (!parsed) {
    vaultAccountCount = 0;
    vaultFileInvalid = true;
    Serial.println("Vault: decrypted account list is invalid; file preserved.");
    return false;
  }

  if (vaultAccountCount == 0) {
    selectedAccount = 0; accountSite = ""; accountUser = ""; accountPassword = "";
    accountLoaded = false; vaultFileInvalid = false;
    Serial.println("Vault: valid empty vault loaded.");
    return true;
  }
  if (selectedAccount >= vaultAccountCount) selectedAccount = 0;
  accountSite = vaultAccounts[selectedAccount].site;
  accountUser = vaultAccounts[selectedAccount].user;
  accountPassword = vaultAccounts[selectedAccount].password;
  accountLoaded = true;
  vaultFileInvalid = false;
  Serial.printf("Vault: loaded %u encrypted account(s).\n", vaultAccountCount);
  return true;
}

bool loadVaultAccount() {
  selectedAccount = 0;
  return loadVaultAccounts();
}

bool saveAllAccounts() {
  if (!vaultStorageReady || vaultAccountCount > MAX_ACCOUNTS) return false;
  String payload = "PV2\n";
  for (uint8_t i = 0; i < vaultAccountCount; i++) {
    const VaultAccount &a = vaultAccounts[i];
    if (!a.site.length() || !a.user.length() || !a.password.length() ||
        a.site.indexOf('|') >= 0 || a.user.indexOf('|') >= 0 || a.password.indexOf('|') >= 0 ||
        a.site.indexOf('\n') >= 0 || a.user.indexOf('\n') >= 0 || a.password.indexOf('\n') >= 0) {
      Serial.println("Vault: refusing invalid account field.");
      return false;
    }
    payload += a.site + "|" + a.user + "|" + a.password + "\n";
  }
  if (payload.length() > MAX_VAULT_PLAINTEXT) {
    Serial.println("Vault: account list is too large.");
    payload = "";
    return false;
  }
  bool ok = saveEncryptedPayload((const uint8_t *)payload.c_str(), payload.length());
  payload = "";
  if (ok) {
    Serial.println("Vault: all accounts saved with AES-GCM encryption.");
    loadVaultAccounts();
  }
  return ok;
}

bool saveDemoAccount() {
  if (!vaultStorageReady) {
    Serial.println("Vault: storage isn't ready.");
    return false;
  }

  if (SD_MMC.exists(VAULT_FILE)) {
    Serial.println("Vault: file already exists; refusing to overwrite it with demo data.");
    return false;
  }

  // Dummy-only data. This is not a real credential.
  const char demo[] = "example.com|demo_user|not-a-real-password";
  bool ok = saveEncryptedPayload((const uint8_t *)demo, strlen(demo));
  if (ok) {
    Serial.println("Vault: dummy account saved encrypted.");
    loadVaultAccount();
  }
  return ok;
}

// =================================================
// TOUCHSCREEN
// =================================================

uint8_t readTouchRegister(uint8_t reg) {
  Wire.beginTransmission(TOUCH_ADDR);
  Wire.write(reg);

  if (Wire.endTransmission(false) != 0) {
    return 0;
  }

  if (Wire.requestFrom(TOUCH_ADDR, (uint8_t)1) != 1) {
    return 0;
  }

  return Wire.read();
}

bool readTouch(uint16_t &x, uint16_t &y) {
  uint8_t count = readTouchRegister(0x02);

  if (count == 0 || count > 2) {
    return false;
  }

  Wire.beginTransmission(TOUCH_ADDR);
  Wire.write(0x03);

  if (Wire.endTransmission(false) != 0) {
    return false;
  }

  if (Wire.requestFrom(TOUCH_ADDR, (uint8_t)4) != 4) {
    return false;
  }

  uint8_t data[4];

  for (int i = 0; i < 4; i++) {
    data[i] = Wire.read();
  }

  uint16_t rawX = ((data[0] & 0x0F) << 8) | data[1];
  uint16_t rawY = ((data[2] & 0x0F) << 8) | data[3];

  // Your confirmed touch-coordinate correction.
  if (rawX > 239 || rawY > 319) {
    return false;
  }

  x = 239 - rawX;
  y = 319 - rawY;

  return true;
}

// =================================================
// DRAWING HELPERS
// =================================================

void drawButton(
  int x, int y, int w, int h,
  const char *label,
  uint16_t fill,
  uint16_t textColour = WHITE
) {
  lcd.fillRoundRect(x, y, w, h, 7, fill);
  lcd.drawRoundRect(x, y, w, h, 7, BORDER);

  lcd.setTextDatum(middle_center);
  lcd.setTextColor(textColour, fill);
  lcd.setTextSize(2);
  lcd.drawString(label, x + w / 2, y + h / 2);
}

void drawBatteryIndicator() {
  // Battery status strip inside Quick Settings, below the brightness control.
  uint16_t barColour;
  if (batteryPercentage < 20) {
    barColour = RED;
  } else if (batteryPercentage > 85) {
    barColour = GREEN;
  } else if (batteryPercentage >= 70) {
    barColour = lcd.color565(255, 220, 40); // Yellow: 70-85%
  } else {
    barColour = lcd.color565(255, 145, 35); // Orange: 20-70%
  }
  lcd.fillRoundRect(24, 139, 192, 4, 2, barColour);
}

void drawHeaderClock() {
  lcd.fillRect(158, 3, 43, 34, PANEL);
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(deviceClockIsSet ? GREEN : MUTED, PANEL);
  lcd.setTextSize(1);
  if (!deviceClockIsSet) {
    lcd.drawString("--:--", 179, 20);
    return;
  }
  time_t now = time(nullptr);
  struct tm localTimeInfo;
  if (now < 1704067200 || !localtime_r(&now, &localTimeInfo)) {
    deviceClockIsSet = false;
    lcd.drawString("--:--", 179, 20);
    return;
  }
  char clockText[6];
  strftime(clockText, sizeof(clockText), "%H:%M", &localTimeInfo);
  lcd.drawString(clockText, 179, 20);
}

/*void drawHeader(const char *title) {
  lcd.fillScreen(BG);
  lcd.fillRect(0, 0, 240, 40, PANEL);

  lcd.setTextDatum(middle_center);
  lcd.setTextColor(CYAN, PANEL);
  lcd.setTextSize(2);
  lcd.drawString(title, 120, 20);

  lcd.drawFastHLine(12, 41, 216, BORDER);
}*/
void drawHeader(const char *title) {
  // Keep the screen header clean; battery status is shown in Quick Settings.
  (void)title;
  lcd.fillScreen(BG);
}

void drawPINStatus() {
  if (statusMessage.length() == 0) return;

  if ((int32_t)(millis() - statusUntil) >= 0) {
    statusMessage = "";
    return;
  }

  lcd.fillRect(10, 99, 220, 17, BG);
  lcd.setTextDatum(middle_center);
  lcd.setTextSize(1);
  lcd.setTextColor(RED, BG);
  lcd.drawString(statusMessage, 120, 107);
}

void setStatus(const char *message, uint32_t duration) {
  statusMessage = message;
  statusUntil = millis() + duration;
}

// =================================================
// FINGERPRINT-FIRST LOCK SCREEN
// =================================================



// =================================================
// PIN SCREEN
// =================================================

void drawPINDots() {
  for (int i = 0; i < 4; i++) {
    int x = 78 + i * 28;

    lcd.fillCircle(x, 78, 7, PANEL);
    lcd.drawCircle(x, 78, 7, CYAN);

    if (i < (int)enteredPIN.length()) {
      lcd.fillCircle(x, 78, 4, CYAN);
    }
  }
}

void drawPINScreen() {
  drawHeader("SECURE VAULT");

  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, BG);
  lcd.setTextSize(2);
  lcd.drawString("Enter the PIN", 120, 56);

  drawPINDots();

  const char *keys[4][3] = {
    {"1", "2", "3"},
    {"4", "5", "6"},
    {"7", "8", "9"},
    {"C", "0", "<"}
  };

  int xs[3] = {20, 92, 164};
  int ys[4] = {119, 154, 189, 224};

  for (int r = 0; r < 4; r++) {
    for (int c = 0; c < 3; c++) {
      uint16_t fill = PANEL;
      uint16_t text = WHITE;

      if (r == 3 && c == 0) {
        fill = lcd.color565(95, 35, 40);
        text = lcd.color565(255, 205, 205);
      }

      drawButton(
        xs[c], ys[r], 56, 29,
        keys[r][c], fill, text
      );
    }
  }

  drawButton(
    20, 265, 200, 36, "UNLOCK",
    lcd.color565(0, 105, 125), WHITE
  );

  drawPINStatus();
}

void refreshPINScreen() {
  drawPINDots();
  drawPINStatus();
}

void enterDigit(char digit) {
  if (enteredPIN.length() < 4) {
    enteredPIN += digit;
    lastActivity = millis();
    refreshPINScreen();
  }
}

void clearPIN() {
  enteredPIN = "";
  statusMessage = "";
  drawPINScreen();
}

void unlockVault() {
  if (enteredPIN.length() != 4) {
    setStatus("Enter all four digits", 1800);
    refreshPINScreen();
    return;
  }

  if (verifyVaultPIN(enteredPIN)) {
    enteredPIN = "";
    statusMessage = "";

    currentScreen = HOME_SCREEN;
    lastActivity = millis();

    Serial.println("Vault unlocked with PIN.");
    drawHomeScreen();
  } else {
    enteredPIN = "";
    setStatus("Incorrect PIN", 1800);
    drawPINScreen();
    Serial.println("Incorrect PIN.");
  }
}

// =================================================
// FINGERPRINT PROCESSING
// =================================================





// Polls the sensor without an enrolment/search loop.
// A finger must be removed before another attempt.


// =================================================
// AOA - TEMPORARY ADD-ONLY PIN + MASTER ADMIN
// =================================================
String aoaHtmlEscape(const String &v) {
  String o; o.reserve(v.length()+8);
  for(size_t i=0;i<v.length();i++){char c=v[i];if(c=='&')o+="&amp;";else if(c=='<')o+="&lt;";else if(c=='>')o+="&gt;";else if(c=='"')o+="&quot;";else if(c=='\'')o+="&#39;";else o+=c;}
  return o;
}
String aoaPage(const String &body,const String &title) {
  String h;h.reserve(body.length()+900);
  h+=F("<!doctype html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'><meta http-equiv='Cache-Control' content='no-store'><title>");
  h+=aoaHtmlEscape(title);
  h+=F("</title><style>body{font-family:Arial;background:#0f1623;color:#f5f8ff;margin:0;padding:18px}main{max-width:520px;margin:auto;background:#233042;padding:18px;border-radius:14px}h2,h3{color:#46dcf0}label{display:block;margin:14px 0 5px}input{box-sizing:border-box;width:100%;padding:12px;border-radius:7px;border:1px solid #789;background:#101a28;color:white;font-size:16px}button,.btn{display:inline-block;box-sizing:border-box;margin-top:12px;padding:11px;border:0;border-radius:8px;background:#087e91;color:white;font-weight:bold;text-decoration:none;text-align:center}.wide{width:100%}.danger{background:#9b3038}.secondary{background:#45566c}.item{background:#172333;border:1px solid #40536b;border-radius:9px;padding:12px;margin:10px 0;overflow-wrap:anywhere}.note{font-size:13px;color:#b0bed0;line-height:1.45}.ok{color:#5ae696}.err{color:#ff777d}.actions{display:flex;gap:8px;flex-wrap:wrap}.actions>*{flex:1;min-width:70px}.value{overflow-wrap:anywhere;white-space:pre-wrap}</style></head><body><main><h2>ES3C28P Vault</h2>");
  h+=body;h+=F("</main><script>setInterval(()=>fetch('/ping',{cache:'no-store'}).catch(()=>{}),20000);</script></body></html>");return h;
}
bool aoaClientAuthenticated(){
  if(!aoaActive||!aoaAccessLevel||aoaAuthenticatedIP==IPAddress(0,0,0,0))return false;
  if((int32_t)(millis()-aoaSessionUntil)>=0){aoaAuthenticatedIP=IPAddress(0,0,0,0);aoaAccessLevel=0;return false;}
  return aoaServer.client().remoteIP()==aoaAuthenticatedIP;
}
bool aoaIsAdmin(){return aoaClientAuthenticated()&&aoaAccessLevel==2;}
int aoaAccountIndex(){
  if(!aoaServer.hasArg("id"))return -1;String v=aoaServer.arg("id");if(!v.length()||v.length()>3)return -1;
  for(size_t i=0;i<v.length();i++)if(v[i]<'0'||v[i]>'9')return -1;
  int n=v.toInt();return(n>=0&&n<vaultAccountCount&&n<MAX_ACCOUNTS)?n:-1;
}
bool validAOAField(const String &v,size_t m){
  if(!v.length()||v.length()>m)return false;for(size_t i=0;i<v.length();i++)if(v[i]=='|'||v[i]=='\n'||v[i]=='\r'||v[i]=='\0')return false;return true;
}
void handleAOARoot(){
  lastActivity=millis();String b;
  if(aoaClientAuthenticated()){
    b=aoaAccessLevel==2?F("<p class='ok'>Master PIN verified — administrator access.</p>"):F("<p class='ok'>Temporary PIN verified — add-only access.</p>");
    b+=F("<form method='POST' action='/add'><label>Website / service</label><input name='site' maxlength='40' required><label>Username</label><input name='user' maxlength='40' required><label>Password</label><input name='pass' type='password' maxlength='64' required><button class='wide'>Save new credential</button></form>");
    if(aoaAccessLevel==2)b+=F("<a class='btn wide' href='/manage'>Manage saved credentials</a><a class='btn secondary wide' href='/clock'>Sync device clock</a><p class='note'>Master PIN allows viewing, adding, editing and deleting credentials.</p>");
    else b+=F("<p class='note'>Temporary PIN allows adding only. Existing credentials cannot be viewed, modified or deleted.</p>");
  }else{
    b=F("<p class='note'>Use the temporary PIN shown on the device for add-only access, or the device master PIN for full management.</p><form method='POST' action='/login'><label>Access PIN</label><input name='pin' type='password' inputmode='numeric' maxlength='12' required><button class='wide'>Sign in</button></form><p class='note'>Temporary PIN: add only. Master PIN: full access.</p>");
  }
  aoaServer.sendHeader("Cache-Control","no-store, no-cache, must-revalidate");aoaServer.send(200,"text/html",aoaPage(b,"Vault sign in"));
}
void handleAOALogin(){
  lastActivity=millis();if(!aoaActive){aoaServer.send(503,"text/plain","AOA disabled");return;}
  if((int32_t)(millis()-aoaPinLockoutUntil)<0){aoaServer.send(429,"text/html",aoaPage(F("<p class='err'>Too many attempts. Wait 30 seconds.</p><a class='btn' href='/'>Back</a>")));return;}
  String p=aoaServer.arg("pin");uint8_t level=0;
  if(p.length()&&verifyVaultPIN(p))level=2;else if(p.length()==6&&p==aoaTemporaryPIN)level=1;p="";
  if(level){aoaBadPinAttempts=0;aoaAuthenticatedIP=aoaServer.client().remoteIP();aoaAccessLevel=level;aoaSessionUntil=millis()+AOA_SESSION_MS;aoaServer.sendHeader("Cache-Control","no-store");aoaServer.sendHeader("Location","/",true);aoaServer.send(303,"text/plain","PIN accepted.");return;}
  if(++aoaBadPinAttempts>=5){aoaBadPinAttempts=0;aoaPinLockoutUntil=millis()+AOA_LOCKOUT_MS;}
  aoaServer.send(401,"text/html",aoaPage(F("<p class='err'>Incorrect PIN.</p><a class='btn' href='/'>Try again</a>")));
}
void handleAOAAdd(){
  lastActivity=millis();if(!aoaClientAuthenticated()){aoaServer.send(401,"text/html",aoaPage(F("<p class='err'>Session expired.</p><a href='/'>Sign in</a>")));return;}
  String site=aoaServer.arg("site"),user=aoaServer.arg("user"),pass=aoaServer.arg("pass");
  if(!validAOAField(site,40)||!validAOAField(user,40)||!validAOAField(pass,64)){site="";user="";pass="";aoaServer.send(400,"text/html",aoaPage(F("<p class='err'>Invalid fields. Nothing saved.</p><a href='/'>Back</a>")));return;}
  bool loaded=loadVaultAccounts();if(!loaded&&(vaultFileInvalid||SD_MMC.exists(VAULT_FILE))){site="";user="";pass="";aoaServer.send(500,"text/html",aoaPage(F("<p class='err'>Vault validation failed. No changes made.</p>")));return;}
  if(!SD_MMC.exists(VAULT_FILE))vaultAccountCount=0;
  if(!vaultStorageReady||vaultAccountCount>=MAX_ACCOUNTS){site="";user="";pass="";aoaServer.send(409,"text/html",aoaPage(F("<p class='err'>Storage unavailable or capacity reached.</p>")));return;}
  vaultAccounts[vaultAccountCount].site=site;vaultAccounts[vaultAccountCount].user=user;vaultAccounts[vaultAccountCount].password=pass;vaultAccountCount++;
  bool ok=saveAllAccounts();site="";user="";pass="";
  if(!ok){if(vaultAccountCount) vaultAccountCount--;vaultAccounts[vaultAccountCount].site="";vaultAccounts[vaultAccountCount].user="";vaultAccounts[vaultAccountCount].password="";aoaServer.send(500,"text/html",aoaPage(F("<p class='err'>Save failed. Previous vault retained.</p>")));return;}
  aoaSessionUntil=millis()+AOA_SESSION_MS;aoaServer.sendHeader("Cache-Control","no-store");aoaServer.send(200,"text/html",aoaPage(F("<p class='ok'>Credential saved and encrypted.</p><a class='btn' href='/'>Add another</a>")));
}
void handleAOAManage(){
  lastActivity=millis();if(!aoaIsAdmin()){aoaServer.send(403,"text/plain","Master PIN required");return;}
  bool ok=loadVaultAccounts();if(!ok&&(vaultFileInvalid||SD_MMC.exists(VAULT_FILE))){aoaServer.send(500,"text/html",aoaPage(F("<p class='err'>Vault validation failed.</p>")));return;}if(!SD_MMC.exists(VAULT_FILE))vaultAccountCount=0;
  String b=F("<p class='ok'>Master access — credentials are shown below.</p>");b+=F("<p class='note'>");b+=String(vaultAccountCount);b+=F(" stored credential(s).</p>");
  int page=aoaServer.hasArg("page")?((int)aoaServer.arg("page").toInt()):0;if(page<0)page=0;const int per=12;int pages=max(1,((int)vaultAccountCount+per-1)/per);if(page>=pages)page=pages-1;
  for(int i=page*per;i<min((int)vaultAccountCount,(page+1)*per);i++){
    b+=F("<div class='item'><b>");b+=String(i+1);b+=F(". ");b+=aoaHtmlEscape(vaultAccounts[i].site);b+=F("</b><br><span class='note'>");b+=aoaHtmlEscape(vaultAccounts[i].user);b+=F("</span><div class='actions'><a class='btn' href='/view?id=");b+=String(i);b+=F("'>View</a><a class='btn secondary' href='/edit?id=");b+=String(i);b+=F("'>Edit</a><form method='POST' action='/delete'><input type='hidden' name='id' value='");b+=String(i);b+=F("'><button class='danger wide' onclick=\"return confirm('Delete permanently?')\">Delete</button></form></div></div>");
  }
  if(page>0){b+=F("<a class='btn secondary' href='/manage?page=");b+=String(page-1);b+=F("'>Previous</a>");}
  if(page+1<pages){b+=F("<a class='btn secondary' href='/manage?page=");b+=String(page+1);b+=F("'>Next</a>");}
  b+=F("<a class='btn wide' href='/'>Back to add page</a>");aoaServer.sendHeader("Cache-Control","no-store, no-cache, must-revalidate");aoaServer.send(200,"text/html",aoaPage(b,"Manage credentials"));
}
void handleAOAView(){
  if(!aoaIsAdmin()){aoaServer.send(403,"text/plain","Master PIN required");return;}if(!loadVaultAccounts()&&(vaultFileInvalid||SD_MMC.exists(VAULT_FILE))){aoaServer.send(500,"text/plain","Vault invalid");return;}
  int i=aoaAccountIndex();if(i<0){aoaServer.send(404,"text/plain","Not found");return;}const VaultAccount&a=vaultAccounts[i];String b=F("<div class='item'><b>Website</b><p>");b+=aoaHtmlEscape(a.site);b+=F("</p><b>Username</b><p>");b+=aoaHtmlEscape(a.user);b+=F("</p><b>Password</b><p>");b+=aoaHtmlEscape(a.password);b+=F("</p></div><a class='btn' href='/edit?id=");b+=String(i);b+=F("'>Edit</a><a class='btn secondary' href='/manage'>Back</a>");aoaServer.sendHeader("Cache-Control","no-store");aoaServer.send(200,"text/html",aoaPage(b,"View credential"));
}
void handleAOAEdit(){
  if(!aoaIsAdmin()){aoaServer.send(403,"text/plain","Master PIN required");return;}if(!loadVaultAccounts()&&(vaultFileInvalid||SD_MMC.exists(VAULT_FILE))){aoaServer.send(500,"text/plain","Vault invalid");return;}
  int i=aoaAccountIndex();if(i<0){aoaServer.send(404,"text/plain","Not found");return;}const VaultAccount&a=vaultAccounts[i];String b=F("<form method='POST' action='/update'><input type='hidden' name='id' value='");b+=String(i);b+=F("'><label>Website</label><input name='site' maxlength='40' required value='");b+=aoaHtmlEscape(a.site);b+=F("'><label>Username</label><input name='user' maxlength='40' required value='");b+=aoaHtmlEscape(a.user);b+=F("'><label>Password</label><input name='pass' maxlength='64' required value='");b+=aoaHtmlEscape(a.password);b+=F("'><button class='wide'>Save changes</button></form><a class='btn secondary wide' href='/manage'>Cancel</a>");aoaServer.sendHeader("Cache-Control","no-store, no-cache, must-revalidate");aoaServer.send(200,"text/html",aoaPage(b,"Edit credential"));
}
void handleAOAUpdate(){
  if(!aoaIsAdmin()){aoaServer.send(403,"text/plain","Master PIN required");return;}if(!loadVaultAccounts()&&(vaultFileInvalid||SD_MMC.exists(VAULT_FILE))){aoaServer.send(500,"text/plain","Vault invalid");return;}
  int i=aoaAccountIndex();String site=aoaServer.arg("site"),user=aoaServer.arg("user"),pass=aoaServer.arg("pass");if(i<0||!validAOAField(site,40)||!validAOAField(user,40)||!validAOAField(pass,64)){site="";user="";pass="";aoaServer.send(400,"text/plain","Invalid form");return;}
  VaultAccount old=vaultAccounts[i];vaultAccounts[i].site=site;vaultAccounts[i].user=user;vaultAccounts[i].password=pass;site="";user="";pass="";
  if(!saveAllAccounts()){vaultAccounts[i]=old;old.site="";old.user="";old.password="";aoaServer.send(500,"text/html",aoaPage(F("<p class='err'>Save failed; original retained.</p><a href='/manage'>Back</a>")));return;}
  old.site="";old.user="";old.password="";aoaSessionUntil=millis()+AOA_SESSION_MS;aoaServer.sendHeader("Cache-Control","no-store");aoaServer.send(200,"text/html",aoaPage(F("<p class='ok'>Credential updated.</p><a class='btn' href='/manage'>Back to credentials</a>")));
}
void handleAOADelete(){
  if(!aoaIsAdmin()){aoaServer.send(403,"text/plain","Master PIN required");return;}if(!loadVaultAccounts()&&(vaultFileInvalid||SD_MMC.exists(VAULT_FILE))){aoaServer.send(500,"text/plain","Vault invalid");return;}
  int i=aoaAccountIndex();if(i<0){aoaServer.send(404,"text/plain","Not found");return;}VaultAccount old=vaultAccounts[i];
  for(int n=i;n<(int)vaultAccountCount-1;n++)vaultAccounts[n]=vaultAccounts[n+1];vaultAccountCount--;vaultAccounts[vaultAccountCount].site="";vaultAccounts[vaultAccountCount].user="";vaultAccounts[vaultAccountCount].password="";
  if(!saveAllAccounts()){for(int n=vaultAccountCount;n>i;n--)vaultAccounts[n]=vaultAccounts[n-1];vaultAccounts[i]=old;vaultAccountCount++;old.site="";old.user="";old.password="";aoaServer.send(500,"text/html",aoaPage(F("<p class='err'>Delete failed; original retained.</p><a href='/manage'>Back</a>")));return;}
  old.site="";old.user="";old.password="";aoaSessionUntil=millis()+AOA_SESSION_MS;aoaServer.sendHeader("Cache-Control","no-store");aoaServer.send(200,"text/html",aoaPage(F("<p class='ok'>Credential deleted.</p><a class='btn' href='/manage'>Back to credentials</a>")));
}
void handleAOAPing(){if(aoaClientAuthenticated()){lastActivity=millis();aoaServer.sendHeader("Cache-Control","no-store");aoaServer.send(204,"text/plain","");}else aoaServer.send(401,"text/plain","Session expired");}
void handleAOAClockPage() {
  lastActivity = millis();
  if (!aoaIsAdmin()) { aoaServer.send(403, "text/plain", "Master PIN required"); return; }
  String b = F("<p class='note'>Set the vault clock from this phone. The date and time are taken from your phone and can be adjusted before syncing.</p><label>Phone date and time</label><input id='phoneTime' type='datetime-local' step='1'><button class='wide' type='button' onclick='syncClock()'>Sync clock to device</button><p id='result' class='note'>Device time zone: India Standard Time (IST).</p><a class='btn secondary wide' href='/'>Back</a><script>const el=document.getElementById('phoneTime');const d=new Date();const pad=n=>String(n).padStart(2,'0');el.value=d.getFullYear()+'-'+pad(d.getMonth()+1)+'-'+pad(d.getDate())+'T'+pad(d.getHours())+':'+pad(d.getMinutes())+':'+pad(d.getSeconds());async function syncClock(){const ms=Date.parse(el.value);const out=document.getElementById('result');if(!Number.isFinite(ms)){out.textContent='Please enter a valid date and time.';return;}out.textContent='Synchronizing...';try{const r=await fetch('/sync-clock',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'epoch='+Math.floor(ms/1000),cache:'no-store'});out.textContent=await r.text();}catch(e){out.textContent='Could not contact the vault. Check the hotspot connection.';}}</script>");
  aoaServer.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
  aoaServer.send(200, "text/html", aoaPage(b, "Sync device clock"));
}

void handleAOASyncClock() {
  lastActivity = millis();
  if (!aoaIsAdmin()) { aoaServer.send(403, "text/plain", "Master PIN required"); return; }
  if (!aoaServer.hasArg("epoch")) { aoaServer.send(400, "text/plain", "Missing phone time"); return; }
  String raw = aoaServer.arg("epoch");
  if (raw.length() != 10) { aoaServer.send(400, "text/plain", "Invalid timestamp"); return; }
  for (size_t i = 0; i < raw.length(); ++i) {
    if (raw[i] < '0' || raw[i] > '9') { aoaServer.send(400, "text/plain", "Invalid timestamp"); return; }
  }
  long long epoch = strtoll(raw.c_str(), nullptr, 10);
  if (epoch < 1704067200LL || epoch > 4102444799LL) {
    aoaServer.send(400, "text/plain", "Date is outside the supported range");
    return;
  }
  struct timeval tv;
  tv.tv_sec = (time_t)epoch;
  tv.tv_usec = 0;
  if (settimeofday(&tv, nullptr) != 0) {
    aoaServer.send(500, "text/plain", "Clock update failed");
    return;
  }
  deviceClockIsSet = true;
  lastHeaderClockRefresh = 0;
  aoaSessionUntil = millis() + AOA_SESSION_MS;
  aoaServer.sendHeader("Cache-Control", "no-store");
  aoaServer.send(200, "text/plain", "Clock synchronized successfully. Device time is now set to IST.");
}

void handleAOANotFound(){aoaServer.send(404,"text/plain","Not found");}
void startAOA(){
  if(aoaActive){currentScreen=AOA_QR_SCREEN;drawAOAQRScreen();setStatus("AOA hotspot already active",1800);return;}
  if(!vaultStorageReady){setStatus("Vault storage unavailable",2200);drawHomeScreen();return;}
  bool loaded=loadVaultAccounts();if(!loaded&&(vaultFileInvalid||SD_MMC.exists(VAULT_FILE))){setStatus("Vault storage unavailable",2200);drawHomeScreen();return;}
  generateAOAPassword();char digits[7];snprintf(digits,sizeof(digits),"%06lu",(unsigned long)(esp_random()%1000000UL));aoaTemporaryPIN=String(digits);memset(digits,0,sizeof(digits));
  WiFi.mode(WIFI_AP);WiFi.setSleep(false);
  if(!WiFi.softAP(AOA_SSID,AOA_AP_PASSWORD,6,false,2)){aoaTemporaryPIN="";memset(AOA_AP_PASSWORD,0,sizeof(AOA_AP_PASSWORD));WiFi.mode(WIFI_OFF);setStatus("AOA hotspot failed",2200);drawHomeScreen();return;}
  aoaAuthenticatedIP=IPAddress(0,0,0,0);aoaAccessLevel=0;aoaSessionUntil=0;aoaBadPinAttempts=0;aoaPinLockoutUntil=0;aoaServer.begin();aoaActive=true;lastActivity=millis();
  Serial.println("AOA started. Temporary PIN is displayed on the device, not logged to Serial.");Serial.printf("AOA SSID: %s\n",AOA_SSID);Serial.printf("AOA password: %s\n",AOA_AP_PASSWORD);Serial.printf("AOA URL: http://%s/\n",WiFi.softAPIP().toString().c_str());
  currentScreen=AOA_QR_SCREEN;drawAOAQRScreen();setStatus("Scan QR to join AOA Wi-Fi",3500);
}
void stopAOA(){
  if(!aoaActive)return;aoaServer.stop();WiFi.softAPdisconnect(true);WiFi.mode(WIFI_OFF);aoaActive=false;aoaAuthenticatedIP=IPAddress(0,0,0,0);aoaAccessLevel=0;aoaSessionUntil=0;aoaBadPinAttempts=0;aoaPinLockoutUntil=0;aoaTemporaryPIN="";memset(AOA_AP_PASSWORD,0,sizeof(AOA_AP_PASSWORD));Serial.println("AOA stopped; temporary PIN and sessions cleared.");
}
void serviceAOA(){if(aoaActive)aoaServer.handleClient();}

// =================================================
// AOA WI-FI QR SCREEN
// QR payload follows the standard Wi-Fi QR format. Scanning it lets a phone
// offer to join the WPA2 hotspot without manually typing the password.
// =================================================

void drawAOAQRScreen() {
  drawHeader("AOA WI-FI CONNECT");
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, BG);
  lcd.setTextSize(1);
  lcd.drawString("Scan this QR to connect", 120, 52);

  String wifiQR = String("WIFI:T:WPA;S:") + AOA_SSID + ";P:" + AOA_AP_PASSWORD + ";;";
  QRCode qr;
  uint8_t qrBuffer[200];
  qrcode_initText(&qr, qrBuffer, 4, ECC_LOW, wifiQR.c_str());

  // Version 4 is 33 x 33 modules. Four-module quiet zone on each side.
  const int moduleSize = 4;
  const int quiet = 4 * moduleSize;
  const int qrPixels = qr.size * moduleSize;
  const int totalPixels = qrPixels + 2 * quiet;
  const int left = (240 - totalPixels) / 2;
  const int top = 61;
  lcd.fillRect(left, top, totalPixels, totalPixels, WHITE);
  for (uint8_t yy = 0; yy < qr.size; yy++) {
    for (uint8_t xx = 0; xx < qr.size; xx++) {
      if (qrcode_getModule(&qr, xx, yy)) {
        lcd.fillRect(left + quiet + xx * moduleSize,
                     top + quiet + yy * moduleSize,
                     moduleSize, moduleSize, BG);
      }
    }
  }

  lcd.setTextColor(CYAN, BG);
  lcd.setTextSize(1);
  lcd.drawString("TEMP PIN: " + aoaTemporaryPIN, 120, 246);
  lcd.setTextColor(MUTED, BG);
  lcd.drawString("Open http://192.168.4.1", 120, 262);
  drawButton(12, 274, 102, 36, "BACK", PANEL);
  drawButton(126, 274, 102, 36, "STOP AOA", lcd.color565(120, 35, 40));
}

void handleAOAQRScreenTouch(uint16_t x, uint16_t y) {
  if (y >= 270 && y <= 315 && x >= 126) {
    stopAOA();
    currentScreen = HOME_SCREEN;
    setStatus("AOA hotspot stopped", 1800);
    drawHomeScreen();
    return;
  }
  if (y >= 270 && y <= 315 && x <= 114) {
    currentScreen = HOME_SCREEN;
    lastActivity = millis();
    drawHomeScreen();
    return;
  }
}

// =================================================
// TEMPORARY HOME SCREEN
// =================================================

// Full-width home-screen brand title.
void drawVaultBrand() {
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, BG);
  lcd.setTextSize(2);
  lcd.drawString("Hardware Vault", 120, 67);
}

void drawHomeIcon(uint8_t type, int cx, int cy) {
  const uint16_t ink = CYAN;
  if (type == 0) { // My Accounts: folder / records
    lcd.drawRoundRect(cx - 19, cy - 12, 38, 27, 4, ink);
    lcd.drawFastHLine(cx - 17, cy - 5, 34, ink);
    lcd.drawLine(cx - 12, cy - 16, cx + 2, cy - 16, ink);
    lcd.drawLine(cx - 12, cy - 16, cx - 8, cy - 12, ink);
    lcd.drawFastHLine(cx - 10, cy + 2, 20, ink);
  } else if (type == 1) { // Add Account: plus
    lcd.drawCircle(cx, cy, 18, ink);
    lcd.fillRoundRect(cx - 3, cy - 12, 6, 24, 2, ink);
    lcd.fillRoundRect(cx - 12, cy - 3, 24, 6, 2, ink);
  } else if (type == 2) { // Generate: spark / key
    lcd.drawCircle(cx - 5, cy, 9, ink);
    lcd.drawCircle(cx - 5, cy, 3, ink);
    lcd.drawFastHLine(cx + 4, cy, 20, ink);
    lcd.drawFastVLine(cx + 13, cy, 8, ink);
    lcd.drawFastVLine(cx + 20, cy, 5, ink);
    lcd.drawLine(cx + 7, cy - 11, cx + 13, cy - 17, ink);
    lcd.drawLine(cx + 13, cy - 17, cx + 19, cy - 11, ink);
    lcd.drawLine(cx + 19, cy - 11, cx + 13, cy - 5, ink);
    lcd.drawLine(cx + 13, cy - 5, cx + 7, cy - 11, ink);
  } else { // Settings: gear-like control
    lcd.drawCircle(cx, cy, 15, ink);
    lcd.drawCircle(cx, cy, 6, ink);
    for (int a = 0; a < 8; ++a) {
      float angle = a * 0.785398f;
      int x1 = cx + (int)(16 * cosf(angle));
      int y1 = cy + (int)(16 * sinf(angle));
      int x2 = cx + (int)(21 * cosf(angle));
      int y2 = cy + (int)(21 * sinf(angle));
      lcd.drawLine(x1, y1, x2, y2, ink);
    }
  }
}

void drawHomeTile(int x, int y, const char *label, uint8_t iconType) {
  lcd.fillRoundRect(x, y, 88, 82, 9, PANEL);
  lcd.drawRoundRect(x, y, 88, 82, 9, BORDER);
  drawHomeIcon(iconType, x + 44, y + 29);
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, PANEL);
  lcd.setTextSize(1);
  lcd.drawString(label, x + 44, y + 66);
}


void setScreenBrightness(uint8_t brightness) {
  // GPIO45 is wired directly to the TFT backlight control on this board.
  // LovyanGFX setBrightness() has no configured backlight pin here, so use
  // ESP32 LEDC PWM through Arduino's analogWrite() instead.
  screenBrightness = brightness;
  analogWrite(TFT_BL, screenBrightness);
}

void drawQuickSettingsDrawer() {
  // Draw over the home screen without changing the current screen.
  lcd.fillRoundRect(6, 7, 228, 158, 10, PANEL);
  lcd.drawRoundRect(6, 7, 228, 158, 10, BORDER);
  lcd.fillRoundRect(105, 13, 30, 3, 2, MUTED);

  const uint16_t onFill = lcd.color565(0, 105, 85);
  const uint16_t offFill = lcd.color565(48, 61, 78);
  // Keep each indicator independent: BT follows BLE HID, Wi-Fi follows AOA only.
  const uint16_t btFill = bleKeyboardStarted ? onFill : offFill;
  const uint16_t wifiFill = aoaActive ? onFill : offFill;

  // Three compact icon-only controls in one row. Only active controls are green.
  const int tileY = 25, tileW = 58, tileH = 42;
  const int btX = 23, wifiX = 91, powerX = 159;
  lcd.fillRoundRect(btX, tileY, tileW, tileH, 7, btFill);
  lcd.drawRoundRect(btX, tileY, tileW, tileH, 7, BORDER);
  lcd.fillRoundRect(wifiX, tileY, tileW, tileH, 7, wifiFill);
  lcd.drawRoundRect(wifiX, tileY, tileW, tileH, 7, BORDER);
  const uint16_t powerFill = powerOffConfirm
    ? lcd.color565(150, 35, 42)
    : offFill;
  lcd.fillRoundRect(powerX, tileY, tileW, tileH, 7, powerFill);
  lcd.drawRoundRect(powerX, tileY, tileW, tileH, 7, BORDER);

  // Bluetooth rune.
  const int bx = btX + tileW / 2, by = tileY + tileH / 2;
  lcd.drawLine(bx, by - 14, bx, by + 14, WHITE);
  lcd.drawLine(bx, by - 14, bx + 10, by - 5, WHITE);
  lcd.drawLine(bx + 10, by - 5, bx - 8, by + 9, WHITE);
  lcd.drawLine(bx - 8, by - 8, bx + 10, by + 5, WHITE);
  lcd.drawLine(bx + 10, by + 5, bx, by + 14, WHITE);

  // Wi-Fi arcs and signal dot.
  const int wx = wifiX + tileW / 2, wy = tileY + 27;
  lcd.drawArc(wx, wy, 17, 17, 225, 315, WHITE);
  lcd.drawArc(wx, wy, 11, 11, 225, 315, WHITE);
  lcd.drawArc(wx, wy, 5, 5, 225, 315, WHITE);
  lcd.fillCircle(wx, wy, 2, WHITE);

  // Power symbol: complete circular outline with a clean top opening.
  const int px = powerX + tileW / 2, py = tileY + tileH / 2 + 2;
  lcd.drawCircle(px, py, 12, WHITE);
  lcd.fillRect(px - 4, py - 15, 9, 7, powerFill);
  lcd.drawFastVLine(px, py - 16, 16, WHITE);

  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, PANEL);
  lcd.setTextSize(1);
  lcd.drawString("SCREEN BRIGHTNESS", 120, 82);
  lcd.fillRoundRect(24, 101, 192, 9, 4, BG);
  int knobX = 28 + ((int)screenBrightness * 184) / 255;
  lcd.fillRoundRect(24, 101, knobX - 24, 9, 4, CYAN);
  lcd.fillCircle(knobX, 105, 7, WHITE);
  lcd.drawCircle(knobX, 105, 7, CYAN);
  drawBatteryIndicator();
}

void handleQuickSettingsTouch(uint16_t x, uint16_t y) {
  quickDrawerOpenedAt = millis();
  if (y >= 25 && y <= 67) {
    if (x >= 18 && x <= 85) {
      if (bleKeyboardStarted) {
        bleKeyboard.end();
        bleKeyboardStarted = false;
        setStatus("Bluetooth turned off", 1800);
      } else {
        bleKeyboard.begin();
        bleKeyboardStarted = true;
        setStatus("Bluetooth on - pair your phone", 2200);
      }
      drawQuickSettingsDrawer();
      return;
    }
    if (x >= 88 && x <= 153) {
      if (aoaActive) {
        stopAOA();
        currentScreen = HOME_SCREEN;
        quickDrawerOpen = true;
        drawQuickSettingsDrawer();
      } else {
        quickDrawerOpen = false;
        startAOA(); // Starts the hotspot and opens the QR/PIN screen.
      }
      return;
    }
  }

  if (x >= 156 && x <= 220 && y >= 25 && y <= 67) {
    if (!powerOffConfirm) {
      // First tap arms shutdown and highlights the power tile red.
      powerOffConfirm = true;
      drawQuickSettingsDrawer();
    } else {
      // Second tap confirms and enters deep sleep.
      quickDrawerOpen = false;
      quickSliderDragging = false;
      enterVaultDeepSleep();
    }
    return;
  }

  if (y >= 94 && y <= 119) {
    quickSliderDragging = true;
    int clampedX = constrain((int)x, 28, 212);
    setScreenBrightness((uint8_t)map(clampedX, 28, 212, 0, 255));
    drawQuickSettingsDrawer();
    return;
  }

  if (y > 164 || y < 15) {
    quickDrawerOpen = false;
    quickSliderDragging = false;
    powerOffConfirm = false;
    drawHomeScreen();
  }
}

void drawHomeScreen() {
  drawHeader("HOME");
  drawVaultBrand();

  // Four square-style touch tiles in a balanced 2 x 2 layout.
  drawHomeTile(20, 91, "MY ACCOUNTS", 0);
  drawHomeTile(132, 91, "ADD ACCOUNT", 1);
  drawHomeTile(20, 181, "GENERATE", 2);
  drawHomeTile(132, 181, "SETTINGS", 3);

  lcd.setTextDatum(middle_center);
  lcd.setTextColor(MUTED, BG);
  lcd.setTextSize(1);
  lcd.drawString(aoaActive ? "AOA hotspot active" : (vaultStorageReady ? "Encrypted storage ready" : "Storage unavailable"), 120, 280);
  if (bleKeyboardStarted) lcd.drawString(bleKeyboard.isConnected() ? "Bluetooth connected" : "Bluetooth on - pair your phone", 120, 296);
}



bool initVaultConfig() {
  Preferences p;
  if (!p.begin("vaultcfg", false)) return false;
  String stored = p.getString("pin", "");
  if (stored.length() == 4) vaultPIN = stored;
  else {
    vaultPIN = DEFAULT_DEV_PIN;
    if (p.putString("pin", vaultPIN) != vaultPIN.length()) { p.end(); return false; }
  }
  p.end();
  Serial.printf("PIN config: %s; stored length=%u digits\\n", vaultPIN.length() == 4 ? "loaded" : "invalid", (unsigned)vaultPIN.length());
  return true;
}
bool verifyVaultPIN(const String &candidate) {
  return vaultConfigReady && candidate.length() == 4 && candidate == vaultPIN;
}
bool saveVaultPIN(const String &candidate) {
  if (candidate.length() != 4) return false;
  Preferences p;
  if (!p.begin("vaultcfg", false)) return false;
  size_t n = p.putString("pin", candidate);
  p.end();
  if (n == 0) {
    Serial.println("PIN config: NVS write failed.");
    return false;
  }
  vaultPIN = candidate;
  Serial.printf("PIN config: updated in NVS (%u digits).\\n", (unsigned)candidate.length());
  return true;
}
void drawSettingsTile(int x, int y, const char *label, uint8_t iconType, uint16_t fill) {
  const uint16_t ink = CYAN;
  lcd.fillRoundRect(x, y, 96, 74, 9, fill);
  lcd.drawRoundRect(x, y, 96, 74, 9, BORDER);
  const int cx = x + 48, cy = y + 25;

  if (iconType == 0) { // PIN / shield
    lcd.drawLine(cx, cy - 17, cx + 14, cy - 11, ink);
    lcd.drawLine(cx + 14, cy - 11, cx + 12, cy + 5, ink);
    lcd.drawLine(cx + 12, cy + 5, cx, cy + 16, ink);
    lcd.drawLine(cx, cy + 16, cx - 12, cy + 5, ink);
    lcd.drawLine(cx - 12, cy + 5, cx - 14, cy - 11, ink);
    lcd.drawLine(cx - 14, cy - 11, cx, cy - 17, ink);
    lcd.drawCircle(cx, cy, 3, ink);
  } else if (iconType == 1) { // System details / info
    lcd.drawCircle(cx, cy, 16, ink);
    lcd.fillCircle(cx, cy - 8, 2, ink);
    lcd.drawFastVLine(cx, cy - 2, 13, ink);
  } else if (iconType == 2) { // Bluetooth
    lcd.drawLine(cx, cy - 17, cx, cy + 17, ink);
    lcd.drawLine(cx, cy - 17, cx + 12, cy - 6, ink);
    lcd.drawLine(cx + 12, cy - 6, cx - 10, cy + 10, ink);
    lcd.drawLine(cx - 10, cy - 10, cx + 12, cy + 6, ink);
    lcd.drawLine(cx + 12, cy + 6, cx, cy + 17, ink);
  } else if (iconType == 3) { // Wi-Fi / AOA
    lcd.drawArc(cx, cy + 9, 17, 17, 225, 315, ink);
    lcd.drawArc(cx, cy + 9, 11, 11, 225, 315, ink);
    lcd.drawArc(cx, cy + 9, 5, 5, 225, 315, ink);
    lcd.fillCircle(cx, cy + 9, 2, ink);
  } else if (iconType == 4) { // Lock
    lcd.drawRoundRect(cx - 13, cy - 1, 26, 19, 4, ink);
    lcd.drawArc(cx, cy - 2, 9, 9, 180, 360, ink);
    lcd.fillCircle(cx, cy + 7, 2, ink);
  } else { // Back
    lcd.drawFastHLine(cx - 15, cy, 27, ink);
    lcd.drawLine(cx - 15, cy, cx - 5, cy - 10, ink);
    lcd.drawLine(cx - 15, cy, cx - 5, cy + 10, ink);
  }

  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, fill);
  lcd.setTextSize(1);
  lcd.drawString(label, cx, y + 58);
}

void drawSettingsScreen() {
  drawHeader("SETTINGS");
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, BG);
  lcd.setTextSize(2);
  lcd.drawString("SETTINGS", 120, 22);

  const uint16_t activeFill = lcd.color565(0, 105, 85);
  const uint16_t lockFill = lcd.color565(75, 38, 45);
  drawSettingsTile(16, 45, "CHANGE PIN", 0, PANEL);
  drawSettingsTile(128, 45, "SYSTEM INFO", 1, PANEL);
  drawSettingsTile(16, 127, bleKeyboardStarted ? "BT ON" : "BLUETOOTH", 2, bleKeyboardStarted ? activeFill : PANEL);
  drawSettingsTile(128, 127, aoaActive ? "AOA ON" : "AOA / WIFI", 3, aoaActive ? activeFill : PANEL);
  drawSettingsTile(16, 209, "LOCK VAULT", 4, lockFill);
  drawSettingsTile(128, 209, "BACK", 5, PANEL);
}
void drawChangePINScreen() {
  drawHeader("CHANGE PIN");
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, BG);
  lcd.setTextSize(2);
  if (pinChangeStep == 0) {
    lcd.drawString("ENTER CURRENT PIN", 120, 57);
  } else if (pinChangeStep == 1) {
    lcd.drawString("ENTER NEW 4-DIGIT", 120, 48);
    lcd.drawString("PIN", 120, 68);
  } else {
    lcd.drawString("CONFIRM NEW PIN", 120, 57);
  }

  String entered = pinChangeStep == 0 ? pinOldInput : (pinChangeStep == 1 ? pinNewInput : pinConfirmInput);
  String masked = "";
  for (size_t i = 0; i < 4; ++i) {
    if (i < entered.length()) masked += '*';
    else masked += '_';
  }
  if (entered.length() && pinPreviewUntil != 0 && (int32_t)(pinPreviewUntil - millis()) > 0) {
    masked.setCharAt(entered.length() - 1, entered[entered.length() - 1]);
  }

  const uint16_t inputFill = lcd.color565(18, 28, 42);
  lcd.fillRoundRect(20, 82, 200, 30, 5, inputFill);
  lcd.drawRoundRect(20, 82, 200, 30, 5, CYAN);
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(WHITE, inputFill);
  lcd.setTextSize(2);
  lcd.drawString(masked, 120, 97);

  const char *keys[4][3]={{"1","2","3"},{"4","5","6"},{"7","8","9"},{"C","0","<"}};
  int xs[3]={20,92,164}, ys[4]={119,154,189,224};
  for(int r=0;r<4;r++) for(int c=0;c<3;c++) drawButton(xs[c],ys[r],56,29,keys[r][c],PANEL,WHITE);

  // Large icon-only actions: cancel on the left, continue/save on the right.
  const uint16_t cancelFill = lcd.color565(105, 35, 45);
  const uint16_t nextFill = lcd.color565(0, 105, 125);
  lcd.fillRoundRect(20, 265, 92, 36, 7, cancelFill);
  lcd.drawRoundRect(20, 265, 92, 36, 7, BORDER);
  lcd.drawLine(56, 275, 76, 291, WHITE);
  lcd.drawLine(76, 275, 56, 291, WHITE);

  lcd.fillRoundRect(128, 265, 92, 36, 7, nextFill);
  lcd.drawRoundRect(128, 265, 92, 36, 7, BORDER);
  lcd.drawLine(150, 283, 177, 283, WHITE);
  lcd.fillTriangle(177, 275, 190, 283, 177, 291, WHITE);

  if(settingsMessage.length()) {
    lcd.setTextDatum(middle_center);
    lcd.setTextSize(1);
    lcd.setTextColor(RED, BG);
    lcd.drawString(settingsMessage, 120, 114);
  }
}
void drawSystemInfoScreen() {
  drawHeader("SYSTEM DETAILS");
  const uint16_t card = PANEL;
  const uint16_t accent = CYAN;
  const uint16_t dim = MUTED;
  char line[72];

  // Compact information rows. SD card occupies the previously unused top row.
  auto infoRow = [&](int y, const char *label, const char *value, uint8_t iconType) {
    lcd.fillRoundRect(10, y, 220, 34, 5, card);
    lcd.drawRoundRect(10, y, 220, 34, 5, BORDER);
    if (iconType == 0) { // SD card
      lcd.drawRoundRect(18, y + 7, 17, 21, 2, accent);
      lcd.drawLine(21,y+11,21,y+16,accent);
      lcd.drawLine(25,y+11,25,y+16,accent);
      lcd.drawLine(29,y+11,29,y+16,accent);
      lcd.drawLine(21,y+21,32,y+21,accent);
    } else if (iconType == 1) { // SRAM chip
      lcd.drawRoundRect(18, y + 9, 18, 16, 2, accent);
      lcd.drawLine(22,y+13,32,y+13,accent);
      lcd.drawLine(22,y+17,32,y+17,accent);
      lcd.drawLine(22,y+21,28,y+21,accent);
    } else if (iconType == 2) { // RTC clock
      lcd.drawCircle(27, y + 17, 9, accent);
      lcd.drawLine(27,y+17,27,y+11,accent);
      lcd.drawLine(27,y+17,32,y+19,accent);
    } else { // Flash storage
      lcd.drawRoundRect(18, y + 9, 18, 16, 2, accent);
      lcd.drawLine(21,y+13,32,y+13,accent);
      lcd.drawLine(21,y+17,32,y+17,accent);
      lcd.drawLine(21,y+21,28,y+21,accent);
    }
    lcd.setTextDatum(middle_left);
    lcd.setTextColor(WHITE, card);
    lcd.setTextSize(1);
    lcd.drawString(label, 44, y + 11);
    lcd.setTextColor(dim, card);
    lcd.drawString(value, 44, y + 24);
  };

  if (vaultStorageReady) {
    const uint64_t sdCardBytes = SD_MMC.cardSize();
    const uint64_t sdTotalBytes = SD_MMC.totalBytes();
    const uint64_t sdUsedBytes = SD_MMC.usedBytes();
    const uint64_t sdFreeBytes = sdTotalBytes > sdUsedBytes ? sdTotalBytes - sdUsedBytes : 0;
    snprintf(line, sizeof(line), "Card %llu GB | Free %llu MB",
             (unsigned long long)(sdCardBytes / 1073741824ULL),
             (unsigned long long)(sdFreeBytes / 1048576ULL));
  } else {
    snprintf(line, sizeof(line), "Not mounted / not detected");
  }
  infoRow(43, "SD CARD", line, 0);

  const uint32_t sramTotal = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
  const uint32_t sramFree = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  snprintf(line, sizeof(line), "Free %lu KB / Total %lu KB",
           (unsigned long)(sramFree/1024), (unsigned long)(sramTotal/1024));
  infoRow(80, "SRAM - internal", line, 1);

#ifdef MALLOC_CAP_RTCRAM
  const uint32_t rtcTotal = heap_caps_get_total_size(MALLOC_CAP_RTCRAM);
  const uint32_t rtcFree = heap_caps_get_free_size(MALLOC_CAP_RTCRAM);
  snprintf(line, sizeof(line), "Free %lu KB / Total %lu KB",
           (unsigned long)(rtcFree/1024), (unsigned long)(rtcTotal/1024));
  if (rtcTotal == 0) snprintf(line, sizeof(line), "Not exposed by this core");
#else
  snprintf(line, sizeof(line), "Not exposed by this core");
#endif
  infoRow(117, "RTC SRAM", line, 2);

  const uint32_t flashTotal = ESP.getFlashChipSize();
  const uint32_t otaFree = ESP.getFreeSketchSpace();
  snprintf(line, sizeof(line), "Chip %lu MB | OTA free %lu KB",
           (unsigned long)(flashTotal/1048576), (unsigned long)(otaFree/1024));
  infoRow(154, "External SPI Flash", line, 3);

  bool credentialsOk = vaultStorageReady && loadVaultAccounts();
  lcd.fillRoundRect(10, 199, 220, 55, 6, card);
  lcd.drawRoundRect(10, 199, 220, 55, 6, BORDER);
  // Key icon and count only; omit the descriptive label.
  lcd.drawCircle(91, 226, 10, accent);
  lcd.drawCircle(91, 226, 4, accent);
  lcd.drawLine(101,226,121,226,accent);
  lcd.drawLine(114,226,114,231,accent);
  lcd.drawLine(120,226,120,230,accent);
  lcd.setTextDatum(middle_left);
  lcd.setTextColor(credentialsOk ? accent : RED, card);
  lcd.setTextSize(3);
  snprintf(line, sizeof(line), "%u", credentialsOk ? vaultAccountCount : 0);
  lcd.drawString(credentialsOk ? line : "--", 137, 226);

  // Icon-only back control.
  lcd.fillRoundRect(99, 270, 42, 38, 7, PANEL);
  lcd.drawRoundRect(99, 270, 42, 38, 7, BORDER);
  lcd.drawLine(126,289,112,289,WHITE);
  lcd.drawLine(112,289,119,282,WHITE);
  lcd.drawLine(112,289,119,296,WHITE);
}

void handleSettingsTouch(uint16_t x, uint16_t y) {
  if (x >= 16 && x <= 112 && y >= 45 && y <= 119) {
    pinOldInput = ""; pinNewInput = ""; pinConfirmInput = "";
    pinChangeStep = 0; pinPreviewUntil = 0; settingsMessage = "";
    currentScreen = CHANGE_PIN_SCREEN; lastActivity = millis();
    drawChangePINScreen(); return;
  }
  if (x >= 128 && x <= 224 && y >= 45 && y <= 119) {
    currentScreen = SYSTEM_INFO_SCREEN; lastActivity = millis();
    drawSystemInfoScreen(); return;
  }
  if (x >= 16 && x <= 112 && y >= 127 && y <= 201) {
    if (bleKeyboardStarted) {
      bleKeyboard.end(); bleKeyboardStarted = false;
      setStatus("Bluetooth turned off", 2000);
      Serial.println("BLE HID stopped from Settings.");
    } else {
      bleKeyboard.begin(); bleKeyboardStarted = true;
      setStatus("Bluetooth on - pair your phone", 2200);
      Serial.println("BLE HID started from Settings.");
    }
    lastActivity = millis(); drawSettingsScreen(); return;
  }
  if (x >= 128 && x <= 224 && y >= 127 && y <= 201) {
    if (aoaActive) {
      stopAOA();
      currentScreen = SETTINGS_SCREEN;
      drawSettingsScreen();
    } else {
      startAOA(); // Starts hotspot and opens the AOA QR/PIN screen.
    }
    lastActivity = millis(); return;
  }
  if (x >= 16 && x <= 112 && y >= 209 && y <= 283) {
    lockVault(); return;
  }
  if (x >= 128 && x <= 224 && y >= 209 && y <= 283) {
    currentScreen = HOME_SCREEN; lastActivity = millis();
    drawHomeScreen(); return;
  }
}

void handleChangePINTouch(uint16_t x,uint16_t y) {
  // Cancel (X) returns to Settings without changing the stored PIN.
  if (y >= 265 && y <= 301 && x >= 20 && x <= 112) {
    pinOldInput = ""; pinNewInput = ""; pinConfirmInput = "";
    pinChangeStep = 0; pinPreviewUntil = 0; settingsMessage = "";
    currentScreen = SETTINGS_SCREEN;
    lastActivity = millis();
    drawSettingsScreen();
    return;
  }

  String *v=pinChangeStep==0?&pinOldInput:(pinChangeStep==1?&pinNewInput:&pinConfirmInput);
  int col=x<76?0:(x<148?1:(x<=220?2:-1));
  int row=y<149?0:(y<184?1:(y<219?2:(y<254?3:-1)));
  if(col>=0&&row>=0){
    bool digitAdded = false;
    if(row<3){const char d[3][3]={{'1','2','3'},{'4','5','6'},{'7','8','9'}};if(v->length()<4){*v+=d[row][col];digitAdded=true;}}
    else if(col==0){*v="";pinPreviewUntil=0;}
    else if(col==1&&v->length()<4){*v+='0';digitAdded=true;}
    else if(col==2&&v->length()){v->remove(v->length()-1);pinPreviewUntil=0;}
    if(digitAdded)pinPreviewUntil=millis()+PIN_PREVIEW_MS;
    settingsMessage = "";
    drawChangePINScreen();return;
  }

  // Continue (▶) validates the current step or saves the confirmed PIN.
  if(y>=265&&y<=301&&x>=128&&x<=220){
    pinPreviewUntil=0;
    if(v->length()!=4)settingsMessage="Enter exactly 4 digits";
    else if(pinChangeStep==0){if(!verifyVaultPIN(pinOldInput))settingsMessage="Current PIN is incorrect";else{pinChangeStep=1;settingsMessage="";}}
    else if(pinChangeStep==1){pinChangeStep=2;settingsMessage="";}
    else if(pinNewInput!=pinConfirmInput){pinChangeStep=1;pinConfirmInput="";settingsMessage="PINs do not match";}
    else if(saveVaultPIN(pinNewInput)){pinOldInput="";pinNewInput="";pinConfirmInput="";pinChangeStep=0;currentScreen=SETTINGS_SCREEN;drawSettingsScreen();setStatus("PIN updated",2000);return;}
    else settingsMessage="Could not save PIN";
    drawChangePINScreen();
  }
}

void handleSystemInfoTouch(uint16_t x,uint16_t y) {
  if (x >= 95 && x <= 145 && y >= 267 && y <= 311) {
    currentScreen = SETTINGS_SCREEN;
    drawSettingsScreen();
  }
}












static void secureClearGeneratedPassword() {
  volatile char *p = generatedPassword;
  for (size_t i = 0; i < sizeof(generatedPassword); ++i) p[i] = 0;
  generatedPasswordReady = false;
}
static uint32_t secureRandomBelow(uint32_t upperExclusive) {
  const uint32_t threshold = (uint32_t)(-upperExclusive) % upperExclusive;
  uint32_t value;
  do { value = esp_random(); } while (value < threshold);
  return value % upperExclusive;
}
static void generateSecurePassword() {
  // Define individual character sets
  static const char upper[]   = "ABCDEFGHJKLMNPQRSTUVWXYZ";
  static const char lower[]   = "abcdefghijkmnopqrstuvwxyz";
  static const char numbers[] = "23456789";
  static const char symbols[] = "!@#$%&*_-";
  static const char fullAlphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789!@#$%&*_-";
  
  const uint32_t upperLen = sizeof(upper) - 1;
  const uint32_t lowerLen = sizeof(lower) - 1;
  const uint32_t numLen   = sizeof(numbers) - 1;
  const uint32_t symLen   = sizeof(symbols) - 1;
  const uint32_t fullLen  = sizeof(fullAlphabet) - 1;

  secureClearGeneratedPassword();

  // 1. Guarantee at least one character from each required category
  generatedPassword[0] = upper[secureRandomBelow(upperLen)];
  generatedPassword[1] = lower[secureRandomBelow(lowerLen)];
  generatedPassword[2] = numbers[secureRandomBelow(numLen)];
  generatedPassword[3] = symbols[secureRandomBelow(symLen)];

  // 2. Fill the remaining 8 slots randomly from the full alphabet (total 12 chars)
  for (size_t i = 4; i < 12; ++i) {
    generatedPassword[i] = fullAlphabet[secureRandomBelow(fullLen)];
  }
  generatedPassword[12] = '\0';

  // 3. Shuffle the characters using a Fisher-Yates shuffle so the 
  // guaranteed types aren't always locked into the first 4 positions.
  for (size_t i = 12 - 1; i > 0; --i) {
    size_t j = secureRandomBelow(i + 1);
    char temp = generatedPassword[i];
    generatedPassword[i] = generatedPassword[j];
    generatedPassword[j] = temp;
  }

  generatedPasswordReady = true; generatedPasswordCustom = false;
}
static void generateCustomPassword() {
  static const char *sets[4] = {"ABCDEFGHJKLMNPQRSTUVWXYZ","abcdefghijkmnopqrstuvwxyz","23456789","!@#$%&*_-"};
  bool use[4] = {customUseUpper,customUseLower,customUseNumbers,customUseSymbols};
  size_t lens[4] = {24,25,8,9}; char alphabet[80]; size_t alen=0,count=0;
  secureClearGeneratedPassword();
  for(int s=0;s<4;++s) if(use[s]) { for(size_t j=0;j<lens[s];++j) alphabet[alen++]=sets[s][j]; generatedPassword[count++]=sets[s][secureRandomBelow(lens[s])]; }
  if(!count||customPasswordLength<count||customPasswordLength>32){setStatus("Select character types",1800);drawPasswordConfigScreen();return;}
  for(size_t i=count;i<customPasswordLength;++i)generatedPassword[i]=alphabet[secureRandomBelow(alen)];
  generatedPassword[customPasswordLength]='\0';
  for(size_t i=customPasswordLength-1;i>0;--i){size_t j=secureRandomBelow(i+1);char t=generatedPassword[i];generatedPassword[i]=generatedPassword[j];generatedPassword[j]=t;}
  memset(alphabet,0,sizeof(alphabet));generatedPasswordReady=true;generatedPasswordCustom=true;
}
static void openGeneratedPasswordSaveForm() {
  if (!generatedPasswordReady) { setStatus("Generate a password first", 1800); drawGenerateScreen(); return; }
  editSite = ""; editUser = ""; editPassword = String(generatedPassword);
  editField = 0; editingExistingAccount = false; passwordVisible = false;
  keyboardShift = false; keyboardSymbols = false;
  currentScreen = ADD_ACCOUNT_SCREEN; lastActivity = millis(); drawAddAccountScreen();
}
void drawPasswordModeScreen(){drawHeader("PASSWORD OPTIONS");lcd.setTextDatum(middle_center);lcd.setTextColor(MUTED,BG);lcd.setTextSize(1);lcd.drawString("Choose how to create your password",120,72);drawButton(20,105,200,52,"DEFAULT-12 CHAR",lcd.color565(0,105,70));drawButton(20,174,200,52,"CUSTOM",lcd.color565(0,105,125));drawButton(20,254,200,38,"BACK",PANEL);}
void handlePasswordModeTouch(uint16_t x,uint16_t y){if(x<20||x>220)return;if(y>=105&&y<=157){generateSecurePassword();currentScreen=GENERATE_SCREEN;lastActivity=millis();drawGenerateScreen();return;}if(y>=174&&y<=226){currentScreen=PASSWORD_CONFIG_SCREEN;lastActivity=millis();drawPasswordConfigScreen();return;}if(y>=254&&y<=292){currentScreen=HOME_SCREEN;lastActivity=millis();drawHomeScreen();return;}}
void drawPasswordConfigScreen(){drawHeader("CUSTOM PASSWORD");lcd.setTextDatum(middle_center);lcd.setTextColor(WHITE,BG);lcd.setTextSize(1);lcd.drawString("LENGTH",120,62);drawButton(24,75,54,34,"-",PANEL);lcd.setTextColor(CYAN,BG);lcd.setTextSize(2);lcd.drawString(String(customPasswordLength),120,92);drawButton(162,75,54,34,"+",PANEL);const char*labels[4]={"Uppercase A-Z","Lowercase a-z","Numbers 0-9","Symbols !@#$"};bool on[4]={customUseUpper,customUseLower,customUseNumbers,customUseSymbols};for(int i=0;i<4;++i){int y=119+i*34;lcd.fillRoundRect(14,y,212,29,5,PANEL);lcd.setTextDatum(middle_left);lcd.setTextColor(WHITE,PANEL);lcd.setTextSize(1);lcd.drawString(labels[i],22,y+15);drawButton(166,y+2,52,25,on[i]?"ON":"OFF",on[i]?lcd.color565(0,105,70):lcd.color565(100,40,40));}drawButton(12,264,132,38,"GENERATE",lcd.color565(0,105,70));drawButton(154,264,74,38,"BACK",PANEL);}
void handlePasswordConfigTouch(uint16_t x,uint16_t y){if(y>=75&&y<=109){if(x>=24&&x<=78&&customPasswordLength>4)customPasswordLength--;else if(x>=162&&x<=216&&customPasswordLength<32)customPasswordLength++;lastActivity=millis();drawPasswordConfigScreen();return;}if(y>=119&&y<=248&&x>=166&&x<=218){int row=(y-119)/34;bool*f[4]={&customUseUpper,&customUseLower,&customUseNumbers,&customUseSymbols};int active=(int)customUseUpper+(int)customUseLower+(int)customUseNumbers+(int)customUseSymbols;if(*f[row]&&active==1){setStatus("Keep at least one type ON",1800);drawPasswordConfigScreen();return;}*f[row]=!*f[row];lastActivity=millis();drawPasswordConfigScreen();return;}if(y>=264&&y<=302){if(x>=12&&x<=144){generateCustomPassword();if(generatedPasswordReady){currentScreen=GENERATE_SCREEN;lastActivity=millis();drawGenerateScreen();}return;}if(x>=154&&x<=228){currentScreen=PASSWORD_MODE_SCREEN;lastActivity=millis();drawPasswordModeScreen();return;}}}
void drawGenerateScreen() {
  drawHeader("GENERATE PASSWORD");
  lcd.setTextDatum(middle_center); lcd.setTextColor(MUTED, BG); lcd.setTextSize(1);
  lcd.drawString("Secure random password (" + String(strlen(generatedPassword)) + " characters)", 120, 65);
  lcd.fillRoundRect(10, 88, 220, 44, 6, PANEL); lcd.drawRoundRect(10, 88, 220, 44, 6, BORDER);
  lcd.setTextColor(WHITE, PANEL); lcd.setTextSize(2);
  lcd.drawString(generatedPasswordReady ? String(generatedPassword) : String("----------"), 120, 110);
  //lcd.setTextColor(MUTED, BG); lcd.setTextSize(1);
  //lcd.drawString("Focus the password field on your phone", 120, 153);
  drawButton(12, 177, 102, 38, "PASS BT", lcd.color565(0, 105, 125));
  drawButton(126, 177, 102, 38, "SAVE", lcd.color565(0, 105, 70));
  drawButton(12, 226, 102, 36, "REGEN.", PANEL);
  drawButton(126, 226, 102, 36, "CANCEL", lcd.color565(120, 35, 40));
  drawButton(65, 270, 110, 32, bleKeyboardStarted ? "BT ON" : "BT ON", bleKeyboardStarted ? lcd.color565(0, 105, 70) : PANEL, WHITE);
  lcd.setTextColor(statusMessage.length() && (int32_t)(millis() - statusUntil) < 0 ? GREEN : MUTED, BG);
  lcd.setTextSize(1);
  lcd.drawString(statusMessage.length() && (int32_t)(millis() - statusUntil) < 0
                   ? statusMessage : "PASS BT types only; SAVE stores password", 120, 311);
}
void handleGenerateTouch(uint16_t x, uint16_t y) {
  if (y >= 177 && y <= 215) {
    if (x >= 12 && x <= 114) {
      if (!generatedPasswordReady) { setStatus("No password generated", 1800); drawGenerateScreen(); return; }
      if (!bleKeyboardStarted) {
        setStatus("Tap BT ON to turn on", 2600);
        drawGenerateScreen();
        return;
      }
      if (!bleKeyboard.isConnected()) {
        setStatus("Not paired - pair Vault in phone Bluetooth", 2800);
        drawGenerateScreen();
        return;
      }
      bleKeyboard.print(String(generatedPassword));
      lastActivity = millis();
      setStatus("Password sent over Bluetooth", 1800);
      drawGenerateScreen();
      return;
    }
    if (x >= 126 && x <= 228) { openGeneratedPasswordSaveForm(); return; }
  }
  if (y >= 226 && y <= 264) {
    if (x >= 12 && x <= 114) { if(generatedPasswordCustom)generateCustomPassword();else generateSecurePassword();lastActivity=millis();drawGenerateScreen();return;}
    if (x >= 126 && x <= 228) { secureClearGeneratedPassword(); currentScreen = HOME_SCREEN; lastActivity = millis(); drawHomeScreen(); return; }
  }
  if (y >= 270 && y <= 304 && x >= 65 && x <= 175) {
    if (!bleKeyboardStarted) {
      bleKeyboard.begin();
      bleKeyboardStarted = true;
      Serial.println("BLE HID keyboard started from Generate Password screen.");
      setStatus("Bluetooth on - pair your phone", 2800);
    } else if (bleKeyboard.isConnected()) {
      setStatus("Bluetooth connected", 1800);
    } else {
      setStatus("Bluetooth on - pair your phone", 2400);
    }
    lastActivity = millis();
    drawGenerateScreen();
    return;
  }
}

void drawAccountsScreen() {
  drawHeader("MY ACCOUNTS");
  if (!vaultStorageReady) {
    lcd.setTextDatum(middle_center); lcd.setTextColor(RED, BG); lcd.setTextSize(1);
    lcd.drawString("microSD storage unavailable", 120, 110);
  } else if (!loadVaultAccounts()) {
    lcd.setTextDatum(middle_center); lcd.setTextSize(1);
    lcd.setTextColor(vaultFileInvalid ? RED : MUTED, BG);
    lcd.drawString(vaultFileInvalid ? "Stored file invalid - preserved" : "No accounts saved yet", 120, 100);
    lcd.setTextColor(MUTED, BG);
    lcd.drawString("Tap Add Account from home", 120, 122);
  } else {
    lcd.setTextDatum(middle_left);
    lcd.setTextSize(1);
    lcd.setTextColor(MUTED, BG);
    lcd.drawString("Select an account", 14, 53);
    const uint8_t pageCount = (vaultAccountCount + ACCOUNTS_PER_PAGE - 1) / ACCOUNTS_PER_PAGE;
    if (accountsPage >= pageCount && pageCount > 0) accountsPage = pageCount - 1;
    const uint16_t first = accountsPage * ACCOUNTS_PER_PAGE;
    const uint16_t last = min((uint16_t)vaultAccountCount, (uint16_t)(first + ACCOUNTS_PER_PAGE));
    for (uint16_t i = first; i < last; i++) {
      int y = 60 + (i - first) * 27;
      lcd.fillRoundRect(12, y, 216, 24, 5, PANEL);
      lcd.drawRoundRect(12, y, 216, 24, 5, BORDER);
      lcd.setTextColor(WHITE, PANEL);
      lcd.setTextDatum(middle_left);
      String label = String(i + 1) + ". " + vaultAccounts[i].site;
      if (label.length() > 25) label = label.substring(0, 24) + "…";
      lcd.drawString(label, 20, y + 12);
    }
    // Page controls keep every saved account reachable on the 240x320 display.
    drawButton(12, 252, 70, 22, "PREV", PANEL);
    lcd.setTextDatum(middle_center);
    lcd.setTextColor(MUTED, BG);
    lcd.setTextSize(1);
    lcd.drawString(String(accountsPage + 1) + "/" + String(max((uint8_t)1, pageCount)), 120, 263);
    drawButton(158, 252, 70, 22, "NEXT", PANEL);
  }
  drawButton(12, 278, 102, 32, "BACK", PANEL);
  drawButton(126, 278, 102, 32, "ADD NEW", lcd.color565(0, 105, 125));
}

void drawAccountDetailScreen() {
  drawHeader("ACCOUNT DETAILS");
  if (selectedAccount < 0 || selectedAccount >= vaultAccountCount) {
    lcd.setTextDatum(middle_center); lcd.setTextColor(RED, BG); lcd.setTextSize(1);
    lcd.drawString("No account selected", 120, 110);
  } else {
    VaultAccount &a = vaultAccounts[selectedAccount];
    lcd.setTextDatum(middle_center);
    lcd.setTextColor(CYAN, BG); lcd.setTextSize(2);
    String site = a.site;
    if (site.length() > 18) site = site.substring(0, 17) + "…";
    lcd.drawString(site, 120, 58);

    // Keep credential text in a fixed left-aligned area. The P buttons sit
    // separately at the right and cannot push or clip the first characters.
    lcd.setTextDatum(middle_left);
    lcd.setTextColor(MUTED, BG); lcd.setTextSize(1);
    lcd.drawString("USERNAME", 12, 91);
    lcd.setTextColor(WHITE, BG); lcd.setTextSize(1);
    String user = a.user;
    while (user.length() > 0 && lcd.textWidth(user) > 168) user.remove(user.length() - 1);
    lcd.fillRect(10, 96, 174, 22, BG);
    lcd.drawString(user, 12, 106);

    lcd.setTextColor(MUTED, BG); lcd.setTextSize(1);
    lcd.drawString(passwordVisible ? "PASSWORD (VISIBLE)" : "PASSWORD (HIDDEN)", 12, 130);
    lcd.setTextColor(WHITE, BG); lcd.setTextSize(2);
    String pass = passwordVisible ? a.password : String("****************");
    while (pass.length() > 0 && lcd.textWidth(pass) > 168) pass.remove(pass.length() - 1);
    lcd.fillRect(10, 140, 174, 22, BG);
    lcd.drawString(pass, 12, 150);

    //drawButton(190, 85, 38, 29, "P", PANEL);
    drawButton(190, 85, 38, 29, "P", lcd.color565(0, 105, 70));
    drawButton(190, 129, 38, 29, "P", lcd.color565(0, 105, 70));
    drawButton(12, 165, 134, 31, passwordVisible ? "HIDE PASS" : "SHOW PASS", PANEL);
    drawButton(154, 165, 70, 31, "EDIT", PANEL);
    drawButton(12, 207, 104, 31, "DELETE", lcd.color565(120, 35, 40), WHITE);
    drawButton(124, 207, 104, 31, "BT", bleKeyboardStarted ? lcd.color565(0, 105, 70) : PANEL, WHITE);
    if (statusMessage.length() > 0 && (int32_t)(millis() - statusUntil) < 0) {
      lcd.setTextDatum(middle_center);
      lcd.setTextColor(GREEN, BG);
      lcd.setTextSize(1);
      lcd.drawString(statusMessage, 120, 253);
    }
    lcd.setTextDatum(middle_center); lcd.setTextColor(MUTED, BG); lcd.setTextSize(1);
    //lcd.drawString("Focus a field on your phone, then tap P", 120, 250);
  }
  drawButton(20, 272, 200, 35, "BACK TO LIST", PANEL);
}

void pasteCredentialOverBLE(const String &credential, const char *label) {
  if (currentScreen != ACCOUNT_DETAIL_SCREEN ||
      selectedAccount < 0 || selectedAccount >= vaultAccountCount) return;
  if (!bleKeyboardStarted || !bleKeyboard.isConnected()) {
    setStatus("Pair BLE keyboard first", 2200);
    Serial.println("BLE paste unavailable: keyboard is not connected.");
    drawAccountDetailScreen();
    return;
  }
  if (credential.length() == 0) {
    setStatus("Credential is empty", 1800);
    drawAccountDetailScreen();
    return;
  }
  bleKeyboard.print(credential);
  lastActivity = millis();
  Serial.printf("BLE HID: sent %s to the focused field.\n", label);
  setStatus("Credential sent over BLE", 1500);
  drawAccountDetailScreen();
}

void drawDeleteConfirmScreen() {
  drawHeader("DELETE ACCOUNT?");
  lcd.setTextDatum(middle_center); lcd.setTextColor(WHITE, BG); lcd.setTextSize(1);
  if (selectedAccount >= 0 && selectedAccount < vaultAccountCount) {
    String site = vaultAccounts[selectedAccount].site;
    if (site.length() > 25) site = site.substring(0, 24) + "…";
    lcd.drawString("Delete: " + site + "?", 120, 105);
    lcd.setTextColor(RED, BG);
    lcd.drawString("This cannot be undone.", 120, 132);
    lcd.setTextColor(MUTED, BG);
    //lcd.drawString("Keep at least one account in this stage.", 120, 157);
  }
  drawButton(12, 205, 102, 42, "CANCEL", PANEL);
  drawButton(126, 205, 102, 42, "DELETE", lcd.color565(140, 25, 35), WHITE);
}

static void drawKey(int x, int y, int w, int h, const String &label) {
  lcd.fillRoundRect(x, y, w, h, 3, PANEL);
  lcd.drawRoundRect(x, y, w, h, 3, BORDER);
  lcd.setTextDatum(middle_center); lcd.setTextColor(WHITE, PANEL); lcd.setTextSize(1);
  lcd.drawString(label, x + w/2, y + h/2);
}

void drawAddAccountScreen() {
  drawHeader(editingExistingAccount ? "EDIT ACCOUNT" : "ADD ACCOUNT");
  String fields[3] = {editSite, editUser, editPassword};
  const char *names[3] = {"SITE", "USER", "PASS"};
  for (int i = 0; i < 3; i++) {
    int y = 48 + i * 25;
    uint16_t fill = (editField == i) ? lcd.color565(0, 75, 90) : PANEL;
    lcd.fillRoundRect(6, y, 228, 22, 4, fill);
    lcd.drawRoundRect(6, y, 228, 22, 4, (editField == i) ? CYAN : BORDER);
    lcd.setTextDatum(middle_left); lcd.setTextSize(1); lcd.setTextColor(CYAN, fill);
    lcd.drawString(names[i], 12, y + 11);
    lcd.setTextColor(WHITE, fill);
    String value = fields[i];
    if (i == 2 && value.length()) {
      // Mask every character except the newest one for a short confirmation window.
      String masked = "";
      bool revealLast = (editField == 2 && passwordPreviewUntil != 0 &&
                         (int32_t)(passwordPreviewUntil - millis()) > 0);
      for (size_t j = 0; j < value.length(); j++) {
        if (revealLast && j == value.length() - 1) masked += value[j];
        else masked += '*';
      }
      value = masked;
    }
    if (value.length() > 23) value = value.substring(value.length() - 23);
    lcd.drawString(value, 53, y + 11);
  }
  const char *rowsLetters[3] = {"qwertyuiop", "asdfghjkl", "zxcvbnm"};
  const char *rowsSymbols[3] = {"1234567890", "@#$%&*-_+", "./:!?()"};
  for (int r = 0; r < 3; r++) {
    String row = keyboardSymbols ? String(rowsSymbols[r]) : String(rowsLetters[r]);
    int keyW = (r == 0) ? 22 : (r == 1 ? 23 : 25);
    int gap = 1;
    int total = row.length() * keyW + (row.length() - 1) * gap;
    int x = (240 - total) / 2;
    if (r == 1) x = 14;
    if (r == 2) x = 25;
    for (int k = 0; k < row.length(); k++) {
      char ch = row[k];
      if (!keyboardSymbols && keyboardShift && ch >= 'a' && ch <= 'z') ch -= 32;
      drawKey(x + k * (keyW + gap), 128 + r * 29, keyW, 25, String(ch));
    }
  }
  drawKey(5, 218, 42, 24, keyboardSymbols ? "ABC" : "123");
  drawKey(50, 218, 42, 24, "SHIFT");
  drawKey(95, 218, 42, 24, "DEL");
  drawKey(140, 218, 95, 24, "SPACE");
  drawButton(5, 251, 74, 30, "NEXT", PANEL);
  drawButton(83, 251, 74, 30, "SAVE", lcd.color565(0, 105, 70));
  drawButton(161, 251, 74, 30, "CANCEL", lcd.color565(120, 35, 40));
  lcd.setTextDatum(middle_center); lcd.setTextColor(MUTED, BG); lcd.setTextSize(1);
  //lcd.drawString("Optional desktop entry: Serial Monitor", 120, 297);
}

void enterVaultDeepSleep() {
  // Stop network services and clear active session state before sleeping.
  stopAOA();
  aoaServer.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);

  enteredPIN = "";
  statusMessage = "";
  accountSite = "";
  accountUser = "";
  accountPassword = "";
  editSite = "";
  editUser = "";
  editPassword = "";
  serialLineBuffer = "";
  for (uint8_t i = 0; i < MAX_ACCOUNTS; i++) {
    vaultAccounts[i].site = "";
    vaultAccounts[i].user = "";
    vaultAccounts[i].password = "";
  }
  vaultAccountCount = 0;
  accountLoaded = false;
  secureClearGeneratedPassword();
  memset(vaultKey, 0, sizeof(vaultKey));
  powerOffConfirm = false;

  // Close peripherals where supported. Deep sleep itself powers down the
  // ESP32-S3 digital peripherals and radio; RESET is the intended restart.
  SD_MMC.end();
  digitalWrite(TFT_BL, LOW);
  delay(100);

  Serial.println("Vault entering deep sleep. Press RESET to restart.");
  Serial.flush();
  esp_deep_sleep_start();
}

void lockVault() {
  stopAOA();
  enteredPIN = "";
  statusMessage = "";
  // Clear credential copies and unsaved form data from RAM when locking.
  accountSite = ""; accountUser = ""; accountPassword = "";
  for (uint8_t i = 0; i < MAX_ACCOUNTS; i++) {
    vaultAccounts[i].site = "";
    vaultAccounts[i].user = "";
    vaultAccounts[i].password = "";
  }
  vaultAccountCount = 0;
  accountLoaded = false;
  editSite = ""; editUser = ""; editPassword = "";
  secureClearGeneratedPassword();
  editingExistingAccount = false; passwordVisible = false;

  currentScreen = PIN_SCREEN;
  powerOffConfirm = false;
  lastActivity = millis();

  Serial.println("Vault locked.");
  drawPINScreen();
}

// =================================================
// TOUCH HANDLING
// =================================================



void handlePINTouch(uint16_t x, uint16_t y) {
  int col = -1;

  if (x >= 20 && x <= 76) col = 0;
  else if (x >= 92 && x <= 148) col = 1;
  else if (x >= 164 && x <= 220) col = 2;

  if (col >= 0) {
    int row = -1;

    if (y >= 119 && y <= 148) row = 0;
    else if (y >= 154 && y <= 183) row = 1;
    else if (y >= 189 && y <= 218) row = 2;
    else if (y >= 224 && y <= 253) row = 3;

    if (row >= 0) {
      if (row < 3) {
        const char digits[3][3] = {
          {'1', '2', '3'},
          {'4', '5', '6'},
          {'7', '8', '9'}
        };

        enterDigit(digits[row][col]);
      } else if (col == 0) {
        clearPIN();
      } else if (col == 1) {
        enterDigit('0');
      } else {
        if (enteredPIN.length() > 0) {
          enteredPIN.remove(enteredPIN.length() - 1);
        }

        lastActivity = millis();
        refreshPINScreen();
      }

      return;
    }
  }

  if (x >= 20 && x <= 220 &&
      y >= 265 && y <= 301) {
    unlockVault();
  }
}

void handleHomeTouch(uint16_t x, uint16_t y) {
  // Hitboxes exactly match the four home tiles.
  if (x >= 20 && x <= 108 && y >= 91 && y <= 173) {
    currentScreen = MY_ACCOUNTS_SCREEN; lastActivity = millis(); drawAccountsScreen(); return;
  }
  if (x >= 132 && x <= 220 && y >= 91 && y <= 173) {
    if (!vaultStorageReady) { setStatus("Storage unavailable", 2000); drawHomeScreen(); return; }
    if (!loadVaultAccounts() && vaultFileInvalid) {
      Serial.println("Add Account: existing file invalid; preserved.");
      setStatus("Invalid vault file - preserved", 2500); drawHomeScreen(); return;
    }
    if (!accountLoaded && !SD_MMC.exists(VAULT_FILE)) vaultAccountCount = 0;
    if (vaultAccountCount >= MAX_ACCOUNTS) { setStatus("Account limit reached", 2200); drawHomeScreen(); return; }
    editSite = ""; editUser = ""; editPassword = ""; editField = 0;
    editingExistingAccount = false; passwordVisible = false;
    keyboardShift = false; keyboardSymbols = false;
    currentScreen = ADD_ACCOUNT_SCREEN; lastActivity = millis(); drawAddAccountScreen();
    Serial.println("Add Account: editor opened. Optional serial entry: SITE=value / USER=value / PASS=value, one command per line.");
    return;
  }
  if (x >= 20 && x <= 108 && y >= 181 && y <= 263) {
    if (!vaultStorageReady) { setStatus("Storage unavailable", 2000); drawHomeScreen(); return; }
    if (!loadVaultAccounts() && vaultFileInvalid) { setStatus("Invalid vault file - preserved", 2500); drawHomeScreen(); return; }
    if (!SD_MMC.exists(VAULT_FILE)) vaultAccountCount = 0;
    if (vaultAccountCount >= MAX_ACCOUNTS) { setStatus("Account limit reached", 2200); drawHomeScreen(); return; }
    secureClearGeneratedPassword();
    currentScreen = PASSWORD_MODE_SCREEN; lastActivity = millis(); drawPasswordModeScreen();
    return;
  }
  if (x >= 132 && x <= 220 && y >= 181 && y <= 263) {
    currentScreen = SETTINGS_SCREEN; lastActivity = millis(); drawSettingsScreen(); return;
  }
}

void handleAccountsTouch(uint16_t x, uint16_t y) {
  if (y >= 278 && y <= 312) {
    if (x < 120) { currentScreen = HOME_SCREEN; drawHomeScreen(); }
    else { editSite = ""; editUser = ""; editPassword = ""; editField = 0; editingExistingAccount = false; keyboardShift = false; keyboardSymbols = false; currentScreen = ADD_ACCOUNT_SCREEN; drawAddAccountScreen(); }
    lastActivity = millis(); return;
  }

  if (y >= 252 && y <= 274) {
    const uint8_t pageCount = (vaultAccountCount + ACCOUNTS_PER_PAGE - 1) / ACCOUNTS_PER_PAGE;
    if (x < 90 && accountsPage > 0) {
      accountsPage--;
      drawAccountsScreen();
    } else if (x >= 150 && accountsPage + 1 < pageCount) {
      accountsPage++;
      drawAccountsScreen();
    }
    lastActivity = millis();
    return;
  }

  if (x >= 12 && x <= 228 && y >= 60 && y < 249) {
    int row = (y - 60) / 27;
    int idx = accountsPage * ACCOUNTS_PER_PAGE + row;
    if (row >= 0 && row < ACCOUNTS_PER_PAGE &&
        idx >= 0 && idx < vaultAccountCount && idx < MAX_ACCOUNTS) {
      selectedAccount = idx;
      passwordVisible = false;
      currentScreen = ACCOUNT_DETAIL_SCREEN;
      lastActivity = millis();
      drawAccountDetailScreen();
    }
  }
}

void handleAccountDetailTouch(uint16_t x, uint16_t y) {
  if (y >= 272 && y <= 310) {
    passwordVisible = false;
    currentScreen = MY_ACCOUNTS_SCREEN; lastActivity = millis(); drawAccountsScreen(); return;
  }
  if (selectedAccount < 0 || selectedAccount >= vaultAccountCount) return;

  // BLE HID paste buttons: tap P after focusing the target field on the phone.
  if (x >= 190 && x <= 228 && y >= 85 && y <= 114) {
    pasteCredentialOverBLE(vaultAccounts[selectedAccount].user, "username");
    return;
  }
  if (x >= 190 && x <= 228 && y >= 129 && y <= 158) {
    pasteCredentialOverBLE(vaultAccounts[selectedAccount].password, "password");
    return;
  }

  if (y >= 165 && y <= 198) {
    if (x < 120) passwordVisible = !passwordVisible;
    else {
      editSite = vaultAccounts[selectedAccount].site;
      editUser = vaultAccounts[selectedAccount].user;
      editPassword = vaultAccounts[selectedAccount].password;
      editField = 0; keyboardShift = false; keyboardSymbols = false;
      editingExistingAccount = true;
      currentScreen = ADD_ACCOUNT_SCREEN;
      drawAddAccountScreen();
      Serial.println("Edit Account: editor opened; save replaces the selected record.");
      return;
    }
    lastActivity = millis(); drawAccountDetailScreen(); return;
  }
  if (y >= 207 && y <= 240) {
    if (x < 120) {
      currentScreen = DELETE_CONFIRM_SCREEN;
      lastActivity = millis();
      drawDeleteConfirmScreen();
      return;
    }

    // Enable BLE HID from account details; disabling is available on Vault Home.
    if (!bleKeyboardStarted) {
      bleKeyboard.begin();
      bleKeyboardStarted = true;
      Serial.println("BLE HID keyboard started from Account Details.");
      setStatus("Bluetooth on - pair your phone", 2800);
    } else if (bleKeyboard.isConnected()) {
      setStatus("Bluetooth connected", 1800);
    } else {
      setStatus("Bluetooth on - pair your phone", 2400);
    }
    lastActivity = millis();
    drawAccountDetailScreen();
    return;
  }
}

void handleDeleteConfirmTouch(uint16_t x, uint16_t y) {
  if (y < 205 || y > 250) return;
  if (x < 120) {
    currentScreen = ACCOUNT_DETAIL_SCREEN; lastActivity = millis(); drawAccountDetailScreen(); return;
  }
  if (selectedAccount < 0 || selectedAccount >= vaultAccountCount) {
    currentScreen = MY_ACCOUNTS_SCREEN; drawAccountsScreen(); return;
  }
  if (vaultAccountCount <= 1) {
    setStatus("Keep one account; delete unavailable", 2500);
    currentScreen = ACCOUNT_DETAIL_SCREEN; drawAccountDetailScreen(); return;
  }
  VaultAccount removed = vaultAccounts[selectedAccount];
  for (uint8_t i = selectedAccount; i + 1 < vaultAccountCount; i++) {
    vaultAccounts[i] = vaultAccounts[i + 1];
  }
  vaultAccounts[vaultAccountCount - 1].site = "";
  vaultAccounts[vaultAccountCount - 1].user = "";
  vaultAccounts[vaultAccountCount - 1].password = "";
  vaultAccountCount--;
  if (selectedAccount >= vaultAccountCount) selectedAccount = vaultAccountCount - 1;
  if (saveAllAccounts()) {
    removed.site = ""; removed.user = ""; removed.password = "";
    passwordVisible = false;
    Serial.println("Delete Account: selected record removed and vault saved.");
    setStatus("Account deleted", 1800);
    currentScreen = MY_ACCOUNTS_SCREEN; drawAccountsScreen();
  } else {
    // Restore the removed record and original ordering if persistence failed.
    for (int i = vaultAccountCount; i > selectedAccount; i--) vaultAccounts[i] = vaultAccounts[i - 1];
    vaultAccounts[selectedAccount] = removed;
    vaultAccountCount++;
    setStatus("Delete failed; account restored", 2500);
    currentScreen = ACCOUNT_DETAIL_SCREEN; drawAccountDetailScreen();
  }
}

void handleAddAccountTouch(uint16_t x, uint16_t y) {
  // Select one of the three input fields.
  if (y >= 48 && y < 123 && x >= 6 && x <= 234) {
    editField = (y - 48) / 25;
    if (editField > 2) editField = 2;
    passwordPreviewUntil = 0;
    drawAddAccountScreen(); return;
  }
  // On-screen keyboard: 3 rows of characters.
  if (y >= 128 && y < 211) {
    int row = (y - 128) / 29;
    const char *rowsLetters[3] = {"qwertyuiop", "asdfghjkl", "zxcvbnm"};
    const char *rowsSymbols[3] = {"1234567890", "@#$%&*-_+", "./:!?()"};
    String rowText = keyboardSymbols ? String(rowsSymbols[row]) : String(rowsLetters[row]);
    int keyW = row == 0 ? 22 : (row == 1 ? 23 : 25);
    int gap = 1;
    int total = rowText.length() * keyW + (rowText.length() - 1) * gap;
    int startX = (240 - total) / 2;
    if (row == 1) startX = 14;
    if (row == 2) startX = 25;
    int idx = (x - startX) / (keyW + gap);
    if (idx >= 0 && idx < rowText.length() && x >= startX && x <= startX + total) {
      char ch = rowText[idx];
      if (!keyboardSymbols && keyboardShift && ch >= 'a' && ch <= 'z') ch -= 32;
      String *target = editField == 0 ? &editSite : (editField == 1 ? &editUser : &editPassword);
      int maxLen = editField == 0 ? 40 : (editField == 1 ? 40 : 64);
      if (target->length() < maxLen) {
        *target += ch;
        if (editField == 2) passwordPreviewUntil = millis() + PASSWORD_PREVIEW_MS;
      }
      lastActivity = millis(); drawAddAccountScreen(); return;
    }
  }
  if (y >= 218 && y <= 242) {
    if (x < 48) keyboardSymbols = !keyboardSymbols;
    else if (x < 93) keyboardShift = !keyboardShift;
    else if (x < 138) {
      String *target = editField == 0 ? &editSite : (editField == 1 ? &editUser : &editPassword);
      if (target->length()) target->remove(target->length() - 1);
      if (editField == 2) passwordPreviewUntil = 0;
    } else {
      String *target = editField == 0 ? &editSite : (editField == 1 ? &editUser : &editPassword);
      int maxLen = editField == 0 ? 40 : (editField == 1 ? 40 : 64);
      if (target->length() < maxLen) *target += ' ';
    }
    lastActivity = millis(); drawAddAccountScreen(); return;
  }
  if (y >= 251 && y <= 284) {
    if (x < 80) { editField = (editField + 1) % 3; passwordPreviewUntil = 0; drawAddAccountScreen(); return; }
    if (x < 160) {
      if (!editSite.length() || !editUser.length() || !editPassword.length()) {
        setStatus("Fill site, username, password", 2200); drawAddAccountScreen(); return;
      }
      if (!loadVaultAccounts() && vaultFileInvalid) {
        setStatus("Vault file invalid - preserved", 2500); drawAddAccountScreen(); return;
      }
      if (!SD_MMC.exists(VAULT_FILE)) vaultAccountCount = 0;
      if (editingExistingAccount) {
        if (selectedAccount < 0 || selectedAccount >= vaultAccountCount) {
          setStatus("Selected account unavailable", 2200); drawAddAccountScreen(); return;
        }
        VaultAccount old = vaultAccounts[selectedAccount];
        vaultAccounts[selectedAccount].site = editSite;
        vaultAccounts[selectedAccount].user = editUser;
        vaultAccounts[selectedAccount].password = editPassword;
        if (saveAllAccounts()) {
          old.site = ""; old.user = ""; old.password = "";
          editSite = ""; editUser = ""; editPassword = ""; editingExistingAccount = false; passwordVisible = false;
          Serial.println("Edit Account: updated credential saved encrypted.");
          currentScreen = ACCOUNT_DETAIL_SCREEN; drawAccountDetailScreen();
        } else {
          vaultAccounts[selectedAccount] = old;
          setStatus("Save failed; previous vault kept", 2500); drawAddAccountScreen();
        }
      } else {
        if (vaultAccountCount >= MAX_ACCOUNTS) { setStatus("Account limit reached", 2200); drawAddAccountScreen(); return; }
        vaultAccounts[vaultAccountCount].site = editSite;
        vaultAccounts[vaultAccountCount].user = editUser;
        vaultAccounts[vaultAccountCount].password = editPassword;
        vaultAccountCount++;
        if (saveAllAccounts()) {
          selectedAccount = vaultAccountCount - 1;
          editSite = ""; editUser = ""; editPassword = "";
          secureClearGeneratedPassword();
          Serial.println("Add Account: new credential saved encrypted.");
          currentScreen = MY_ACCOUNTS_SCREEN; drawAccountsScreen();
        } else {
          if (vaultAccountCount) vaultAccountCount--;
          setStatus("Save failed; previous vault kept", 2500); drawAddAccountScreen();
        }
      }
      return;
    }
    bool wasEditing = editingExistingAccount;
    editSite = ""; editUser = ""; editPassword = "";
    secureClearGeneratedPassword();
    editingExistingAccount = false;
    if (wasEditing) {
      currentScreen = ACCOUNT_DETAIL_SCREEN; lastActivity = millis(); drawAccountDetailScreen();
    } else {
      currentScreen = HOME_SCREEN; lastActivity = millis(); drawHomeScreen();
    }
    return;
  }
}

void processSerialEntry() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      String line = serialLineBuffer; serialLineBuffer = ""; line.trim();
      if (line == "RESET_PIN") {
        if (saveVaultPIN(String(DEFAULT_DEV_PIN))) {
          Serial.println("PIN RESET SUCCESSFUL. Default PIN is 1234.");
        } else {
          Serial.println("PIN RESET FAILED. NVS could not be written.");
        }
        line = "";
      } else if (currentScreen == ADD_ACCOUNT_SCREEN) {
        lastActivity = millis();
        if (line.startsWith("SITE=")) editSite = line.substring(5);
        else if (line.startsWith("USER=")) editUser = line.substring(5);
        else if (line.startsWith("PASS=")) editPassword = line.substring(5);
        else if (line == "NEXT") editField = (editField + 1) % 3;
        else if (line == "CLEAR") { editSite = ""; editUser = ""; editPassword = ""; }
        else if (line == "SHOW") Serial.println("Entry fields are masked on-screen; do not share this serial log.");
        else Serial.println("Serial entry commands: SITE=value, USER=value, PASS=value, NEXT, CLEAR");
        drawAddAccountScreen();
      }
    } else if (serialLineBuffer.length() < 120) serialLineBuffer += c;
  }
}

// =================================================
// SETUP
// =================================================

void setup() {
  Serial.begin(115200);
  delay(500);
  analogReadResolution(12);
  analogSetPinAttenuation(BATTERY_ADC_PIN, ADC_11db);
  updateBatteryReading();

  // BLE HID is intentionally left off at boot.
  // It is started only when the user taps BT on the account details screen.

  Serial.println();
  Serial.println("ES3C28P Password Vault - Stage 7 AOA Add Over Air");

  // Use India Standard Time for the device clock display.
  setenv("TZ", "IST-5:30", 1);
  tzset();
  deviceClockIsSet = false;

  // Display colours
  BG = lcd.color565(15, 22, 35);
  PANEL = lcd.color565(35, 48, 66);
  WHITE = lcd.color565(245, 248, 255);
  MUTED = lcd.color565(165, 180, 200);
  CYAN = lcd.color565(70, 220, 240);
  RED = lcd.color565(255, 95, 100);
  GREEN = lcd.color565(90, 230, 150);
  BORDER = lcd.color565(75, 100, 125);

  pinMode(TFT_BL, OUTPUT);
  screenBrightness = 255;
  analogWrite(TFT_BL, screenBrightness);

  pinMode(TOUCH_RST, OUTPUT);
  digitalWrite(TOUCH_RST, LOW);
  delay(10);
  digitalWrite(TOUCH_RST, HIGH);
  delay(300);

  pinMode(TOUCH_INT, INPUT);

  Wire.begin(TOUCH_SDA, TOUCH_SCL);
  Wire.setClock(100000);

  lcd.init();
  lcd.setRotation(0);
  lcd.setColorDepth(16);
  // Backlight brightness is controlled separately with PWM on GPIO45.

  // Credential-management routes are protected by master-PIN authorization.
  aoaServer.on("/", HTTP_GET, handleAOARoot);
  aoaServer.on("/login", HTTP_POST, handleAOALogin);
  aoaServer.on("/add", HTTP_POST, handleAOAAdd);
  aoaServer.on("/manage", HTTP_GET, handleAOAManage);
  aoaServer.on("/view", HTTP_GET, handleAOAView);
  aoaServer.on("/edit", HTTP_GET, handleAOAEdit);
  aoaServer.on("/update", HTTP_POST, handleAOAUpdate);
  aoaServer.on("/delete", HTTP_POST, handleAOADelete);
  aoaServer.on("/ping", HTTP_GET, handleAOAPing);
  aoaServer.on("/clock", HTTP_GET, handleAOAClockPage);
  aoaServer.on("/sync-clock", HTTP_POST, handleAOASyncClock);
  aoaServer.onNotFound(handleAOANotFound);

  // Initialize encrypted microSD storage without formatting the card.
  vaultConfigReady = initVaultConfig();
  vaultStorageReady = initVaultStorage();
  Serial.printf("Encrypted storage: %s\n", vaultStorageReady ? "ready" : "unavailable");

  Wire.beginTransmission(TOUCH_ADDR);
  touchAvailable = (Wire.endTransmission() == 0);

  Serial.printf(
    "Touch controller: %s\n",
    touchAvailable ? "detected" : "NOT detected"
  );

  lastActivity = millis();

  if (touchAvailable) {
    currentScreen = PIN_SCREEN;
    drawPINScreen();
  } else {
    lcd.fillScreen(BG);
    lcd.setTextDatum(middle_center);
    lcd.setTextColor(RED, BG);
    lcd.setTextSize(2);
    lcd.drawString("Touch not found", 120, 140);
    Serial.println("Check touchscreen I2C configuration.");
  }
}

// =================================================
// MAIN LOOP
// =================================================

void loop() {
  if (!touchAvailable) {
    delay(100);
    return;
  }

  static unsigned long lastBatteryUpdate = 0;

  if (millis() - lastBatteryUpdate >= 30000) {
  lastBatteryUpdate = millis();

  updateBatteryReading();

  // Refresh the battery strip only while Quick Settings is visible.
  if (quickDrawerOpen) drawQuickSettingsDrawer();
  }

  processSerialEntry();
  serviceAOA();

  // Redraw masked fields when their brief newest-character preview expires.
  if (currentScreen == ADD_ACCOUNT_SCREEN &&
      passwordPreviewUntil != 0 &&
      (int32_t)(millis() - passwordPreviewUntil) >= 0) {
    passwordPreviewUntil = 0;
    drawAddAccountScreen();
  }
  if (currentScreen == CHANGE_PIN_SCREEN &&
      pinPreviewUntil != 0 &&
      (int32_t)(millis() - pinPreviewUntil) >= 0) {
    pinPreviewUntil = 0;
    drawChangePINScreen();
  }

  // Read touchscreen.
  uint16_t x, y;
  bool touching = readTouch(x, y);

  // Treat touches in the upper half as possible pull-down gestures, but do not
  // consume ordinary taps. A tap is delivered to the home tiles on release;
  // only a downward movement of 38 px opens Quick Settings.
  if (touching && !touchDown && currentScreen == HOME_SCREEN && y <= 160) {
    quickSwipeTracking = true;
    quickSwipeTapPending = true;
    quickSwipeStartX = x;
    quickSwipeStartY = y;
  }
  if (touching && quickSwipeTracking && currentScreen == HOME_SCREEN &&
      !quickDrawerOpen && y >= quickSwipeStartY + 38) {
    quickDrawerOpen = true;
    quickDrawerOpenedAt = millis();
    quickSwipeTracking = false;
    quickSwipeTapPending = false;
    quickSliderDragging = false;
    drawQuickSettingsDrawer();
  }

  // Auto-hide Quick Settings after ten seconds without interaction.
  if (quickDrawerOpen && !touching &&
      (uint32_t)(millis() - quickDrawerOpenedAt) >= QUICK_DRAWER_TIMEOUT_MS) {
    quickDrawerOpen = false;
    quickSliderDragging = false;
    powerOffConfirm = false;
    drawHomeScreen();
  }

  // While the drawer is open, keep the brightness slider responsive during a drag.
  if (touching && quickDrawerOpen && quickSliderDragging) {
    int clampedX = constrain((int)x, 28, 212);
    setScreenBrightness((uint8_t)map(clampedX, 28, 212, 0, 255));
    drawQuickSettingsDrawer();
  }

  // Process only the start of each touch.
  if (touching && !touchDown) {
    touchDown = true;
    lastActivity = millis();

    if (currentScreen == HOME_SCREEN && quickDrawerOpen) {
      quickDrawerOpenedAt = millis();
      handleQuickSettingsTouch(x, y);
    } else if (currentScreen == HOME_SCREEN && quickSwipeTracking) {
      // Wait until release to distinguish a tile tap from a pull-down gesture.
    } else if (currentScreen == PIN_SCREEN) {
      handlePINTouch(x, y);
    } else if (currentScreen == MY_ACCOUNTS_SCREEN) {
      handleAccountsTouch(x, y);
    } else if (currentScreen == ACCOUNT_DETAIL_SCREEN) {
      handleAccountDetailTouch(x, y);
    } else if (currentScreen == ADD_ACCOUNT_SCREEN) {
      handleAddAccountTouch(x, y);
    } else if (currentScreen == DELETE_CONFIRM_SCREEN) {
      handleDeleteConfirmTouch(x, y);
    } else if (currentScreen == AOA_QR_SCREEN) {
      handleAOAQRScreenTouch(x, y);
    } else if (currentScreen == PASSWORD_MODE_SCREEN) {
      handlePasswordModeTouch(x, y);
    } else if (currentScreen == PASSWORD_CONFIG_SCREEN) {
      handlePasswordConfigTouch(x, y);
    } else if (currentScreen == GENERATE_SCREEN) {
      handleGenerateTouch(x, y);
    } else if (currentScreen == SETTINGS_SCREEN) {
      handleSettingsTouch(x, y);
    } else if (currentScreen == CHANGE_PIN_SCREEN) {
      handleChangePINTouch(x, y);
    } else if (currentScreen == SYSTEM_INFO_SCREEN) {
      handleSystemInfoTouch(x, y);
    } else {
      handleHomeTouch(x, y);
    }
  } else if (!touching) {
    touchDown = false;
    if (quickSwipeTapPending && currentScreen == HOME_SCREEN && !quickDrawerOpen) {
      handleHomeTouch(quickSwipeStartX, quickSwipeStartY);
    }
    quickSwipeTapPending = false;
    quickSwipeTracking = false;
    quickSliderDragging = false;
  }

  // Refresh expired messages.
  if (statusMessage.length() > 0 &&
      (int32_t)(millis() - statusUntil) >= 0) {
    statusMessage = "";

    if (currentScreen == PIN_SCREEN) {
      drawPINScreen();
    } else if (currentScreen == ACCOUNT_DETAIL_SCREEN) {
      drawAccountDetailScreen();
    } else if (currentScreen == GENERATE_SCREEN) {
      drawGenerateScreen();
    }
  }

  // Auto-lock every unlocked screen after inactivity.
  if ((currentScreen == HOME_SCREEN ||
       currentScreen == MY_ACCOUNTS_SCREEN ||
       currentScreen == ACCOUNT_DETAIL_SCREEN ||
       currentScreen == ADD_ACCOUNT_SCREEN ||
       currentScreen == DELETE_CONFIRM_SCREEN ||
       currentScreen == AOA_QR_SCREEN ||
       currentScreen == PASSWORD_MODE_SCREEN ||
       currentScreen == PASSWORD_CONFIG_SCREEN ||
       currentScreen == GENERATE_SCREEN ||
       currentScreen == SETTINGS_SCREEN ||
       currentScreen == CHANGE_PIN_SCREEN ||
       currentScreen == SYSTEM_INFO_SCREEN) &&
      millis() - lastActivity >= AUTO_LOCK_MS) {
    lockVault();
  }

  delay(10);
}
