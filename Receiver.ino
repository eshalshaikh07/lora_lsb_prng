#include <Arduino.h>
#include <SPI.h>
#include <LoRa.h>
#include <WiFi.h>
#include <WebServer.h>
#include "FS.h"
#include "SPIFFS.h"

// ==== LoRa Pins ====
#define LORA_SS   15
#define LORA_RST  14
#define LORA_DIO0 2

// ==== WiFi Config ====
const char* ssid = "BOLERO";
const char* password = "123456789";

WebServer server(80);

const char* fileName = "/audio.bin";
#define PACKET_SIZE    200
#define MAX_FILE_SIZE  32000

// ==== Buffer ====
File audioFile;
size_t totalBytes = 0;
bool receptionDone = false;

// === Added: RSSI & SNR accumulators ===
long totalRSSI = 0;
long totalSNR = 0;
int packetCount = 0;

// ==== PRNG (same as TX) ====
uint16_t prng(uint16_t seed){
  seed ^= seed << 7;
  seed ^= seed >> 9;
  seed ^= seed << 8;
  return seed;
}

// ==== Decode Secret ====
String extractSecret(uint8_t* data, int dataLen) {
  // First 8 bits = message length
  int msgLen = 0;
  for (int i = 0; i < 8; i++) {
    msgLen = (msgLen << 1) | (data[i] & 1);
  }

  String message = "";
  uint16_t seed = 1234;
  int bitIndex = 0;
  for (int i = 0; i < msgLen * 8; i++) {
    seed = prng(seed);
    int idx = (seed % (dataLen / 2)) * 2;
    uint8_t bit = data[idx] & 1;
    if (bitIndex % 8 == 0) message += (char)0;
    message[bitIndex / 8] |= bit << (7 - (bitIndex % 8));
    bitIndex++;
  }
  return message;
}

// ==== Extract Secret from File ====
String extractSecretFromFile() {
  if (!SPIFFS.exists(fileName)) return "No file yet";
  File f = SPIFFS.open(fileName, FILE_READ);
  if (!f) return "Open failed";

  int size = f.size();
  if (size <= 0 || size > MAX_FILE_SIZE) {
    f.close();
    return "Invalid size";
  }

  uint8_t* buf = (uint8_t*)malloc(size);
  if (!buf) {
    f.close();
    return "OOM";
  }
  f.read(buf, size);
  f.close();

  String msg = extractSecret(buf, size);
  free(buf);
  return msg;
}

// ==== Web Root ====
void handleRoot() {
  String html = "<!DOCTYPE html><html><head><meta charset='utf-8'><title>ESP32 RX</title></head><body>";
  html += "<h2>ESP32 LoRa RX</h2>";
  if (receptionDone) {
    html += "<p><a href='/download'>Download received audio.bin</a></p>";
    html += "<p><b>Decoded Secret:</b> " + extractSecretFromFile() + "</p>";
  } else {
    html += "<p>Still receiving file...</p>";
  }
  html += "</body></html>";
  server.send(200, "text/html", html);
}

// ==== Download Handler ====
void handleDownload() {
  if (!SPIFFS.exists(fileName)) {
    server.send(404, "text/plain", "File not found");
    return;
  }
  File file = SPIFFS.open(fileName, FILE_READ);
  if (!file) {
    server.send(500, "text/plain", "Failed to open file");
    return;
  }
  server.streamFile(file, "application/octet-stream");
  file.close();
}

void setup() {
  Serial.begin(115200);
  delay(200);

  // ==== SPIFFS Init & Erase on Every Boot ====
  if (!SPIFFS.begin(true)) {
    Serial.println("SPIFFS init failed!");
    while (1) {}
  }
  Serial.println("Formatting SPIFFS (erasing all files)...");
  if (SPIFFS.format()) {
    Serial.println("SPIFFS formatted successfully.");
  } else {
    Serial.println("SPIFFS format failed!");
  }

  // LoRa Init
  LoRa.setPins(LORA_SS, LORA_RST, LORA_DIO0);
  if (!LoRa.begin(433E6)) {
    Serial.println("LoRa init failed!");
    while (1) {}
  }
  LoRa.setSpreadingFactor(9);
  LoRa.setSignalBandwidth(125E3);
  LoRa.setCodingRate4(5);
  LoRa.enableCrc();
  Serial.println("LoRa ready.");

  // Open file for writing fresh
  SPIFFS.remove(fileName);
  audioFile = SPIFFS.open(fileName, FILE_WRITE);
  if (!audioFile) {
    Serial.println("File open failed!");
    while (1) {}
  }

  // WiFi Init
  WiFi.begin(ssid, password);
  Serial.print("Connecting to WiFi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();
  Serial.print("Connected! ESP32 IP: ");
  Serial.println(WiFi.localIP());

  // WebServer routes
  server.on("/", handleRoot);
  server.on("/download", handleDownload);
  server.begin();
  Serial.println("Web server started");
}

// ==== Timeout tracker ====
unsigned long lastPacketTime = 0;
const unsigned long TIMEOUT_MS = 5000;  // 5 seconds

void loop() {
  // LoRa RX
  int packetSize = LoRa.parsePacket();
  if (packetSize && !receptionDone) {
    // Got a packet → reset timeout
    lastPacketTime = millis();

    // Read packet into file
    while (LoRa.available()) {
      uint8_t b = LoRa.read();
      audioFile.write(b);
      totalBytes++;
    }

    // === Added: collect RSSI & SNR stats ===
    totalRSSI += LoRa.packetRssi();
    totalSNR += LoRa.packetSnr();
    packetCount++;

    // Show compact progress
    Serial.printf("%d/%d\n", totalBytes, MAX_FILE_SIZE);

    // If file already full, end reception immediately
    if (totalBytes >= MAX_FILE_SIZE) {
      audioFile.close();
      receptionDone = true;
      Serial.println("=== Reception Complete (full size) ===");
      String secret = extractSecretFromFile();
      Serial.println("Decoded Secret: " + secret);
      Serial.printf("Download: http://%s/download\n",
                    WiFi.localIP().toString().c_str());

      // === Added: print averages ===
      if (packetCount > 0) {
        Serial.printf("Average RSSI: %ld dBm\n", totalRSSI / packetCount);
        Serial.printf("Average SNR: %ld dB\n", totalSNR / packetCount);
      }
    }
  }

  // Timeout check: no packets for 5s but we have some data
  if (!receptionDone && totalBytes > 0 &&
      (millis() - lastPacketTime > TIMEOUT_MS)) {
    audioFile.close();
    receptionDone = true;
    Serial.println("=== Reception Complete (timeout) ===");
    String secret = extractSecretFromFile();
    Serial.println("Decoded Secret: " + secret);
    Serial.printf("Download: http://%s/download\n",
                  WiFi.localIP().toString().c_str());

    // === Added: print averages ===
    if (packetCount > 0) {
      Serial.printf("Average RSSI: %ld dBm\n", totalRSSI / packetCount);
      Serial.printf("Average SNR: %ld dB\n", totalSNR / packetCount);
    }
  }

  server.handleClient();
}
