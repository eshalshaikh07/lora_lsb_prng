#include <Arduino.h>
#include <SPI.h>
#include <LoRa.h>
#include <WiFi.h>
#include <WebServer.h>
#include "FS.h"
#include "SPIFFS.h"
#include "driver/i2s.h"

// ==== I2S Mic Pins ====
#define I2S_WS   25   // LRCL
#define I2S_SD   32   // DOUT
#define I2S_SCK  33   // BCLK
#define I2S_PORT I2S_NUM_0

// ==== LoRa Pins ====
#define LORA_SS   15
#define LORA_RST  14
#define LORA_DIO0 2

// ==== WiFi Config ====
const char* ssid = "BOLERO";
const char* password = "123456789";

// ==== Audio Config ====
#define SAMPLE_RATE     8000          // 8 kHz
#define BITS_PER_SAMPLE 16
#define CHANNEL_FORMAT  I2S_CHANNEL_FMT_ONLY_LEFT
#define RECORD_TIME     2             // seconds
#define PACKET_SIZE     200           // LoRa packet size (bytes)

const char* secretMessage = "ATKI";  // Attack Immediately
const char* fileName = "/audio.bin";  // Defend position

// ==== ADDED PART ====
const char* rawFileName = "/raw_audio.bin";   // before embedding
const char* lsbFileName = "/lsb_audio.bin";   // after embedding

WebServer server(80);
uint8_t audioBin[SAMPLE_RATE * RECORD_TIME * (BITS_PER_SAMPLE / 8)];  // 48 kB

// ==== I2S Setup ====
void i2s_install() {
  const i2s_config_t i2s_config = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate = SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format = CHANNEL_FORMAT,
    .communication_format = (i2s_comm_format_t)(I2S_COMM_FORMAT_I2S | I2S_COMM_FORMAT_I2S_MSB),
    .intr_alloc_flags = 0,
    .dma_buf_count = 4,
    .dma_buf_len = 512,
    .use_apll = false
  };
  i2s_driver_install(I2S_PORT, &i2s_config, 0, NULL);

  const i2s_pin_config_t pin_config = {
    .bck_io_num = I2S_SCK,
    .ws_io_num = I2S_WS,
    .data_out_num = -1,
    .data_in_num = I2S_SD
  };
  i2s_set_pin(I2S_PORT, &pin_config);
}

// ==== PRNG for Secret ====
uint16_t prng(uint16_t seed){
  seed ^= seed << 7;
  seed ^= seed >> 9;
  seed ^= seed << 8;
  return seed;
}

// ==== Embed secret ====
void embedSecret(uint8_t* data, int dataLen, const char* msg){
  int msgLen = strlen(msg);
  if (msgLen > 255) msgLen = 255;

  // Embed length in first 8 bytes (LSB)
  for (int i = 0; i < 8; i++) {
    uint8_t bit = (msgLen >> (7 - i)) & 1;
    data[i] = (data[i] & 0xFE) | bit;
  }

  // Embed secret bits at pseudo-random even indices
  uint16_t seed = 1234;
  int bitIndex = 0;
  for (int i = 8; i < msgLen * 8 + 8; i++) {
    seed = prng(seed);
    int idx = (seed % (dataLen / 2)) * 2; // keep even
    uint8_t bit = (msg[bitIndex / 8] >> (7 - (bitIndex % 8))) & 1;
    data[idx] = (data[idx] & 0xFE) | bit;
    bitIndex++;
  }
}

