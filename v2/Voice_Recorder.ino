// ----- Voice recorder: onboard ES8311 microphone -> WAV on microSD -----
// Uses the same board profile, RX configuration and WAV encoder as the
// separately tested ES3C28P recording sketch. SD_MMC is already mounted by
// initVaultStorage(); this module does not remount or format the card.

#include <AudioTools.h>
#include <AudioTools/AudioLibs/AudioBoardStream.h>
#include <AudioTools/AudioCodecs/CodecWAV.h>

static AudioBoardStream voiceMic(ESP32S3HosyondDisplay);
static AudioInfo voiceRecordingInfo(16000, 2, 16);
static WAVEncoder voiceWavEncoder;
static File voiceRecordingFile;
static EncodedAudioStream *voiceEncodedOutput = nullptr;
static StreamCopy *voiceCopier = nullptr;

static bool voiceRecording = false;
static bool voicePaused = false;
static bool voiceMicStarted = false;
static String voiceCurrentPath = "";
static String voiceStatus = "";
static uint32_t voiceElapsedMs = 0;
static uint32_t voiceSegmentStarted = 0;

static String voiceNextRecordingPath() {
  if (!SD_MMC.exists("/RECORDINGS")) {
    if (!SD_MMC.mkdir("/RECORDINGS")) return "";
  }

  char path[48];
  for (uint32_t n = 1; n <= 99999; ++n) {
    snprintf(path, sizeof(path), "/RECORDINGS/REC_%05lu.wav", (unsigned long)n);
    if (!SD_MMC.exists(path)) return String(path);
  }
  return "";
}

static bool voiceBeginMicrophone() {
  auto rx = voiceMic.defaultConfig(RX_MODE);
  rx.sd_active = false;
  rx.copyFrom(voiceRecordingInfo);
  if (!voiceMic.begin(rx)) {
    Serial.println("[VOICE] ES8311 microphone input initialization failed.");
    return false;
  }
  voiceMicStarted = true;
  return true;
}

static uint32_t voiceCurrentElapsed() {
  if (voiceRecording && !voicePaused) {
    return voiceElapsedMs + (uint32_t)(millis() - voiceSegmentStarted);
  }
  return voiceElapsedMs;
}

static void voiceFormatTime(uint32_t ms, char *out, size_t outSize) {
  uint32_t seconds = ms / 1000;
  snprintf(out, outSize, "%02lu:%02lu",
           (unsigned long)(seconds / 60),
           (unsigned long)(seconds % 60));
}

void drawVoiceRecorderScreen() {
  lcd.fillScreen(BG);
  lcd.setTextDatum(middle_center);
  lcd.setTextColor(CYAN, BG);
  lcd.setTextSize(2);
  lcd.drawString("VOICE RECORDER", 120, 31);
  lcd.drawFastHLine(14, 54, 212, BORDER);

  uint16_t statusColour = voiceRecording ? (voicePaused ? MUTED : RED) : RED;
  lcd.fillCircle(120, 111, 28, PANEL);
  lcd.drawCircle(120, 111, 28, statusColour);
  if (voiceRecording && !voicePaused) {
    lcd.fillCircle(120, 111, 9, RED);
  } else {
    lcd.drawRoundRect(114, 91, 12, 28, 6, statusColour);
    lcd.drawArc(120, 108, 14, 14, 0, 180, statusColour);
    lcd.drawFastVLine(120, 122, 8, statusColour);
    lcd.drawFastHLine(112, 130, 16, statusColour);
  }

  lcd.setTextSize(2);
  lcd.setTextColor(statusColour, BG);
  lcd.drawString(voiceRecording ? (voicePaused ? "PAUSED" : "RECORDING") : "NOT RECORDING", 120, 163);

  char timeText[12];
  voiceFormatTime(voiceCurrentElapsed(), timeText, sizeof(timeText));
  lcd.setTextColor(WHITE, BG);
  lcd.setTextSize(3);
  lcd.drawString(timeText, 120, 207);

  lcd.setTextSize(1);
  lcd.setTextColor(MUTED, BG);
  if (voiceCurrentPath.length()) {
    String fileName = voiceCurrentPath.substring(voiceCurrentPath.lastIndexOf('/') + 1);
    lcd.drawString(fileName, 120, 235);
  } else {
    lcd.drawString(voiceStatus, 120, 235);
  }

  if (voiceRecording) {
    drawButton(12, 263, 102, 43, voicePaused ? "RESUME" : "PAUSE", PANEL, WHITE);
    drawButton(126, 263, 102, 43, "STOP", RED, WHITE);
  } else {
    drawButton(72, 263, 96, 43, "BACK", PANEL, WHITE);
  }
}

