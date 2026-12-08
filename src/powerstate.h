#ifndef _POWERSTATE_H
#define _POWERSTATE_H

#include <Arduino.h>

// Power and theft state. Kept in NVS rather than only in RTC memory, so that
// pressing RST, an OTA reboot or a flat-then-recharged battery cannot reset it.
//
// The slide switch is not a power switch any more: turning it off only hides
// the device (no display, LED or e-ink updates) and sets `tampered`. The device
// is really off only after the menu's "Power off", +poweroff or a downlink, and
// is switched back on by holding the button.
struct PowerState {
  bool off = false;           // really off: wakes for the power-on hold and a daily ping
  bool tampered = false;      // switch was turned off; cleared by USB, web login, downlink or 24 h quiet
  bool stolen = false;        // set only by an owner downlink; cleared by downlink, web login or +clearflags
  uint16_t trackMinutes = 15; // tracking interval while stolen (x4 when not moving) or tampered
};

extern PowerState pwr;

#define TRACK_PORT          128     // tracking uplinks and power/theft downlinks
#define TRACK_LOW_MV        2900    // below this, no tracking uplinks or daily pings
#define OFF_PING_INTERVAL   86400   // daily ping while really off [s]
#define TAMPER_CLEAR_S      86400   // switch on and no motion for this long clears `tampered` [s]
#define TRACK_EVENT_MIN_S   60      // minimum spacing of switch-off event uplinks [s]
#define POWER_ON_HOLD_MS    3000
#define POWER_OFF_HOLD_MS   5000
#define TRACK_MAX_APS       5
#define TRACK_AP_SIZE       7       // 6 bytes BSSID + 1 byte RSSI

// Tracking uplink (port 128), byte 0
enum TrackFlags : uint8_t {
  TRACK_FLAG_SWITCH_ON = 1 << 0,    // slide switch is on
  TRACK_FLAG_TAMPERED  = 1 << 1,
  TRACK_FLAG_STOLEN    = 1 << 2,
  TRACK_FLAG_OFF       = 1 << 3,    // daily ping while really off
  TRACK_FLAG_USB       = 1 << 4,
  TRACK_FLAG_MOVED     = 1 << 5,    // motion since the previous uplink
  TRACK_FLAG_POSITION  = 1 << 6,    // a 12-byte GNSS block follows the access points
  TRACK_FLAG_EVENT     = 1 << 7,    // sent at once: switch just turned off, or just marked stolen
};

// Power/theft downlink (port 128), byte 0
enum TrackCommands : uint8_t {
  TRACK_CMD_CLEAR     = 0x00,       // clear tampered and stolen
  TRACK_CMD_STOLEN    = 0x01,       // mark stolen
  TRACK_CMD_POWER_OFF = 0x02,       // really off
  TRACK_CMD_INTERVAL  = 0x03,       // + uint16 LE minutes (1-1440)
  TRACK_CMD_POWER_ON  = 0x04,       // back on; only reaches a box that is off via its daily ping
};

void pwrLoad();
void pwrSave();

// Scan for Wi-Fi access points and write the strongest `maxAps` usable ones to
// `out` as 6 bytes BSSID + 1 byte RSSI each. Skips randomised (locally
// administered) addresses and networks whose SSID ends in "_nomap". Leaves
// Wi-Fi as it found it. Returns the number of access points written.
uint8_t wifiScanTop(uint8_t *out, uint8_t maxAps);

#endif
