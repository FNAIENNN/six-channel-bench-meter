#include <Arduino.h>
#include <SPI.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <Preferences.h>
#include <esp_mac.h>
#include "meter_sampling.h"

constexpr int CS_PIN = 10;
constexpr int MOSI_PIN = 11;
constexpr int SCK_PIN = 12;
constexpr int MISO_PIN = 13;
constexpr uint32_t SPI_HZ = 1000000;
constexpr size_t ACTIVE_CHANNELS = 6;
const char *CHANNEL_LABELS[ACTIVE_CHANNELS] = {"R", "Y", "B", "G", "IR", "IY"};
const char *CHANNEL_KINDS[ACTIVE_CHANNELS] = {"voltage", "voltage", "voltage", "voltage", "current", "current"};
constexpr uint32_t SAMPLE_INTERVAL_US = 500;
constexpr size_t SAMPLE_COUNT = 400;
constexpr size_t WAVE_STRIDE = 2;
uint16_t waveform[ACTIVE_CHANNELS][SAMPLE_COUNT / WAVE_STRIDE];
uint32_t sequence = 0;
constexpr uint16_t TELEMETRY_PORT = 37655;
WiFiUDP telemetry;
Preferences preferences;
String deviceId;
String configurationLine;
bool storageReady = false;
bool configured = false;
bool udpReady = false;
IPAddress telemetryTarget(255, 255, 255, 255);
uint32_t lastNetworkStatus = 0;

bool decodeHex(const String &encoded, String &decoded) {
  if (encoded.length() % 2) return false;
  decoded = "";
  for (size_t i = 0; i < encoded.length(); i += 2) {
    char bytes[3] = {encoded[i], encoded[i + 1], 0};
    char *end = nullptr;
    const long value = strtol(bytes, &end, 16);
    if (end != bytes + 2 || value == 0) return false;
    decoded += char(value);
  }
  return true;
}

bool decodeCredentials(const String &encoded, String &ssid, String &password) {
  const int separator = encoded.indexOf(':');
  if (separator < 0) return false;
  if (!decodeHex(encoded.substring(0, separator), ssid)
      || !decodeHex(encoded.substring(separator + 1), password)) return false;
  return ssid.length() >= 1 && ssid.length() <= 32
      && (password.isEmpty() || (password.length() >= 8 && password.length() <= 63));
}

void connectNetwork(const String &ssid, const String &password) {
  telemetry.stop();
  udpReady = false;
  WiFi.disconnect();
  WiFi.begin(ssid.c_str(), password.c_str());
}

void processConfiguration() {
  while (Serial.available()) {
    const char character = char(Serial.read());
    if (character == '\n') {
      if (configurationLine.startsWith("NETTARGET ")) {
        IPAddress candidate;
        if (candidate.fromString(configurationLine.substring(10))) {
          telemetryTarget = candidate;
          if (storageReady) preferences.putString("target", candidate.toString());
        }
        configurationLine = "";
        continue;
      }
      String ssid, password;
      const bool valid = configurationLine.startsWith("NETCONFIG ")
          && decodeCredentials(configurationLine.substring(10), ssid, password);
      bool saved = false;
      if (valid && storageReady) {
        const String encoded = configurationLine.substring(10);
        saved = preferences.putString("credentials", encoded) == encoded.length();
      }
      configurationLine = "";
      Serial.printf("{\"kind\":\"wifi-config\",\"ok\":%s}\n", saved ? "true" : "false");
      if (saved) {
        configured = true;
        connectNetwork(ssid, password);
      }
    } else if (character != '\r') {
      if (configurationLine.length() < 240) configurationLine += character;
      else configurationLine = "";
    }
  }
}

void reportNetwork() {
  if (millis() - lastNetworkStatus < 1000) return;
  lastNetworkStatus = millis();
  const bool connected = WiFi.status() == WL_CONNECTED;
  Serial.printf(
      "{\"kind\":\"wifi-status\",\"device\":\"%s\",\"configured\":%s,"
      "\"connected\":%s,\"status\":%d,\"ip\":\"%s\",\"rssi\":%d}\n",
      deviceId.c_str(), configured ? "true" : "false", connected ? "true" : "false",
      int(WiFi.status()), WiFi.localIP().toString().c_str(), connected ? WiFi.RSSI() : 0);
  // Let the USB status transfer finish between acquisition windows, rather
  // than servicing its completion interrupt during a six-channel scan.
  delay(5);
}

uint16_t readChannel(uint8_t channel) {
  // Start + single-ended channel address, packed for a 24-clock SPI transfer.
  const Mcp3208Command command = mcp3208Command(channel);
  uint8_t result[3] = {};
  digitalWrite(CS_PIN, LOW);
  SPI.transferBytes(command.bytes, result, sizeof(command.bytes));
  digitalWrite(CS_PIN, HIGH);
  delayMicroseconds(1);
  return (uint16_t(result[1] & 0x0F) << 8) | result[2];
}