void startVoiceRecorder() {
  lastActivity = millis();
  currentScreen = VOICE_RECORDER_SCREEN;
  voiceStatus = "";
  voiceCurrentPath = "";
  voiceElapsedMs = 0;
  voicePaused = false;
  voiceRecording = false;
  voiceMicStarted = false;

  if (!vaultStorageReady) {
    voiceStatus = "SD card unavailable";
    drawVoiceRecorderScreen();
    return;
  }

  voiceCurrentPath = voiceNextRecordingPath();
  if (!voiceCurrentPath.length()) {
    voiceStatus = "Cannot create RECORDINGS folder";
    drawVoiceRecorderScreen();
    return;
  }

  // Initialize the onboard microphone in RX mode before opening the output.
  if (!voiceBeginMicrophone()) {
    voiceStatus = "Microphone initialization failed";
    voiceCurrentPath = "";
    drawVoiceRecorderScreen();
    return;
  }

  voiceRecordingFile = SD_MMC.open(voiceCurrentPath.c_str(), FILE_WRITE);
  if (!voiceRecordingFile) {
    voiceMic.end();
    voiceMicStarted = false;
    voiceStatus = "Cannot create WAV file";
    voiceCurrentPath = "";
    drawVoiceRecorderScreen();
    return;
  }

  voiceEncodedOutput = new EncodedAudioStream(&voiceRecordingFile, &voiceWavEncoder);
  if (!voiceEncodedOutput || !voiceEncodedOutput->begin(voiceRecordingInfo)) {
    if (voiceEncodedOutput) { delete voiceEncodedOutput; voiceEncodedOutput = nullptr; }
    voiceRecordingFile.close();
    SD_MMC.remove(voiceCurrentPath.c_str());
    voiceMic.end();
    voiceMicStarted = false;
    voiceStatus = "WAV encoder initialization failed";
    voiceCurrentPath = "";
    drawVoiceRecorderScreen();
    return;
  }

  voiceCopier = new StreamCopy(*voiceEncodedOutput, voiceMic);
  if (!voiceCopier) {
    voiceEncodedOutput->end();
    delete voiceEncodedOutput;
    voiceEncodedOutput = nullptr;
    voiceRecordingFile.close();
    SD_MMC.remove(voiceCurrentPath.c_str());
    voiceMic.end();
    voiceMicStarted = false;
    voiceStatus = "Not enough memory";
    voiceCurrentPath = "";
    drawVoiceRecorderScreen();
    return;
  }

  voiceRecording = true;
  voicePaused = false;
  voiceSegmentStarted = millis();
  voiceStatus = "Recording to SD card";
  Serial.printf("[VOICE] Recording started: %s\n", voiceCurrentPath.c_str());
  drawVoiceRecorderScreen();
}

static void pauseVoiceRecorder() {
  if (!voiceRecording || voicePaused) return;

  voiceElapsedMs += (uint32_t)(millis() - voiceSegmentStarted);
  // Stop the microphone stream while paused; the WAV encoder remains open.
  if (voiceMicStarted) {
    voiceMic.end();
    voiceMicStarted = false;
  }
  voicePaused = true;
  voiceStatus = "Recording paused";
  Serial.println("[VOICE] Paused.");
  drawVoiceRecorderScreen();
}

static void resumeVoiceRecorder() {
  if (!voiceRecording || !voicePaused) return;
  if (!voiceBeginMicrophone()) {
    voiceStatus = "Mic resume failed - tap STOP";
    drawVoiceRecorderScreen();
    return;
  }
  voicePaused = false;
  voiceSegmentStarted = millis();
  voiceStatus = "Recording to SD card";
  Serial.println("[VOICE] Resumed.");
  drawVoiceRecorderScreen();
}

static void stopVoiceRecorder() {
  if (!voiceRecording) return;

  if (!voicePaused) {
    voiceElapsedMs += (uint32_t)(millis() - voiceSegmentStarted);
    if (voiceCopier) voiceCopier->copy();
  }
  voiceRecording = false;
  voicePaused = false;

  if (voiceCopier) {
    voiceCopier->end();
    delete voiceCopier;
    voiceCopier = nullptr;
  }
  if (voiceEncodedOutput) {
    voiceEncodedOutput->end(); // writes the final WAV header
    delete voiceEncodedOutput;
    voiceEncodedOutput = nullptr;
  }
  if (voiceMicStarted) {
    voiceMic.end();
    voiceMicStarted = false;
  }

  bool saved = false;
  if (voiceRecordingFile) {
    voiceRecordingFile.flush();
    size_t bytes = voiceRecordingFile.size();
    voiceRecordingFile.close();
    saved = bytes > 44 && SD_MMC.exists(voiceCurrentPath.c_str());
    Serial.printf("[VOICE] %s: %s (%u bytes)\n",
                  saved ? "Saved" : "Save failed",
                  voiceCurrentPath.c_str(), (unsigned)bytes);
  }

  voiceStatus = saved ? "Saved to /RECORDINGS" : "Recording save failed";
  drawVoiceRecorderScreen();
}

void handleVoiceRecorderTouch(uint16_t x, uint16_t y) {
  lastActivity = millis();
  if (voiceRecording) {
    if (y >= 255 && y <= 310) {
      if (x < 120) {
        if (voicePaused) resumeVoiceRecorder();
        else pauseVoiceRecorder();
      } else {
        stopVoiceRecorder();
      }
    }
    return;
  }

  if (y >= 255 && y <= 310) {
    currentScreen = HOME_SCREEN;
    drawHomeScreen();
  }
}

void serviceVoiceRecorder() {
  if (voiceRecording && !voicePaused && voiceCopier) {
    voiceCopier->copy();
  }

  // Update the elapsed-time display without redrawing the entire screen rapidly.
  static uint32_t lastVoiceRefresh = 0;
  if (currentScreen == VOICE_RECORDER_SCREEN &&
      voiceRecording &&
      (uint32_t)(millis() - lastVoiceRefresh) >= 500) {
    lastVoiceRefresh = millis();
    char timeText[12];
    voiceFormatTime(voiceCurrentElapsed(), timeText, sizeof(timeText));
    lcd.fillRect(70, 188, 100, 38, BG);
    lcd.setTextDatum(middle_center);
    lcd.setTextColor(WHITE, BG);
    lcd.setTextSize(3);
    lcd.drawString(timeText, 120, 207);
  }
}
