#include "powerstate.h"

#include <Preferences.h>
#include <WiFi.h>

PowerState pwr;

void pwrLoad() {
  Preferences p;
  if (!p.begin("power", false)) {
    return;
  }
  pwr.off          = p.getBool("off", false);
  pwr.tampered     = p.getBool("tampered", false);
  pwr.stolen       = p.getBool("stolen", false);
  pwr.trackMinutes = p.getUShort("trackmin", 15);
  p.end();

  if (pwr.trackMinutes < 1 || pwr.trackMinutes > 1440) {
    pwr.trackMinutes = 15;
  }
}

// Called on state changes only, so flash wear is not a concern
void pwrSave() {
  Preferences p;
  if (!p.begin("power", false)) {
    Serial.println("[Power] Failed to open NVS");
    return;
  }
  p.putBool("off", pwr.off);
  p.putBool("tampered", pwr.tampered);
  p.putBool("stolen", pwr.stolen);
  p.putUShort("trackmin", pwr.trackMinutes);
  p.end();
}

uint8_t wifiScanTop(uint8_t *out, uint8_t maxAps) {
  if (maxAps > TRACK_MAX_APS) {
    maxAps = TRACK_MAX_APS;
  }

  // the dashboard may already have Wi-Fi up; only start and stop it if it is not
  bool wasOff = (WiFi.getMode() == WIFI_MODE_NULL);
  if (wasOff) {
    WiFi.mode(WIFI_STA);
  }

  // active scan, 120 ms per channel: about 1.6 s for the 13 EU channels
  int16_t n = WiFi.scanNetworks(false, true, false, 120);

  // keep the strongest `maxAps`, sorted by RSSI (insertion into a short list)
  int16_t idx[TRACK_MAX_APS];
  int32_t rssi[TRACK_MAX_APS];
  uint8_t count = 0;
  uint8_t usable = 0;

  for (int16_t i = 0; i < n; i++) {
    uint8_t *bssid = WiFi.BSSID(i);
    if (!bssid) {
      continue;
    }
    // randomised / locally administered addresses cannot be looked up
    if (bssid[0] & 0x02) {
      continue;
    }
    // owners can opt out of location databases with this suffix
    if (WiFi.SSID(i).endsWith("_nomap")) {
      continue;
    }
    usable++;

    int32_t r = WiFi.RSSI(i);
    uint8_t pos = count;
    while (pos > 0 && rssi[pos - 1] < r) {
      pos--;
    }
    if (pos >= maxAps) {
      continue;
    }
    uint8_t last = (count < maxAps) ? count : maxAps - 1;
    for (uint8_t j = last; j > pos; j--) {
      idx[j] = idx[j - 1];
      rssi[j] = rssi[j - 1];
    }
    idx[pos] = i;
    rssi[pos] = r;
    if (count < maxAps) {
      count++;
    }
  }

  for (uint8_t j = 0; j < count; j++) {
    memcpy(&out[j * TRACK_AP_SIZE], WiFi.BSSID(idx[j]), 6);
    out[j * TRACK_AP_SIZE + 6] = (uint8_t)(int8_t)max((int32_t)-128, min((int32_t)0, rssi[j]));
  }

  Serial.printf("[Track] Wi-Fi scan: %d networks, %d usable, %d kept\n", max((int16_t)0, n), usable, count);

  WiFi.scanDelete();
  if (wasOff) {
    WiFi.mode(WIFI_OFF);
  }

  return count;
}