// ==== Record Audio ====
void recordAudio() {
  Serial.printf("Recording %d seconds...\n", RECORD_TIME);

  size_t bytes_to_read = sizeof(audioBin);
  size_t total = 0, bytes_read = 0;

  while (total < bytes_to_read) {
    i2s_read(I2S_PORT, audioBin + total, bytes_to_read - total, &bytes_read, portMAX_DELAY);
    total += bytes_read;
  }

  Serial.printf("[OK] Recorded %d bytes\n", total);

  // ==== ADDED PART: Save raw capture ====
  File rawFile = SPIFFS.open(rawFileName, FILE_WRITE);
  if (rawFile) {
    rawFile.write(audioBin, sizeof(audioBin));
    rawFile.close();
    Serial.println("[OK] Saved raw audio to SPIFFS");
  }

  // Embed Secret *before* saving
  embedSecret(audioBin, sizeof(audioBin), secretMessage);

  // Save to SPIFFS (main file)
  File f = SPIFFS.open(fileName, FILE_WRITE);
  if (!f) {
    Serial.println("Failed to open file for writing!");
    return;
  }
  f.write(audioBin, sizeof(audioBin));
  f.close();
  Serial.println("[OK] Saved audio with secret to SPIFFS");

  // ==== ADDED PART: Save stego separately ====
  File lsbFile = SPIFFS.open(lsbFileName, FILE_WRITE);
  if (lsbFile) {
    lsbFile.write(audioBin, sizeof(audioBin));
    lsbFile.close();
    Serial.println("[OK] Saved LSB audio to SPIFFS");
  }
}

// ==== Send via LoRa ====
void sendLoRa() {
  File f = SPIFFS.open(fileName, FILE_READ);
  if (!f) {
    Serial.println("File not found for LoRa send!");
    return;
  }

  Serial.printf("File opened: %s, size = %d bytes\n", fileName, f.size());

  int totalPackets = (f.size() + PACKET_SIZE - 1) / PACKET_SIZE;
  int packetIndex = 0;

  while (f.available()) {
    LoRa.beginPacket();
    int count = 0;
    while (count < PACKET_SIZE && f.available()) {
      uint8_t b = f.read();
      LoRa.write(b);
      count++;
    }
    LoRa.endPacket();
    packetIndex++;
    Serial.printf("Sent packet %d/%d (%d bytes)\n", packetIndex, totalPackets, count);
    delay(500);
  }
  f.close();
  Serial.println("Transmission complete!");
}

// ==== WebServer Handlers ====
void handleRoot() {
  String html = F("<!DOCTYPE html><html><head><meta charset='utf-8'><title>ESP32 TX</title></head><body>");
  html += F("<h2>ESP32 LoRa TX</h2><p><a href='/download'>Download audio.bin</a></p>");
  // ==== ADDED PART ====
  html += F("<p><a href='/raw'>Download raw_audio.bin</a></p>");
  html += F("<p><a href='/lsb'>Download lsb_audio.bin</a></p>");
  html += F("</body></html>");
  server.send(200, "text/html", html);
}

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

// ==== ADDED PART: Download raw/lsb ====
void handleDownloadRaw() {
  if (!SPIFFS.exists(rawFileName)) {
    server.send(404, "text/plain", "File not found");
    return;
  }
  File file = SPIFFS.open(rawFileName, FILE_READ);
  if (!file) {
    server.send(500, "text/plain", "Failed to open raw file");
    return;
  }
  server.streamFile(file, "application/octet-stream");
  file.close();
}

void handleDownloadLSB() {
  if (!SPIFFS.exists(lsbFileName)) {
    server.send(404, "text/plain", "File not found");
    return;
  }
  File file = SPIFFS.open(lsbFileName, FILE_READ);
  if (!file) {
    server.send(500, "text/plain", "Failed to open LSB file");
    return;
  }
  server.streamFile(file, "application/octet-stream");
  file.close();
}

void setup() {
  Serial.begin(115200);
  delay(1000);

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

  // I2S Init
  i2s_install();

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
  LoRa.setTxPower(17);
  Serial.println("LoRa ready.");

  // ==== WiFi Station Mode ====
  WiFi.begin(ssid, password);
  Serial.print("Connecting to WiFi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();
  Serial.print("Connected! ESP32 IP: ");
  Serial.println(WiFi.localIP());

  // Record + Save
  recordAudio();

  // Send file over LoRa
  sendLoRa();

  // Web server
  server.on("/", handleRoot);
  server.on("/download", handleDownload);
  // ==== ADDED PART ====
  server.on("/raw", handleDownloadRaw);
  server.on("/lsb", handleDownloadLSB);
  server.begin();
  Serial.println("Web server started, open / in browser and use the /download, /raw, /lsb links.");
}

void loop() {
  server.handleClient();
}