void setup() {
  Serial.setTxBufferSize(4096);
  Serial.begin(115200);
  Serial.setTxTimeoutMs(30);
  pinMode(CS_PIN, OUTPUT);
  digitalWrite(CS_PIN, HIGH);
  SPI.begin(SCK_PIN, MISO_PIN, MOSI_PIN, CS_PIN);
  WiFi.persistent(false);
  WiFi.setHostname("six-channel-meter");
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  // Read the factory station address even before Wi-Fi has started connecting.
  uint8_t stationMac[6] = {};
  esp_read_mac(stationMac, ESP_MAC_WIFI_STA);
  char address[18];
  snprintf(address, sizeof(address), "%02x:%02x:%02x:%02x:%02x:%02x",
           stationMac[0], stationMac[1], stationMac[2], stationMac[3], stationMac[4], stationMac[5]);
  deviceId = address;
  deviceId.toLowerCase();
  storageReady = preferences.begin("r-meter-wifi", false);
  if (storageReady) {
    IPAddress savedTarget;
    if (savedTarget.fromString(preferences.getString("target", ""))) telemetryTarget = savedTarget;
  }
  String ssid, password;
  if (storageReady && decodeCredentials(preferences.getString("credentials", ""), ssid, password)) {
    configured = true;
    connectNetwork(ssid, password);
  }
  delay(500);
}

// Each channel has its own datagram, keeping all 200 waveform samples below
// the usual Ethernet MTU. Window sequence numbers match across the six packets.
void sendChannel(size_t channel, const SampleWindow &stats, uint32_t duration,
                 uint32_t lateSamples, uint32_t overruns, uint32_t maximumLateness,
                 uint32_t meanOffset, uint32_t uptime) {
  char output[2048];
  const int header = snprintf(output, sizeof(output),
      "{\"firmware\":\"meter-4v2i-wifi-v4\",\"device\":\"%s\",\"seq\":%lu,\"uptime_ms\":%lu,"
      "\"channel\":%u,\"label\":\"%s\",\"measurement\":\"%s\",\"active_channels\":6,\"samples\":%u,\"interval_us\":%lu,"
      "\"duration_us\":%lu,\"late_samples\":%lu,\"overruns\":%lu,"
      "\"max_lateness_us\":%lu,\"mean_scan_offset_us\":%lu,\"mean\":%.5f,\"rms_counts\":%.5f,"
      "\"min\":%u,\"max\":%u,\"wave_interval_us\":%lu,\"wave\":[",
      deviceId.c_str(), (unsigned long)sequence, (unsigned long)uptime,
      unsigned(channel), CHANNEL_LABELS[channel], CHANNEL_KINDS[channel], unsigned(SAMPLE_COUNT),
      (unsigned long)SAMPLE_INTERVAL_US, (unsigned long)duration,
      (unsigned long)lateSamples, (unsigned long)overruns,
      (unsigned long)maximumLateness, (unsigned long)meanOffset,
      stats.mean(), stats.rms(), unsigned(stats.minimum), unsigned(stats.maximum),
      (unsigned long)(SAMPLE_INTERVAL_US * WAVE_STRIDE));
  if (header < 0 || size_t(header) >= sizeof(output)) return;
  size_t used = size_t(header);
  for (size_t i = 0; i < SAMPLE_COUNT / WAVE_STRIDE; ++i) {
    const int written = snprintf(output + used, sizeof(output) - used,
                                 "%s%u", i ? "," : "", unsigned(waveform[channel][i]));
    if (written < 0 || size_t(written) >= sizeof(output) - used) return;
    used += size_t(written);
  }
  if (sizeof(output) - used < 4) return;
  output[used++] = ']'; output[used++] = '}'; output[used++] = '\n';
  if (telemetry.beginPacket(telemetryTarget, TELEMETRY_PORT)) {
    telemetry.write(reinterpret_cast<const uint8_t *>(output), used);
    telemetry.endPacket();
  }
}

void loop() {
  processConfiguration();
  reportNetwork();
  SampleWindow stats[ACTIVE_CHANNELS];
  uint32_t offsets[ACTIVE_CHANNELS] = {};
  uint32_t lateSamples = 0, overruns = 0, maximumLateness = 0;
  const uint32_t started = micros();
  uint32_t due = started;
  SPI.beginTransaction(SPISettings(SPI_HZ, MSBFIRST, SPI_MODE0));
  for (size_t i = 0; i < SAMPLE_COUNT; ++i) {
    while (int32_t(micros() - due) < 0) {}
    const uint32_t scanStarted = micros();
    const uint32_t lateness = scanStarted - due;
    if (lateness > maximumLateness) maximumLateness = lateness;
    if (lateness > 100) ++lateSamples;
    for (size_t channel = 0; channel < ACTIVE_CHANNELS; ++channel) {
      // Discard the first conversion after switching the multiplexer, allowing
      // the channel's external RC node and sampling capacitor to settle.
      readChannel(channel);
      const uint16_t sample = readChannel(channel);
      offsets[channel] += micros() - scanStarted;
      stats[channel].add(sample);
      if (i % WAVE_STRIDE == 0) waveform[channel][i / WAVE_STRIDE] = sample;
    }
    due += SAMPLE_INTERVAL_US;
    if (int32_t(micros() - due) > 0) {
      ++overruns;
      due = micros() + SAMPLE_INTERVAL_US;
    }
  }
  SPI.endTransaction();
  const uint32_t duration = micros() - started;
  ++sequence;
  const uint32_t uptime = millis();
  // Measurements use Wi-Fi only. USB retains one-time setup/status support.
  if (WiFi.status() == WL_CONNECTED) {
    if (!udpReady) udpReady = telemetry.begin(37656) != 0;
    if (udpReady) {
      for (size_t channel = 0; channel < ACTIVE_CHANNELS; ++channel) {
        sendChannel(channel, stats[channel], duration, lateSamples, overruns,
                    maximumLateness, offsets[channel] / SAMPLE_COUNT, uptime);
      }
    }
  } else if (udpReady) {
    telemetry.stop(); udpReady = false;
  }
  delay(10);
}
