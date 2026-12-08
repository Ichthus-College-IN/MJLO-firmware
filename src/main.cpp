#include <Arduino.h>
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "soc/rtc.h"
#include "driver/uart.h"

#include <Wire.h>
#include <SPI.h>

#include "pins.h"

#include "TinyGPS++.h"
#include <Adafruit_Sensor.h>
#include <Adafruit_TSL2591.h>
#include <Adafruit_LTR390.h>
#include <Adafruit_BME280.h>
#include <SensirionI2cScd4x.h>
#include <SensirionI2CSen5x.h>

#include <Adafruit_GFX.h>
#include <GxEPD2_BW.h>

#include "config.h"
#include "flash.h"
#include "lorawan.h"
#include "gnss.h"
#include "accelerometer.h"
#include "soundsensor.h"
#include "measurement.h"
#include "webserver.h"
#include "sercmd.h"
#include "display.h"
#include "powerstate.h"
#include "button.h"

#include <SD.h>

Adafruit_TSL2591 tsl;
Adafruit_BME280 bme;
Adafruit_LTR390 uv;
SensirionI2cScd4x scd4x;
SensirionI2CSen5x sen5x;
SoundSensor mic;

// e-ink display: GDEY0213B74 122x250, SSD1680 (FPC-A002 20.04.08)
GxEPD2_BW<GxEPD2_213_GDEY0213B74, GxEPD2_213_GDEY0213B74::HEIGHT> 
      epdDisplay(GxEPD2_213_GDEY0213B74(EPD_CS, TFTEPD_DC, TFTEPD_RST, EPD_BUSY));

float temp, humi, pres, lumi, db_min, db_avg, db_max;
float scd_temp, scd_hum, uva, uvb, uvc;
float pm1_0, pm2_5, pm4_0, pm10_, hum5x, temp5x, vocIndex, noxIndex;
uint16_t co2;
bool key, doGNSS, sen5xNeedsReset = true;
uint32_t tStart;

enum dipIntervals {
  FAST = 5,
  MEDIUM = 30,
  SLOW = 900,
};

RTC_DATA_ATTR bool dipMode, dipGnss, dipWifi;
RTC_DATA_ATTR dipIntervals dipInterval;

enum DeviceStates {
  IDLE,
  JOIN,
  START_GNSS,
  WAIT_SATELLITE,
  START_PM,
  START_MIC,
  MEAS_TPH,
  START_CO2,
  MEAS_LUM,
  MEAS_UV,
  MEAS_CO2,
  MEAS_MIC,
  MEAS_PM,
  WAIT_GNSS,
  SENDRECEIVE,
  SHOW_MEAS,
  SLEEP,
  TRACK_SCAN,
  TRACK_GNSS,
  TRACK_SEND,
  MENU,   // TODO
  NONE
};

DeviceStates deviceState = JOIN;
DeviceStates prevDeviceState = deviceState;
DeviceStates afterTrack = SLEEP;    // where to continue after a tracking uplink

// WiFi and webserver stuff
bool serverRunning = false;

uint16_t battMillivolts = 0;
uint32_t lastBattUpdate = 0;
bool powerIsLow = false;

RTC_DATA_ATTR uint64_t wakePins1 = 0;
RTC_DATA_ATTR int numStationaryUplinks = 0;

bool buttonActive = false;         // pressed, release not seen yet
bool buttonSwitched = false;       // this press switched the display style
uint32_t startPress = 0;
uint32_t endPress = 0;
bool wasMotion = false;
bool printGNSS = false;

RTC_DATA_ATTR uint8_t gpsBuf[sizeof(TinyGPSPlus)] = { 0 };

// Power and theft handling (see powerstate.h). Timestamps are system time and
// are shifted along when GNSS sets the clock, see syncClockFromGPS().
RTC_DATA_ATTR bool switchWasOn = true;          // slide switch position last seen
RTC_DATA_ATTR uint32_t quietSince = 0;          // last switch-on or motion, for clearing `tampered`
RTC_DATA_ATTR uint32_t lastTrackUplink = 0;     // 0 = none yet
RTC_DATA_ATTR uint32_t nextOffPing = 0;         // 0 = not scheduled
RTC_DATA_ATTR bool trackEventPending = false;   // switch was turned off, tell the owner
RTC_DATA_ATTR bool gnssFallbackWanted = false;  // moved without getting a GNSS fix
RTC_DATA_ATTR bool motionSinceTrack = false;    // while stolen: picks the tracking cadence
RTC_DATA_ATTR bool positionStale = false;       // moved since the last good fix
RTC_DATA_ATTR uint8_t gnssFailStreak = 0;       // consecutive GNSS timeouts
RTC_DATA_ATTR uint8_t gnssSkipCycles = 0;       // GNSS attempts still to skip after a timeout

bool offPing = false;               // awake only for the daily ping while really off
bool poweredOnByButton = false;     // this boot is a power-on hold, replace "UIT" on the e-ink
bool rockerWake = false;            // woken by the rocker: only for its tamper uplink, see setup()
bool powerOffRequested = false;     // by downlink; handled at the top of loop()
bool gnssRunning = false;
bool vextIsOn = false;
bool radioReady = false;            // radio.begin() has run, see prepareDeepSleep()
uint32_t gnssStartTime = 0;
uint8_t trackAps[TRACK_MAX_APS * TRACK_AP_SIZE];
uint8_t trackApCount = 0;

void powerOffNow();

IRAM_ATTR void onMotion() {
  detachInterrupt(ACC_INT);
  webAccelPending = true;   // report every trigger to the web UI, even a repeat
  if(isMotion) {
    return;
  }
  isMotion = true;
  // while stolen, motion only picks the tracking cadence, see sendTrackUplink()
  if(!cfg.operation.mobile || pwr.stolen) {
    return;
  }
  if(nextUplink < tNow) {
    // do nothing, already waiting for uplink
  } else if(prevUplink + uplinkOffset > tNow) {
    // if motion-activated but not yet time for uplink, reschedule to short interval
    scheduleUplink(uplinkOffset, prevUplink);
  } else if(uplinkOffset) {
    // if motion-activated and already time for uplink, reschedule to now
    scheduleUplink(0, tNow);
  }
}

int ext1WakePinStatus() {
    uint64_t mask = esp_sleep_get_ext1_wakeup_status();
    int pin = 0;
    for(; mask > 1; mask >>= 1) {
        pin++;
    }
    return(pin);
}

void writeUplinkToLog() {
  time_t now = time(NULL);
  struct tm *timeInfo = localtime(&now);

  snprintf(newDateBuf, 11, "%04d-%02d-%02d", 
           timeInfo->tm_year + 1900, timeInfo->tm_mon + 1, timeInfo->tm_mday);
           
  if (newDateBuf != dateBuf)
    checkAvailableStorage(newDateBuf);
  memcpy(dateBuf, newDateBuf, 11);

  char line[128];
  memset(line, 0, sizeof(line));
  int pos = 0;
  pos += snprintf(&line[pos], sizeof(line) - pos, "%04d-%02d-%02d,", timeInfo->tm_year + 1900, timeInfo->tm_mon + 1, timeInfo->tm_mday);
  pos += snprintf(&line[pos], sizeof(line) - pos, "%02d:%02d:%02d,", timeInfo->tm_hour, timeInfo->tm_min, timeInfo->tm_sec);
  pos += snprintf(&line[pos], sizeof(line) - pos, "%016llX,", cfg.actvn.otaa.devEUI);
  pos += snprintf(&line[pos], sizeof(line) - pos, "% 3d,", fPort);
  for (int i = 0; i < frameUpSize; i++) {
    pos += snprintf(&line[pos], sizeof(line) - pos, "%02X", frameUp[i]);
  }
  pos += snprintf(&line[pos], sizeof(line) - pos, "\n");

  Serial.printf("[%s] %s", dateBuf, line);
  File file = LittleFS.open("/" + String(dateBuf) + ".csv", "a");
  file.write((uint8_t*)line, pos);
  file.close();
  RADIOLIB_DEBUG_PROTOCOL_HEXDUMP((uint8_t*)line, pos);
}

// calculate relative humidity for T2 based on T1 and RH1
// it is only valid at constant absolute humidity - which is the case
// for two sensors side by side in our box
// https://sensirion.com/media/documents/A419127A/6836C0D2/Sensirion_AppNotes_Humidity_Sensors_at_a_Glance.pdf
float convertRH(float RH1, float T1, float T2) {
  // RH1 = original relative humidity (%)
  // T1  = original temperature (°C)
  // T2  = target temperature (°C)

  float exponent = 4283.78 * (T1 - T2) / ((243.12 + T1) * (243.12 + T2));
  float RH2 = RH1 * exp(exponent);

  // Clamp to physical limits
  if (RH2 > 100.0) RH2 = 100.0;
  if (RH2 < 0.0) RH2 = 0.0;
  return(RH2);
}

// A position is only worth sending if the receiver has one and the device has
// not moved since; a timed-out GNSS attempt leaves positionStale set
bool positionValid() {
  return gps.location.isValid() && !positionStale;
}

uint8_t batteryByte() {
  return max(0, min(255, int((battMillivolts - 2500) / 10)));
}

// 12 bytes: lat, lng (int32 1e-7 deg, sign bit), alt (0.1 m, sign bit), hdop x10, sats
size_t appendGnssBlock(uint8_t *buf) {
  uint32_t rawLat = abs(gps.location.lat()) * 10000000;
  if (gps.location.lat() < 0)
    rawLat |= (1ul << 31);
  uint32_t rawLng = abs(gps.location.lng()) * 10000000;
  if (gps.location.lng() < 0)
    rawLng |= (1ul << 31);
  uint16_t rawAlt = abs(gps.altitude.meters()) * 10;
  if (gps.altitude.meters() < 0)
    rawAlt |= (1ul << 15);
  uint8_t rawHdop = (int)(gps.hdop.hdop() * 10);
  uint8_t rawSats = gps.satellites.value();

  memcpy(&buf[0], &rawLat, 4);
  memcpy(&buf[4], &rawLng, 4);
  memcpy(&buf[8], &rawAlt, 2);
  memcpy(&buf[10], &rawHdop, 1);
  memcpy(&buf[11], &rawSats, 1);
  return 12;
}

/* Prepares the payload of the frameUp */
uint8_t prepareTxFrame() {
  uint8_t port = 1;             // default port 1
  if(isMotion) port |= BIT(1);  // set second bit in case of motion

  Serial.printf("Battery: %d mV\n", battMillivolts);

  // battery
  frameUp[0] = batteryByte();

  // SCD41 temperature and recalculated humidity
  uint16_t rawTemp = (uint16_t)max(0, min(32767, int(abs(scd_temp) * 100)));
  if (scd_temp < 0)
    rawTemp |= (uint16_t(1) << 15);
  memcpy(&frameUp[1], &rawTemp, 2);
  float recalcHumi = convertRH(humi, temp, scd_temp);
  Serial.printf("Temp: %.1f, humi: %.1f\n", scd_temp, recalcHumi);
  frameUp[3] = max(0, min(255, int(recalcHumi * 2)));

  // pressure
  uint16_t rawPres = max(0, min(65535, int(pres * 10)));
  memcpy(&frameUp[4], &rawPres, 2);

  // luminosity
  uint16_t rawLumi = max(0, min(65535, int(lumi)));
  memcpy(&frameUp[6], &rawLumi, 2);

  // uv(-a)
  uint16_t rawUva = max(0, min(65535, (int)uva));
  memcpy(&frameUp[8], &rawUva, 2);

  // db: min, avg, max
  frameUp[10] = max(0, min(255, int((db_min - 32) * 4)));
  frameUp[11] = max(0, min(255, int((db_avg - 32) * 4)));
  frameUp[12] = max(0, min(255, int((db_max - 32) * 4)));

  // co2
  uint16_t rawCO2 = (uint16_t)max(0, min(65535, (int)co2));
  memcpy(&frameUp[13], &rawCO2, 2);

  // pm2.5, pm10
  uint16_t rawPM25 = max(0, min(4095, int(pm2_5 * 10)));
  uint16_t rawPM10 = max(0, min(4095, int(pm10_ * 10)));
  frameUp[15] = (uint8_t)rawPM25;             // pm2.5 LSB
  frameUp[16] = (uint8_t)rawPM10;             // pm10  LSB
  frameUp[17] = ((rawPM25 >> 8) << 4) | (rawPM10 >> 8);   // pm2.5 | pm10 MSB

  frameUpSize = 18;

  if(dipInterval == FAST) {  // includes VOC and NOx
    port |= BIT(2);
    
    uint16_t rawVoc = vocIndex*10;
    uint16_t rawNox = noxIndex*10;
    memcpy(&frameUp[frameUpSize+0], &rawVoc, 2);
    memcpy(&frameUp[frameUpSize+2], &rawNox, 2);
    
    frameUpSize += 4;
  }
  // without a current fix (GNSS timed out, or skipped after earlier timeouts)
  // the position is left out and bit 3 of the port stays clear
  if(dipGnss && positionValid()) {
    port |= BIT(3);
    frameUpSize += appendGnssBlock(&frameUp[frameUpSize]);
  }

  return port;
}

void parseDownlink() {
  switch(eventDown.fPort) {
    case 1: {
      if(frameDownSize != 2) {
        return;
      }
      scd4x.stopPeriodicMeasurement();
      uint16_t targetCO2 = 0, correctedCO2 = 0;
      targetCO2 |= frameDown[0];
      targetCO2 |= (frameDown[1] << 8);
      scd4x.performForcedRecalibration(targetCO2, correctedCO2);
    } break;
    case 2: {
      scd4x.stopPeriodicMeasurement();
      if(frameDownSize == 1 && frameDown[0] == 0) {
        scd4x.setAutomaticSelfCalibrationEnabled((uint16_t)frameDown[0]);
      } else
      if(frameDownSize == 3 && frameDown[0] == 1) {
        scd4x.setAutomaticSelfCalibrationEnabled((uint16_t)frameDown[0]);
        scd4x.setAutomaticSelfCalibrationTarget((uint16_t)(400 + frameDown[1]));
        scd4x.setAutomaticSelfCalibrationStandardPeriod((uint16_t)frameDown[2]);
      } else {
        return;
      }
      scd4x.persistSettings();
    } break;
    case 3: {
      // Downlink format (port 3): timezone and DST
      // payload: int16_t timezoneMinutes (LE), int16_t dstMinutes (LE)
      if(frameDownSize >= 4) {
        int16_t tz = (int16_t)(frameDown[0] | (frameDown[1] << 8));
        int16_t dst = (int16_t)(frameDown[2] | (frameDown[3] << 8));
        // apply via existing setter to validate and persist
        String k1 = "timezone";
        String v1 = String((int)tz);
        doSetting(k1, v1);
        String k2 = "dst";
        String v2 = String((int)dst);
        doSetting(k2, v2);
        Serial.printf("[Downlink] timezone set to %d minutes, dst %d minutes\n", tz, dst);
      }
    } break;
    case TRACK_PORT: {
      // power and theft control, see TrackCommands in powerstate.h
      if(frameDownSize < 1) {
        return;
      }
      switch(frameDown[0]) {
        case TRACK_CMD_CLEAR:
          Serial.println("[Downlink] Tamper and theft flags cleared");
          pwr.tampered = false;
          pwr.stolen = false;
          pwrSave();
          break;
        case TRACK_CMD_STOLEN:
          Serial.println("[Downlink] Marked stolen");
          pwr.tampered = true;
          pwr.stolen = true;
          pwrSave();
          trackEventPending = true;   // confirm with a tracking uplink straight away
          break;
        case TRACK_CMD_POWER_OFF:
          Serial.println("[Downlink] Power off requested");
          powerOffRequested = true;
          break;
        case TRACK_CMD_INTERVAL: {
          if(frameDownSize < 3) {
            return;
          }
          uint16_t minutes = frameDown[1] | (frameDown[2] << 8);
          if(minutes < 1 || minutes > 1440) {
            return;
          }
          Serial.printf("[Downlink] Tracking interval set to %d minutes\n", minutes);
          pwr.trackMinutes = minutes;
          pwrSave();
        } break;
        case TRACK_CMD_POWER_ON:
          if(pwr.off) {
            Serial.println("[Downlink] Powered back on");
            pwr.off = false;
            pwrSave();
          }
          break;
        default:
          break;
      }
    } break;
    default: {
    } break;
  }
}

void sendUplink() {
  fPort = prepareTxFrame();           // parse payload
  prevUplink = tNow;
  int16_t window = node.sendReceive(frameUp, frameUpSize, fPort, frameDown, &frameDownSize, 
                                    cfg.uplink.confirmed, &eventUp, &eventDown);
  
  if(window < 0) {
    PRINTF("[LoRaWAN] Error while sending uplink: code %d\r\n", window);
  }
  if(window > 0) {
    PRINTF("[LoRaWAN] Downlink in RX%d: fPort %d, %d bytes", window, eventDown.fPort, (int)frameDownSize);
    wasDownlink = true;
    parseDownlink();
  } else {
    wasDownlink = false;
  }
  rssi = radio.getRSSI();
  snr = radio.getSNR();

  writeUplinkToLog();  // write info to log
}

void setupSerial() {
  Serial.setTimeout(50);
  Serial.begin(115200);
  // Serial.setDebugOutput(false);

  const uart_port_t uart_num = UART_NUM_0;
  uart_config_t uart_config = {
      .baud_rate = 115200,
      .data_bits = UART_DATA_8_BITS,
      .parity = UART_PARITY_DISABLE,
      .stop_bits = UART_STOP_BITS_1,
      .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
      .source_clk = UART_SCLK_APB,
  };

  // Configure UART parameters
  ESP_ERROR_CHECK(uart_param_config(uart_num, &uart_config));
}

void closeSerial() {
  Serial.flush();
  Serial.end();
}


void VextOn() {
  // pinMode(V_EXT, INPUT_PULLUP);
  pinMode(V_EXT, OUTPUT);
  digitalWrite(V_EXT, HIGH);
  vextIsOn = true;
  displayBusUnpark();
}

void VextOff() {
  // pinMode(V_EXT, INPUT_PULLDOWN);
  pinMode(V_EXT, OUTPUT);
  digitalWrite(V_EXT, LOW);
  vextIsOn = false;
  displayAllOff();    // the colour display lost power, so it has to be initialised again
  displayBusPark();
}

void readDip() {
  uint8_t dip1 = !digitalRead(DIP1);
  uint8_t dip2 = !digitalRead(DIP2);
  uint8_t dip3 = !digitalRead(DIP3);
  uint8_t dip = (dip1 << 2) | (dip2 << 1) | (dip3 << 0);
  switch(dip) {
    case 0b000:
      dipInterval = SLOW, dipMode = OTAA, dipGnss = true, dipWifi = false;
      break;
    case 0b100:
      dipInterval = MEDIUM, dipMode = OTAA, dipGnss = true, dipWifi = false;
      break;
    case 0b010:
      dipInterval = SLOW, dipMode = ABP, dipGnss = true, dipWifi = false;
      break;
    case 0b110:
      dipInterval = MEDIUM, dipMode = ABP, dipGnss = true, dipWifi = false;
      break;
    case 0b001:
      dipInterval = SLOW, dipMode = OTAA, dipGnss = false, dipWifi = false;
      break;
    case 0b101:
      dipInterval = MEDIUM, dipMode = OTAA, dipGnss = false, dipWifi = false;
      break;
    case 0b011:
      dipInterval = MEDIUM, dipMode = OTAA, dipGnss = false, dipWifi = true;
      break;
    case 0b111:
      dipInterval = FAST, dipMode = OTAA, dipGnss = false, dipWifi = true;
      break;
    default:
      dipInterval = SLOW, dipMode = OTAA, dipGnss = true, dipWifi = false;
      break;
  }

  Serial.printf("DIP: %d%d%d, Int: %d, Mode: %d, Gnss: %d, WiFi: %d\n", 
                dip1, dip2, dip3, dipInterval, dipMode, dipGnss, dipWifi);
}

// The colour display (powered by Vext) shares RST, DC, SCK and MOSI with the
// e-ink. While Vext is off, a high line feeds it, and through Vext the GNSS,
// via its protection diodes (~50 mA). So the lines are parked low whenever Vext
// is off and the e-ink is not refreshing. RST low holds the hibernating e-ink in
// reset, which keeps its image; GxEPD2 resets it before the next refresh anyway.
static const uint8_t displayPins[] = { EPD_CS, TFT_CS, TFTEPD_RST, TFTEPD_DC, TFTEPD_SCK, TFTEPD_MOSI };

void displayBusPark() {
  if(vextIsOn) {
    return;
  }
  spiST.end();    // releases SCK and MOSI
  for(uint8_t pin : displayPins) {
    pinMode(pin, OUTPUT);
    digitalWrite(pin, LOW);
  }
}

void displayBusUnpark() {
  for(uint8_t pin : { EPD_CS, TFT_CS, TFTEPD_DC, TFTEPD_RST }) {
    pinMode(pin, OUTPUT);
    digitalWrite(pin, HIGH);
  }
  spiST.begin(TFTEPD_SCK, TFTEPD_MISO, TFTEPD_MOSI, TFT_CS);   // no-op if not ended
}

// LoRaWAN sleep callback. RadioLib calls it for every wait over 10 ms and times
// the receive windows from when it returns:
// - While the radio transmits or receives, return as soon as DIO1 rises.
// - Before RX1 and RX2 the radio sleeps (BUSY high): light-sleep through most of
//   the wait, at 5 mA instead of 45 mA. Light sleep moves millis() on by an
//   estimate from the RC oscillator that can be some 15 ms off over 5 s, so the
//   sleep is also timed against a fresh calibration and the difference waited
//   out. That difference adds up from the end of the uplink, as RX2 is timed
//   from there too.
// No light sleep on USB, Wi-Fi, BLE or with Vext on. The button ends it early
// (and the wait goes on awake); a motion pulse during it is missed.
int64_t lwSleepSkewUs = 0;    // how far millis() ran ahead since the end of the uplink

void lwSleep(RadioLibTime_t ms) {
  int64_t start = esp_timer_get_time();
  bool radioAsleep = digitalRead(SX_BUSY) == HIGH;
  delayMicroseconds(50);
  radioAsleep = radioAsleep && digitalRead(SX_BUSY) == HIGH;

  if(!radioAsleep) {
    while(esp_timer_get_time() - start < (int64_t)ms * 1000 && digitalRead(SX_DIO1) == LOW) {
      yield();
    }
    if(digitalRead(SX_DIO1) == HIGH && radio.checkIrq(RADIOLIB_IRQ_TX_DONE) == 1) {
      lwSleepSkewUs = 0;
    }
    return;
  }

  int64_t end = start + (int64_t)ms * 1000 + lwSleepSkewUs;

  if(ms > 200 && !usbState && wifiMode == WIFI_MODE_NULL && ble.state == BLE_INACTIVE && !vextIsOn) {
    uint32_t period = rtc_clk_cal(RTC_CAL_RTC_MUX, 1024);    // ~7.5 ms
    int64_t earlyUs = (20 + ms / 50) * 1000;                 // the wakeup timer runs on the RC too

    // NSS must stay high (a low edge wakes the radio)
    static const uint8_t heldPins[] = { SX_CS, V_EXT, V5_CTRL };
    for(uint8_t pin : heldPins)    { gpio_hold_en((gpio_num_t)pin); }
    for(uint8_t pin : displayPins) { gpio_hold_en((gpio_num_t)pin); }

    uint64_t rtc0 = rtc_time_get();
    int64_t us0 = esp_timer_get_time();
    esp_sleep_enable_timer_wakeup((uint64_t)max(end - us0 - earlyUs, (int64_t)1000));
    gpio_wakeup_enable((gpio_num_t)KEY, GPIO_INTR_LOW_LEVEL);
    esp_sleep_enable_gpio_wakeup();
    esp_light_sleep_start();
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
    gpio_wakeup_disable((gpio_num_t)KEY);
    int64_t us1 = esp_timer_get_time();
    uint64_t rtc1 = rtc_time_get();

    int64_t skew = (us1 - us0) - (int64_t)rtc_time_slowclk_to_us(rtc1 - rtc0, period);
    if(period && llabs(skew) < 200000) {    // a failed calibration returns 0
      lwSleepSkewUs += skew;
      end += skew;
    }

    for(uint8_t pin : heldPins)    { gpio_hold_dis((gpio_num_t)pin); }
    for(uint8_t pin : displayPins) { gpio_hold_dis((gpio_num_t)pin); }
  }

  while(esp_timer_get_time() < end) {
    yield();
  }
}

// Right before esp_deep_sleep_start(); setup() releases the holds. The radio's
// SPI bus is left floating: the MicroSD module pulls it up.
void prepareDeepSleep() {
  // sleep() alone does not wait for BUSY: on a radio that is already asleep its
  // NSS edge wakes it and the command is lost, leaving it in standby (+1.8 mA)
  if(radioReady) {
    radio.standby();
    radio.sleep();
  }

  // floating, these switch Vext and the SEN55's boost converter partly on
  pinMode(V_EXT, OUTPUT);
  digitalWrite(V_EXT, LOW);
  gpio_hold_en((gpio_num_t)V_EXT);
  pinMode(V5_CTRL, OUTPUT);
  digitalWrite(V5_CTRL, LOW);
  gpio_hold_en((gpio_num_t)V5_CTRL);

  // digital pads, which only stay held with gpio_deep_sleep_hold_en() as well
  for(uint8_t pin : displayPins) {
    pinMode(pin, OUTPUT);
    digitalWrite(pin, LOW);
    gpio_hold_en((gpio_num_t)pin);
  }
  gpio_deep_sleep_hold_en();

  // as a wake source the button becomes an RTC pin, whose own pull-up is off
  rtc_gpio_pullup_en((gpio_num_t)KEY);
  rtc_gpio_pulldown_dis((gpio_num_t)KEY);
}

// Really off: only the button (held for POWER_ON_HOLD_MS, checked in setup())
// and the daily ping wake the device. The slide switch is not a wake source.

void sleepOff() {
  memcpy(gpsBuf, &gps, sizeof(TinyGPSPlus));
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);

  // never arm the button while it is still held (e.g. right after the
  // power-off hold), or it would wake straight back up
  pinMode(KEY, INPUT_PULLUP);
  uint32_t start = millis();
  while(digitalRead(KEY) == LOW && millis() - start < 10000) {
    delay(10);
  }
  esp_sleep_enable_ext0_wakeup((gpio_num_t)KEY, LOW);

  if(!powerIsLow && battMillivolts >= TRACK_LOW_MV) {
    if(nextOffPing <= tNow || nextOffPing - tNow > OFF_PING_INTERVAL) {
      nextOffPing = tNow + OFF_PING_INTERVAL;
    }
    esp_sleep_enable_timer_wakeup((uint64_t)(nextOffPing - tNow) * 1000000ULL);
  }

  prepareDeepSleep();
  esp_deep_sleep_start();
}

void turnOff() {
  if(pwr.off) {
    sleepOff();
  }

  memcpy(gpsBuf, &gps, sizeof(TinyGPSPlus));
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);

  // the slide switch no longer decides whether the device runs: it keeps
  // measuring with the switch off, it is only hidden
  bool switchOn = digitalRead(POWER) == HIGH;

  if(!powerIsLow) {
    // wake up MEDIUM seconds early to measure; signed maths so that an uplink
    // that is (nearly) due doesn't underflow into a ~136 year sleep
    int64_t timeToSleep = (int64_t)nextUplink - (int64_t)tNow - MEDIUM;
    if(timeToSleep < 1) {
      timeToSleep = 1;
    }
    esp_sleep_enable_timer_wakeup((uint64_t)timeToSleep * 1000000ULL);

    // EXT0: accelerometer
    esp_sleep_enable_ext0_wakeup((gpio_num_t)ACC_INT, HIGH);
  } else {
    // EXT0: user button only
    esp_sleep_enable_ext0_wakeup((gpio_num_t)KEY, LOW);
  }

  // EXT1: changes of the slide switch, and the button unless the device is hidden
  // (all EXT1 pins share one level, so a switch that is off waits for HIGH)
  uint64_t wakePins1 = 1ULL << POWER;
  esp_sleep_ext1_wakeup_mode_t wakeLevel1;
  if(switchOn) {
    if(!displaySuppressed) {
      wakePins1 |= 1ULL << KEY;
    }
    wakeLevel1 = ESP_EXT1_WAKEUP_ANY_LOW;
  } else {
    wakeLevel1 = ESP_EXT1_WAKEUP_ANY_HIGH;
  }
  esp_sleep_enable_ext1_wakeup(wakePins1, wakeLevel1);

  prepareDeepSleep();
  esp_deep_sleep_start();
}

void uplinkASAP(int val = -1) {
  (void)val;
  if(nextUplink > tNow) {
    scheduleUplink(0, tNow);
  } else {
    scheduleUplink(-cfg.operation.timeout, tNow);
  }
}

int execCommand(String &command) {
  if (deviceState == SENDRECEIVE)
    return busyError;
  
  int idx =    command.indexOf('\n');
  if (idx > 0) command.remove(idx);

      idx =    command.indexOf('\r');
  if (idx > 0) command.remove(idx);

  if (command.length() <= 1 || !command.startsWith("+"))
    return formatError;

  String key = "";
  String value = "";
  if (command.indexOf("=") > 0) {
    key = command.substring(1, command.indexOf("="));
    value = command.substring(command.indexOf("=") + 1, command.length());
  } else {
    key = command.substring(1, command.length());
  }
  key.toLowerCase();

  if (key == "cat") {
    return(serialDumpFile(value));
  }

  if (command.indexOf("=") > 0) {
    int state = doSetting(key, value);
    return state;
  }

  if (key == "at") {
    Serial.print(printFullConfig(true));
    Serial.printf("\n");
  } else
  if (key == "scan") {
    Serial.println("Scanning for networks...");
    setCpuFrequencyMhz(240);
    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
    delay(100);
    int n = WiFi.scanNetworks();
    Serial.println("Scan done");
    if (n == 0) {
        Serial.println("no networks found");
    } else {
        Serial.print(n);
        Serial.println(" networks found");
        for (int i = 0; i < n; ++i) {
            Serial.print(i + 1);
            Serial.print(": ");
            Serial.print(WiFi.SSID(i));
            Serial.print(" (");
            Serial.print(WiFi.RSSI(i));
            Serial.print(")");
            Serial.println((WiFi.encryptionType(i) == WIFI_AUTH_OPEN)?" ":"*");
            delay(10);
        }
    }
    Serial.println("");
    setCpuFrequencyMhz(40);
  } else
  if (key == "ls") {
    return(serialListFiles());
  } else
  if (key == "load") {
    loadConfig();
  } else
  if (key == "check") {
    checkAvailableStorage("1999-99-99");
  } else
  if (key == "join") {
    node.clearSession();
    deviceState = JOIN;
  } else
  if (key == "devaddr") {
    Serial.printf("DevAddr: %08X\n", node.getDevAddr());
  } else
  if (key == "wipecfg") {
    // One NVS transaction for the whole table, rather than reopening it once
    // per setting the way the old loop did.
    configMgr.resetAll();
    deviceState = JOIN;
  } else
  if (key == "wipelw") {
    store.begin("radiolib");
    store.remove("nonces");
    store.end();
    node.clearSession();
    deviceState = JOIN;
  } else
  if (key == "uplink") {
    if (deviceState == WAIT_GNSS) {
      deviceState = SENDRECEIVE;
    }
    else if (node.isActivated()) {
      deviceState = START_PM;
    }
    else if(deviceState == JOIN) {
      uplinkASAP();
    }
  } else
  if (key == "sleep") {
    turnOff();
  } else
  if (key == "restart") {
    ESP.restart();
  } else
  if (key == "accel") {
    while(Serial.available() < 5) {
      if(!digitalRead(ACC_INT)) {
        yield();
        continue;
      }

      Serial.println("Motion");
      isMotion = false;

      // wait for the pulse to end, but never block on an interrupt that stays asserted
      uint32_t start = millis();
      while(digitalRead(ACC_INT) && millis() - start < 1000 && Serial.available() < 5) {
        yield();
      }
      if(digitalRead(ACC_INT)) {
        Serial.println("ACC_INT stuck high - check the interrupt routing");
        break;
      }
    }
    (void)Serial.readString();
  } else 
  if (key == "gnss") {
    printGNSS = !printGNSS;
  } else 
  if (key == "id") {
    uint64_t chipId = ESP.getEfuseMac();
    Serial.printf("%04X",(uint16_t)(chipId>>32)); // print first two bytes
    Serial.printf("%08X\n",(uint32_t)chipId);   // print lower four bytes

    // the same identifiers, as the web UI expects them at its login page
    Serial.printf("Web user: %02X-%02X-%02X-%02X-%02X-%02X\n",
                  (uint8_t)(chipId >> 40), (uint8_t)(chipId >> 32), (uint8_t)(chipId >> 24),
                  (uint8_t)(chipId >> 16), (uint8_t)(chipId >>  8), (uint8_t)(chipId));
    char pw[16];
    webDefaultPassword(pw, sizeof(pw));
    Serial.printf("Web pass: %s (default; use +webpass to restore it)\n", pw);
  } else
  if (key == "webpass") {
    webResetPassword();
    Serial.println("Web password reset to the default device code");
  } else
  if (key == "dip") {
    VextOn();
    readDip();
  } else
  if (key == "theft") {
    Serial.printf("Off: %d, tampered: %d, stolen: %d, switch: %s, hidden: %d\n",
                  pwr.off, pwr.tampered, pwr.stolen, digitalRead(POWER) ? "on" : "off", displaySuppressed);
    Serial.printf("Tracking every %d min, last tracking uplink %d s ago, quiet for %d s\n",
                  pwr.trackMinutes, lastTrackUplink ? (int)(tNow - lastTrackUplink) : -1, (int)(tNow - quietSince));
    Serial.printf("GNSS failures in a row: %d, attempts to skip: %d\n", gnssFailStreak, gnssSkipCycles);
  } else
  if (key == "clearflags") {
    pwr.tampered = false;
    pwr.stolen = false;
    pwrSave();
    Serial.println("Tamper and theft flags cleared");
  } else
  if (key == "poweroff") {
    powerOffNow();
  }
  else {
    return commandError;
  }

  return noError;
}

void wifiEnable(int val) {
  (void)val;

  setCpuFrequencyMhz(240);  // the async server needs the headroom
  wifiMode = WIFI_MODE_STA;
  if (connectWiFi()) {
    start_file_browser();
    serverRunning = true;
  }
}

void wifiDisable(int val) {
  (void)val;
  if(serverRunning) {
    end_file_browser();
    serverRunning = false;
  }
  disconnectWiFi();
  setCpuFrequencyMhz(80);   // back to the normal operating clock
}

// Used by the web UI's Sandbox page (declared in webserver.h)
uint32_t webGetDevAddr() {
  return node.getDevAddr();
}

// ============================================================
// Serial console hooks (declared in sercmd.h)
//
// The console runs on this loop and reaches into the state machine through
// these, rather than including lorawan.h - which defines its globals in the
// header and can only be included once.
// ============================================================

// Anything that would disturb a transmission in progress answers EBUSY instead
// of racing it; the radio is mid-frame and the RX windows are still to come.
bool sercmdDeviceBusy() {
  return deviceState == SENDRECEIVE;
}

void sercmdRequestUplink() {
  if (deviceState == WAIT_GNSS) {
    deviceState = SENDRECEIVE;
  } else if (node.isActivated()) {
    deviceState = START_PM;
  } else if (deviceState == JOIN) {
    uplinkASAP();
  }
}

void sercmdRequestJoin() {
  node.clearSession();
  deviceState = JOIN;
}

void sercmdRequestSleep() {
  turnOff();
}

void sercmdWipeLoRaWAN() {
  store.begin("radiolib");
  store.remove("nonces");
  store.end();
  node.clearSession();
  deviceState = JOIN;
}

uint32_t sercmdDevAddr() {
  return node.getDevAddr();
}

bool sercmdActivated() {
  return node.isActivated();
}

// WIFI SET has already associated by the time this is called, so the radio is
// usually up and only the server is missing; wifiEnable() would otherwise
// spend another association attempt re-joining a network it is already on.
void sercmdWifiUp() {
  setCpuFrequencyMhz(240);
  if (wifiMode == WIFI_MODE_NULL) {
    wifiEnable();
    return;
  }
  wifiAfterJoin();
  if (!serverRunning) {
    start_file_browser();
    serverRunning = true;
  }
}

void sercmdWifiDown() {
  wifiDisable();
}

uint16_t sercmdBatteryMillivolts() {
  return battMillivolts;
}

// check if the battery has enough juice
// if not, flash LED a few times and go into infinite deepsleep
// being connected to USB power is also OK
void goLowPower() {
  powerIsLow = true;
  pinMode(LED_B, OUTPUT);
  for(int i = 0; i < 4; i++) {
    digitalWrite(LED_B, HIGH);
    delay(200);
    digitalWrite(LED_B, LOW);
    delay(200);
  }
  turnOff();
}

static float zweighting[] = Z_WEIGHTING;    // weighting lists
static Measurement zMeasurement( zweighting);  // measurement buffers

volatile bool mic_stop = false;
volatile bool mic_stopped = false;

void mic_get_db(void * params) {

  mic.offset(-1.8);    // for SPH0645
  mic.begin(BCLK, LRCLK, DIN);
  long startMic = millis();
  bool reset = false;

  while (!mic_stop) {
    float* energy = mic.readSamples();
    zMeasurement.update(energy);
    if (millis() - startMic > 3000) {
      if (!reset) {
        zMeasurement.reset();
        reset = true;
      }
    }
  }
  zMeasurement.calculate();
  mic.disable();
  mic_stopped = true;
  vTaskDelete(NULL);
}

// Function to extract the decimal part and return it as a String without the integer part
String to_decimal(float value) {
  String decimalString = String(value, 1);
  int pos = decimalString.indexOf(".");
  return decimalString.substring(pos);
}

// device name, firmware version and battery bar along the bottom of the e-ink
void drawEinkFooter() {
  epdDisplay.setTextSize(1);
  epdDisplay.setCursor(3, 228);
  epdDisplay.printf("%s", cfg.wl2g4.name.substring(0, 11));
  epdDisplay.setCursor(78, 228);
  epdDisplay.printf(MJLO_VERSION);

  int width = map((int)battMillivolts, 2850, 4050, 0, 104);
  width = max(0, min(104, width));
  epdDisplay.drawRoundRect(7, 240, 106, 11, 2, GxEPD_BLACK);
  epdDisplay.fillRect(8, 241, width, 9, GxEPD_BLACK);
  epdDisplay.fillRect(8 + width, 241, 104 - width, 9, GxEPD_WHITE);
}

void display_battery() {
  displayBusUnpark();

  epdDisplay.setRotation(0);
  epdDisplay.setTextColor(GxEPD_BLACK, GxEPD_WHITE);
  epdDisplay.setFont(0);

  epdDisplay.setPartialWindow(0, 228, 120, 22);
  epdDisplay.firstPage();
  do
  {
    drawEinkFooter();
  }
  while (epdDisplay.nextPage());

  epdDisplay.hibernate();
  displayBusPark();
}

// The e-ink shows a status screen. A partial refresh over its big word leaves a
// faint image, so the measurements that replace it get a full refresh.
bool einkShowsStatus = false;

// a full-screen word with up to three lines of explanation, centred; used for
// "UIT" when really off (so staff can tell it apart from a hidden device) and
// "AAN" after powering on, until the first measurements replace it
void display_status(const char *word, const char *line1, const char *line2, const char *line3) {
  displayBusUnpark();
  einkShowsStatus = true;

  const int16_t panelWidth = 122;   // the built-in font is 6 px per character at size 1
  auto centred = [&](const char *text, uint8_t size, int16_t y) {
    epdDisplay.setTextSize(size);
    epdDisplay.setCursor(max(0, (panelWidth - (int)strlen(text) * 6 * size) / 2), y);
    epdDisplay.print(text);
  };

  epdDisplay.setRotation(0);
  epdDisplay.setTextColor(GxEPD_BLACK, GxEPD_WHITE);
  epdDisplay.setFont(0);

  epdDisplay.setFullWindow();
  epdDisplay.firstPage();
  do
  {
    epdDisplay.fillScreen(GxEPD_WHITE);
    centred(word, 4, 70);
    centred(line1, 1, 125);
    centred(line2, 1, 137);
    centred(line3, 1, 149);
    epdDisplay.drawFastHLine(0, 226, 120, GxEPD_BLACK);
    drawEinkFooter();
  }
  while (epdDisplay.nextPage());

  epdDisplay.hibernate();
  displayBusPark();
}

void display_value(float val, String unit, int16_t x, int16_t y) { 
  epdDisplay.setCursor(x, y);
  epdDisplay.print(int(val));
  epdDisplay.setCursor(x, y+8);
  epdDisplay.print(to_decimal(val));
  epdDisplay.setCursor(x, y+16);
  epdDisplay.print(unit);
}

void display_eink() {
  displayBusUnpark();

  // display system time in DD-MM-YYYY HH:MM:SS using configured timezone + DST
  time_t now = time(NULL);
  time_t adj = now + (cfg.timezoneMinutes + cfg.dstOffsetMinutes) * 60;
  struct tm *tm_adj;
  char sysTimeStr[20] = "00-00-0000 00:00:00";
  tm_adj = gmtime(&adj);
  if (tm_adj) {
    snprintf(sysTimeStr, sizeof(sysTimeStr), "%02d-%02d-%04d %02d:%02d:%02d",
             tm_adj->tm_mday, tm_adj->tm_mon + 1, tm_adj->tm_year + 1900,
             tm_adj->tm_hour, tm_adj->tm_min, tm_adj->tm_sec);
  }
  
  Serial.println("Drawing values");
  Serial.println(millis());
  
  epdDisplay.setRotation(0);
  epdDisplay.setTextColor(GxEPD_BLACK, GxEPD_WHITE);
  epdDisplay.setFont(0);

  if(einkShowsStatus) {
    epdDisplay.setFullWindow();
    einkShowsStatus = false;
  } else {
    epdDisplay.setPartialWindow(0, 0, 120, 250);
  }
  epdDisplay.firstPage();
  do
  {
    epdDisplay.setTextSize(1);
    epdDisplay.setCursor(81, 0 + 4);
    epdDisplay.printf("Temp");
    epdDisplay.setCursor(81, 0 + 14);
    epdDisplay.printf("'C");
    epdDisplay.setCursor(13, 27 + 4);
    epdDisplay.printf("Vocht");
    epdDisplay.setCursor(37, 27 + 14);
    epdDisplay.printf("%%");
    epdDisplay.setCursor(81, 54 + 4);
    epdDisplay.printf("Druk");
    epdDisplay.setCursor(81, 54 + 14);
    epdDisplay.printf("hPa");
    epdDisplay.setCursor(25, 81 + 4);
    epdDisplay.printf("CO2");
    epdDisplay.setCursor(25, 81 + 14);
    epdDisplay.printf("ppm");
    epdDisplay.setCursor(81, 108 + 4);
    epdDisplay.printf("Geluid");
    epdDisplay.setCursor(81, 108 + 14);
    epdDisplay.printf("dB(A)");
    epdDisplay.setCursor(13, 135 + 4);
    epdDisplay.printf("PM2.5");
    epdDisplay.setCursor(25, 135 + 14);
    epdDisplay.printf("ppm");
    epdDisplay.setCursor(81, 162 + 4);
    epdDisplay.printf("UV");
    epdDisplay.setCursor(81, 162 + 14);
    epdDisplay.printf("uW/cm2");
    epdDisplay.setCursor(13, 189 + 4);
    epdDisplay.printf("Licht");
    epdDisplay.setCursor(31, 189 + 14);
    epdDisplay.printf("lx");

    epdDisplay.setTextSize(3);
    epdDisplay.setCursor(1, 0);
    epdDisplay.printf("%4.1f", temp);
    epdDisplay.setCursor(49, 27);
    epdDisplay.printf("%4.1f", humi);
    epdDisplay.setCursor(1, 54);
    epdDisplay.printf("%4.0f", pres);
    epdDisplay.setCursor(49, 81);
    epdDisplay.printf("%4d", co2);
    epdDisplay.setCursor(1, 108);
    epdDisplay.printf("%4.1f", db_avg);
    epdDisplay.setCursor(49, 135);
    epdDisplay.printf("%4.1f", pm2_5);
    epdDisplay.setCursor(1, 162);
    epdDisplay.printf("%4.0f", uva);
    epdDisplay.setCursor(49, 189);
    epdDisplay.printf("%4.0f", lumi);

    // draw current time
    epdDisplay.setTextSize(1);
    epdDisplay.setCursor(3, 216);
    epdDisplay.printf("%s", sysTimeStr);
    epdDisplay.drawFastHLine(0, 226, 120, GxEPD_BLACK);

    drawEinkFooter();
  }
  while (epdDisplay.nextPage());

  epdDisplay.hibernate();
  displayBusPark();
  Serial.println(millis());
  Serial.flush();
  delay(50);
}

// Recursively copy a directory from LittleFS to SD.
bool copyDirRecursive(fs::FS &fsSrc, const char *srcPath, fs::FS &fsDst, const char *dstPath) {
  // Open the source directory
  File srcDir = fsSrc.open(srcPath);
  if (!srcDir || !srcDir.isDirectory()) {
    Serial.printf("  Failed to open source dir: %s\n", srcPath);
    return false;
  }

  // Ensure destination directory exists (create recursively)
  if (!fsDst.exists(dstPath)) {
    if (!fsDst.mkdir(dstPath)) {
      Serial.printf("  Failed to create destination dir: %s\n", dstPath);
      srcDir.close();
      return false;
    }
  }

  // Iterate through everything inside srcDir
  File entry = srcDir.openNextFile();
  while (entry) {
    const char *entryName = entry.name(); // e.g. "/dir1/foo.txt"

    // Build relative path by advancing past the srcPath prefix
    const char *relPath = entryName + strlen(srcPath);
    if (relPath[0] == '/') relPath++;

    char srcFullPath[256];
    char dstFullPath[256];
    snprintf(srcFullPath, sizeof(srcFullPath), "/%s", entryName);    // e.g. "/dir1/file.txt"
    snprintf(dstFullPath, sizeof(dstFullPath), "%s/%s", dstPath, relPath); // e.g. "/backup/dir1/file.txt"

    if (entry.isDirectory()) {
      // Recursively copy sub-directory
      Serial.printf("  Creating dir: %s\n", dstFullPath);
      copyDirRecursive(fsSrc, srcFullPath, fsDst, dstFullPath);
    } else {
      // It's a file: copy its contents
      Serial.printf("  Copying file: %s → %s\n", srcFullPath, dstFullPath);

      // Open source file for reading
      File fSrc = fsSrc.open(srcFullPath, FILE_READ);
      if (!fSrc) {
        Serial.printf("    Failed to open source file: %s\n", srcFullPath);
        entry.close();
        continue;
      }

      // If destination file already exists, remove it first
      if (fsDst.exists(dstFullPath)) {
        fsDst.remove(dstFullPath);
      }

      // Open destination file for writing (will create it)
      File fDst = fsDst.open(dstFullPath, FILE_WRITE);
      if (!fDst) {
        Serial.printf("    Failed to open destination file: %s\n", dstFullPath);
        fSrc.close();
        entry.close();
        continue;
      }

      // Copy data in 4KB chunks
      const size_t BUF_SIZE = 4096;
      uint8_t buf[BUF_SIZE];
      while (true) {
        size_t bytesRead = fSrc.read(buf, BUF_SIZE);
        if (bytesRead == 0) break;
        fDst.write(buf, bytesRead);
      }

      fDst.close();
      fSrc.close();
    }

    entry = srcDir.openNextFile();
  }

  srcDir.close();
  return true;
}

// ============================================================
// Power and theft handling
//
// The slide switch is a decoy: off only hides the device (no colour display,
// LED or e-ink updates, button ignored) while it keeps measuring and sending,
// and sets the `tampered` flag. Really off is the menu's "Power off" (hold),
// +poweroff or a downlink; on again is holding the button for 3 s.
// ============================================================

uint32_t trackIntervalS() {
  return (uint32_t)pwr.trackMinutes * 60;
}

// cfg.operation.timeout, but never so short that even a warm start cannot make it
// (the menu offers 0 s, which would otherwise disable GNSS altogether)
uint32_t gnssTimeoutS() {
  return max((uint32_t)cfg.operation.timeout, (uint32_t)30);
}

// Notice slide switch changes, both while awake and on a wake caused by one
void checkSwitch() {
  // while really off the switch means nothing; pick up its position at power-on
  if(pwr.off) {
    switchWasOn = powerState;
    return;
  }
  if(powerState == switchWasOn) {
    return;
  }
  switchWasOn = powerState;

  if(!powerState) {
    Serial.println("[Theft] Slide switch turned off - hiding, flagging as tampered");
    if(!pwr.tampered) {
      pwr.tampered = true;
      pwrSave();
    }
    trackEventPending = true;
  } else {
    Serial.println("[Theft] Slide switch turned on");
    quietSince = tNow;
  }
}

// USB proves the owner for `tampered`, a web login for both flags; `tampered`
// also clears by itself after a day with the switch on and no motion. STOLEN
// is deliberately not cleared by USB: anyone can plug a found box into a laptop.
void checkFlagClearing() {
  if(isMotion) {
    quietSince = tNow;
  }

  bool changed = false;
  if(webLoginPending) {
    webLoginPending = false;
    if(pwr.tampered || pwr.stolen) {
      Serial.println("[Theft] Flags cleared by web login");
      pwr.tampered = false;
      pwr.stolen = false;
      changed = true;
    }
  }
  if(pwr.tampered && !pwr.stolen) {
    if(usbState) {
      Serial.println("[Theft] Tamper flag cleared by USB");
      pwr.tampered = false;
      changed = true;
    } else if(powerState && tNow >= quietSince && tNow - quietSince >= TAMPER_CLEAR_S) {
      Serial.println("[Theft] Tamper flag cleared after a quiet day");
      pwr.tampered = false;
      changed = true;
    }
  }
  if(changed) {
    pwrSave();
  }
}

// Hidden while stolen, while only awake for a ping or for USB when really off,
// and while the switch is off - unless USB is connected, so a box on the bench
// stays usable
void updateStealth(bool redraw) {
  bool hide = pwr.stolen || offPing || (pwr.off && !usbState) || (!powerState && !usbState);
  if(hide == displaySuppressed) {
    return;
  }
  displaySuppressed = hide;
  if(!redraw) {
    return;
  }

  if(hide) {
    if(deviceState == MENU) {
      deviceState = prevDeviceState;
      setDisplayStyle(displayStyles[styleNum], false);
    }
    displayAllOff();
  } else {
    VextOn();
    setDisplayStyle(displayStyles[styleNum], true);
  }
}

// GNSS shares Vext with the colour display, so powering it down also blanks that
void gnssPowerUp() {
  VextOn();
  gps = TinyGPSPlus();
  numConsecutiveFix = 0;
  gpsFixLevel = GPS_NO_FIX;

  // open GPS comms and configure for L1+L5, disabling GSA and GSV
  Serial1.setTimeout(50);
  Serial1.begin(115200, SERIAL_8N1, 33, 34);
  Serial1.println("$CFGSYS,h35155*68");
  Serial1.println("$CFGMSG,0,2,0*05");
  Serial1.println("$CFGMSG,0,3,0*04");

  gnssRunning = true;
  gnssStartTime = tNow;
}

void gnssPowerDown() {
  if(gnssRunning) {
    Serial1.end();
    gnssRunning = false;
  }
  doGNSS = false;
  displayAllOff();
  VextOff();
}

// After a timeout, skip the next 1, 3, 7, then 15 GNSS attempts; a fix or a
// fresh boot starts over. Call only where GNSS would otherwise be started.
bool gnssAllowed() {
  if(gnssSkipCycles == 0) {
    return true;
  }
  gnssSkipCycles--;
  Serial.printf("[GNSS] Skipped after earlier timeouts (%d more to skip)\n", gnssSkipCycles);
  return false;
}

// Setting the clock from GNSS makes system time jump (from seconds-since-boot to
// epoch on a first fix), so shift every stored timestamp along with it
void syncClockFromGPS() {
  int64_t before = time(NULL);
  setSystemTimeFromGPS();
  int64_t delta = (int64_t)time(NULL) - before;
  if(delta == 0) {
    return;
  }
  auto shift   = [delta](uint32_t &t) { t = (uint32_t)((int64_t)t + delta); };
  auto shiftNZ = [delta](uint32_t &t) { if(t) t = (uint32_t)((int64_t)t + delta); };
  shift(quietSince);
  shift(gnssStartTime);
  shift(nextUplink);
  shift(prevUplink);
  shiftNZ(lastTrackUplink);
  shiftNZ(nextOffPing);
  tNow = time(NULL);
}

void gnssGotFix() {
  gnssFailStreak = 0;
  gnssSkipCycles = 0;
  positionStale = false;
  syncClockFromGPS();
}

void gnssGiveUp() {
  Serial.printf("[GNSS] No fix within %d s - continuing without position\n", gnssTimeoutS());
  if(gnssFailStreak < 4) {
    gnssFailStreak++;
  }
  gnssSkipCycles = (1 << gnssFailStreak) - 1;
  positionStale = true;
  gnssPowerDown();
}

// Whether a tracking uplink should follow the current cycle. Stolen devices
// track on their own schedule instead, see sendTrackUplink().
bool trackDue() {
  if(pwr.stolen || !node.isActivated() || battMillivolts < TRACK_LOW_MV) {
    return false;
  }
  bool never = (lastTrackUplink == 0);
  uint32_t since = (tNow >= lastTrackUplink) ? tNow - lastTrackUplink : UINT32_MAX;
  if(trackEventPending) {
    return never || since >= TRACK_EVENT_MIN_S;
  }
  if(!pwr.tampered && !gnssFallbackWanted) {
    return false;
  }
  // MEDIUM of slack, so that a 15 min interval keeps up with a 15 min cycle
  return never || since + MEDIUM >= trackIntervalS();
}

// The state to start a cycle in once the LoRaWAN session is up
DeviceStates cycleStartState() {
  if(offPing) {
    afterTrack = SLEEP;
    return TRACK_SCAN;
  }
  if(pwr.stolen) {
    if(battMillivolts < TRACK_LOW_MV) {
      return SLEEP;
    }
    // moving: pull the next tracking uplink forward to the short interval
    if(isMotion && lastTrackUplink && lastTrackUplink + trackIntervalS() < nextUplink) {
      nextUplink = lastTrackUplink + trackIntervalS();
    }
    if(lastTrackUplink == 0 || trackEventPending || tNow + MEDIUM >= nextUplink) {
      afterTrack = SLEEP;
      return TRACK_SCAN;
    }
    return SLEEP;
  }
  return doGNSS ? START_GNSS : START_PM;
}

// Port 128: flags, battery, n access points (7 bytes each), optional GNSS block
void sendTrackUplink() {
  bool withPos = positionValid();
  uint8_t n = min(trackApCount, (uint8_t)(withPos ? TRACK_MAX_APS - 1 : TRACK_MAX_APS));

  uint8_t flags = 0;
  if(powerState)                    flags |= TRACK_FLAG_SWITCH_ON;
  if(pwr.tampered)                  flags |= TRACK_FLAG_TAMPERED;
  if(pwr.stolen)                    flags |= TRACK_FLAG_STOLEN;
  if(pwr.off)                       flags |= TRACK_FLAG_OFF;
  if(usbState)                      flags |= TRACK_FLAG_USB;
  if(isMotion || wasMotion)         flags |= TRACK_FLAG_MOVED;
  if(withPos)                       flags |= TRACK_FLAG_POSITION;
  if(trackEventPending)             flags |= TRACK_FLAG_EVENT;

  frameUp[0] = flags;
  frameUp[1] = batteryByte();
  frameUp[2] = n;
  memcpy(&frameUp[3], trackAps, n * TRACK_AP_SIZE);
  frameUpSize = 3 + n * TRACK_AP_SIZE;
  if(withPos) {
    frameUpSize += appendGnssBlock(&frameUp[frameUpSize]);
  }
  fPort = TRACK_PORT;

  radio.standby();
  // outside the normal cycle, pick the datarate the way SENDRECEIVE does
  if(pwr.stolen || pwr.off) {
    if(isMotion) {
      node.setADR(false);
      node.setDatarate(2);
    } else {
      node.setADR(true);
    }
  }
  int16_t window = node.sendReceive(frameUp, frameUpSize, fPort, frameDown, &frameDownSize,
                                    false, &eventUp, &eventDown);
  if(window < 0) {
    PRINTF("[LoRaWAN] Error while sending tracking uplink: code %d\r\n", window);
  }
  if(window > 0) {
    PRINTF("[LoRaWAN] Downlink in RX%d: fPort %d, %d bytes", window, eventDown.fPort, (int)frameDownSize);
    wasDownlink = true;
    parseDownlink();
  } else {
    wasDownlink = false;
  }
  rssi = radio.getRSSI();
  snr = radio.getSNR();
  radio.sleep();

  writeUplinkToLog();

  tNow = time(NULL);                // sendReceive() is blocking
  lastTrackUplink = tNow ? tNow : 1;
  trackEventPending = false;
  gnssFallbackWanted = false;
  trackApCount = 0;

  if(offPing) {
    nextOffPing = tNow + OFF_PING_INTERVAL;
    offPing = false;
  }

  if(pwr.stolen) {
    // every interval while moving, every 4 intervals while still
    motionSinceTrack = isMotion;
    isMotion = false;
    attachInterrupt(ACC_INT, onMotion, RISING);   // re-attach motion detection
    if(gnssRunning) {
      gnssPowerDown();
    }
    scheduleUplink(trackIntervalS() * (motionSinceTrack ? 1 : 4), tNow);
    Serial.printf("[Track] Next tracking uplink in %d s\n", nextUplink - tNow);
  }
}

// Called from setup() on a button wake while really off
bool waitPowerOnHold() {
  pinMode(KEY, INPUT_PULLUP);
  uint32_t start = millis();
  while(digitalRead(KEY) == LOW) {
    if(millis() - start >= POWER_ON_HOLD_MS) {
      return true;
    }
    delay(10);
  }
  return false;
}

void powerOffNow() {
  Serial.println("[Power] Powering off");
  bool showScreen = !displaySuppressed;

  pwr.off = true;
  pwrSave();
  nextOffPing = tNow + OFF_PING_INTERVAL;

  if(wifiMode != WIFI_MODE_NULL) {
    wifiDisable();
  }
  pinMode(V5_CTRL, OUTPUT);
  digitalWrite(V5_CTRL, LOW);         // particulate matter sensor and its fan
  sen5xNeedsReset = true;
  if(gnssRunning) {
    Serial1.end();
    gnssRunning = false;
  }
  radio.sleep();

  displayAllOff();
  if(showScreen) {
    pinMode(EPD_BUSY, INPUT);
    display_status("UIT", "Houd de knop 3 s", "ingedrukt om aan", "te zetten");
  }
  VextOff();
  displaySuppressed = true;

  sleepOff();
}

// Menu "Operation > Power off": hold the button for 5 s to confirm. Blocks
// until confirmed, released early, or 10 s without a press.
void menuPowerOff(int val) {
  (void)val;
  if(pwr.stolen || displaySuppressed) {
    return;
  }

  st7735.fillScreen(ST7735_BLACK);
  st7735.setTextSize(1);
  st7735.setTextColor(ST7735_WHITE, ST7735_BLACK);
  st7735.setCursor(10, 30);
  st7735.print("Power off?");
  st7735.setCursor(4, 50);
  st7735.print("Hold button");
  st7735.setCursor(4, 60);
  st7735.print("for 5 s.");
  st7735.setCursor(4, 80);
  st7735.print("Do nothing");
  st7735.setCursor(4, 90);
  st7735.print("to cancel.");

  uint32_t start = millis();
  while(!buttonDown() && millis() - start < 10000) {
    delay(10);
  }
  if(buttonDown()) {
    uint32_t pressed = millis();
    int shown = -1;
    while(buttonDown()) {
      uint32_t held = millis() - pressed;
      if(held >= POWER_OFF_HOLD_MS) {
        powerOffNow();                // does not return
      }
      int left = (POWER_OFF_HOLD_MS - held + 999) / 1000;
      if(left != shown) {
        st7735.setTextSize(3);
        st7735.setCursor(31, 115);
        st7735.print(left);
        shown = left;
      }
      delay(10);
    }
  }

  // cancelled: forget the presses read here
  buttonFlush();
  buttonActive = false;
  buttonSwitched = false;
  startPress = endPress = millis();
}

// `released`: called for a release, otherwise for a button held past displayTimout
void handleActionButton(bool released) {
  // a hidden device ignores the button
  if(displaySuppressed) {
    buttonSwitched = false;
    return;
  }

  // held: cycle to the next display style, and again after each displayTimout
  if(!released) {
    styleNum += 1;
    styleNum %= NUM_STYLES;
    setDisplayStyle(displayStyles[styleNum], true);
    startPress = millis();
    buttonSwitched = true;
    return;
  }

  // the release of a press that switched display styles
  if(buttonSwitched) {
    buttonSwitched = false;
    return;
  }

  // a short press opens the menu, or moves to its next option
  if(deviceState != MENU) {
    prevDeviceState = deviceState;
    deviceState = MENU;
    selectMenu(MENU_MAIN);
    setDisplayStyle(menu, true);
  } else {
    menu->next();
  }
}

void setup() {
  // release the pins held through deep sleep, see prepareDeepSleep()
  gpio_hold_dis((gpio_num_t)V_EXT);
  gpio_hold_dis((gpio_num_t)V5_CTRL);
  gpio_deep_sleep_hold_dis();
  for(uint8_t pin : displayPins) {
    gpio_hold_dis((gpio_num_t)pin);
  }

  pinMode(BAT_ADC, INPUT);
  pinMode(BAT_CTRL, INPUT_PULLUP);
  pinMode(POWER, INPUT);
  pinMode(LED_B, OUTPUT);
  pinMode(TFT_BL, OUTPUT);
  pinMode(EPD_CS, OUTPUT);
  pinMode(DIP1, INPUT_PULLUP);
  pinMode(DIP2, INPUT_PULLUP);
  pinMode(DIP3, INPUT_PULLUP);

  powerState = (digitalRead(POWER) == HIGH);
  usbState = usb_serial_jtag_is_connected();
  battMillivolts = analogReadMilliVolts(BAT_ADC) * 4.9f;

  tNow = time(NULL);
  wakeup_reason = esp_sleep_get_wakeup_cause();

  // first, restore the power and theft state; RTC memory only survives deep sleep
  pwrLoad();
  if(wakeup_reason < ESP_SLEEP_WAKEUP_EXT0) {
    switchWasOn = powerState;
    quietSince = tNow;
  }

  // really off: a button wake must be held to power on, a timer wake is the
  // daily ping, and USB keeps the device awake as it always has
  if(pwr.off) {
    if(wakeup_reason == ESP_SLEEP_WAKEUP_EXT0 && waitPowerOnHold()) {
      Serial.println("[Power] Powered on by button");
      pwr.off = false;
      pwrSave();
      for(int i = 0; i < 3; i++) {
        digitalWrite(LED_B, HIGH);
        delay(100);
        digitalWrite(LED_B, LOW);
        delay(100);
      }
      // carry on exactly as after a fresh boot
      poweredOnByButton = true;
      wakeup_reason = ESP_SLEEP_WAKEUP_UNDEFINED;
      switchWasOn = powerState;
      quietSince = tNow;
    } else if(wakeup_reason == ESP_SLEEP_WAKEUP_TIMER && battMillivolts >= TRACK_LOW_MV) {
      offPing = true;
    } else if(!usbState) {
      turnOff();
    }
  }

  // from here on, the button is read in the background (a press that woke the
  // device is ignored until it is released)
  buttonBegin();

  // next, check if battery has enough juice
  if(battMillivolts < 2750) {
    goLowPower();
  }

  // the slide switch only hides the device now
  checkSwitch();
  updateStealth(false);

  // third, handle wakeup reason & behaviour

  // if not woken from sleep, please transmit asap
  if(wakeup_reason < ESP_SLEEP_WAKEUP_EXT0) {
    scheduleUplink(0, tNow);

  // woken by motion interrupt: please transmit asap (stolen: see cycleStartState())
  } else
  if(wakeup_reason == ESP_SLEEP_WAKEUP_EXT0) {
    isMotion = true;
    if(!pwr.stolen) {
      scheduleUplink(0, tNow);
    }

  // woken by the rocker or the action button
  } else
  if(wakeup_reason == ESP_SLEEP_WAKEUP_EXT1) {
    // get the reason for wakeup
    int pin = ext1WakePinStatus();

    // the rocker only hides the device: it wakes for the tamper uplink (see
    // checkSwitch()), not for a measurement out of schedule or the display
    if(pin == POWER) {
      rockerWake = true;
      if(nextUplink < tNow) {
        scheduleUplink(MEDIUM, tNow);
      }

    // if woken by pressing the action button, don't do anything extra for now
    } else
    if(pin == KEY) {
      
    }
  }

  if(usbState) {
    setupSerial();
  }

  loadConfig();

  Serial.printf("Starting filesystem...\n");
  if (!LittleFS.begin())  { Serial.printf("Failed to initialize filesystem\n"); while(1) { delay(10); }; }

  // initialize SPI for radio and SD card
  spiSX.begin(SXSD_SCK, SXSD_MISO, SXSD_MOSI, SX_CS);              // SCK/CLK, MISO, MOSI, NSS/CS
  if(!offPing && SD.begin(SD_CS, spiSX)) {
    Serial.println("SD card mounted.");
    // check if SD card is really present & writable
    uint64_t cardSize = SD.cardSize() / (1024ULL * 1024ULL);
    Serial.printf("SD Card Size: %llu MB\n", cardSize);

    // copy everything from root "/" to SD root "/MJLO-xxx"
    const char LFSSource[] = "/";
    char SDestination[256];
    snprintf(SDestination, sizeof(SDestination), "/%s", cfg.wl2g4.name);

    Serial.printf("Starting recursive copy from '%s' to SD '%s'\n",
                  LFSSource, SDestination);

    if (copyDirRecursive(LittleFS, LFSSource, SD, SDestination)) {
      Serial.println("All files copied successfully.");
    } else {
      Serial.println("Errors occurred during copy.");
    }

    SD.end();

    Serial.println("Copy complete.");

    for(int i = 0; i < 10 && !displaySuppressed; i++) {
      digitalWrite(LED_B, HIGH);
      delay(50);
      digitalWrite(LED_B, LOW);
      delay(100);
    }
  } else {
    Serial.println("No SD card.");
  }

  ConfigLoRa_t cfgRadio;
  radio.begin(cfgRadio);                          // initialize SX1262 with default settings
  radioReady = true;

  VextOn();

  spiST.begin(TFTEPD_SCK, TFTEPD_MISO, TFTEPD_MOSI, TFT_CS);            // SCK/CLK, MISO, MOSI, NSS/CS

  // GxEPD2 presets DC and RST before calling pinMode() on them, which the ESP32 core rejects
  // for pins that are not claimed as GPIO yet; claim them here so they idle high as intended
  pinMode(TFTEPD_DC, OUTPUT);
  digitalWrite(TFTEPD_DC, HIGH);
  pinMode(TFTEPD_RST, OUTPUT);
  digitalWrite(TFTEPD_RST, HIGH);
  pinMode(EPD_BUSY, INPUT);

  epdDisplay.epd2.selectSPI(spiST, SPISettings(4000000, MSBFIRST, SPI_MODE0));
  epdDisplay.init(115200, true, 2, false);
  // (hidden at power-on, "UIT" stays: it then looks off while it runs)
  if(poweredOnByButton && !displaySuppressed) {
    display_status("AAN", "Eerste meting", "volgt", "");
  } else if(wakeup_reason < ESP_SLEEP_WAKEUP_EXT0 && !displaySuppressed) {
    display_battery();
  }

  Wire.begin(SDA0, SCL0);

  // housekeeping stuff on fresh boot
  if(wakeup_reason < ESP_SLEEP_WAKEUP_EXT0) {
    // configure accelerometer to listen for small bumps
    accelSetup();
    accelAnyMotion();

    // act as if there was motion to do full GNSS cycle etc.
    isMotion = true;
  }

  if(isMotion) {
    // read the DIP configuration - this requires Vext enabled
    VextOn();
    delay(100);

    // update DIP read
    readDip();
  }

  // stolen devices and daily pings use GNSS only as a fallback, see TRACK_SCAN
  bool wantGnss = dipGnss && isMotion && !pwr.stolen && !offPing;
  if(wantGnss && gnssAllowed()) {
    doGNSS = true;
  } else {
    doGNSS = false;
    if(isMotion) {
      positionStale = true;     // moved, so the last fix no longer applies
    }
    memcpy(&gps, gpsBuf, sizeof(TinyGPSPlus));
    VextOff();
  }

  pinMode(ACC_INT, INPUT);
  attachInterrupt(ACC_INT, onMotion, RISING);       // accelerometer

  // start the state machine
  node.setSleepFunction(lwSleep);
  node.scanGuardA = 20;     // 10 ms margin each side of the receive windows, see lwSleep()
  if(!lwBegin()) {
    Serial.println("No credentials - going into input mode:");
    deviceState = IDLE;

  } else if(lwRestore() != RADIOLIB_ERR_NONE) {
    Serial.println("No stored session - joining:");
    deviceState = JOIN;

  } else {
    Serial.println("Restored session - activating:");
    lwActivate();

    // start measuring (or tracking); after a rocker wake, SLEEP sends the
    // tamper uplink and starts a cycle only when one is due
    deviceState = rockerWake ? SLEEP : cycleStartState();
  }

  Serial.printf("DeviceState: %d\n", (uint8_t)deviceState);

  // show the colour display when joining, for GNSS, or when woken by the button
  if(!displaySuppressed && (deviceState <= START_GNSS || (wakeup_reason == ESP_SLEEP_WAKEUP_EXT1 && !rockerWake))) {
    VextOn();
    setDisplayStyle(displayStyles[styleNum], true);
  }

  // Bring WiFi and the dashboard up unattended when someone asked for it -
  // serial provisioning does, on the grounds that credentials typed over the
  // cable are meant to be used. Only on USB power: on battery the radio would
  // both drain the cell and, because the SLEEP state stays awake while
  // wifiMode is set, stop the unit sleeping at all.
  if(cfg.wl2g4.autoStart && usbState) {
    Serial.println("[WiFi] autowifi is set - bringing the dashboard up");
    wifiEnable();
  }

  // Last, because commands are only served from loop(): @EVT READY means "the
  // console is answering", and a client that hears it before setup() finishes
  // would spend its first command on a port that cannot reply for another
  // twenty seconds. A client arriving at a device that is already running
  // never sees the event and probes with PING instead.
  if(usbState) {
    sercmdBegin();
  }

  Serial.println("[Setup complete]");
}

void handleSerialNmea() {
  int sec = gps.time.second();

  if(Serial1.available() && !displaySuppressed) {
    analogWrite(LED_B, 128);
  }
  while (Serial1.available()) {
    char c = Serial1.read();
    if(printGNSS) {
      Serial.print(c);
    }
    sendNmeaByte(c);      // feeds the Sandbox page's NMEA stream (no-op if nobody listens)
    gps.encode(c);
  }
  analogWrite(LED_B, 0);

  double hdop = gps.hdop.hdop();
  if ((gps.location.age() < 2000) && (hdop <= 2.5) && (hdop > 0)) {
    if(gps.time.second() != sec) {
      numConsecutiveFix = numConsecutiveFix >= 5 ? 5 : numConsecutiveFix + 1;
    }
  } else {
    numConsecutiveFix = 0;
  }
  gpsFixLevel =  numConsecutiveFix >= 5 ? GPS_GOOD_FIX : 
                (hdop > 0 && hdop < 99) ? GPS_BAD_FIX : 
                                          GPS_NO_FIX;

}

void loop() {
  delay(10);
  tNow = time(NULL);

  // a downlink asked for it during the previous uplink
  if(powerOffRequested) {
    powerOffRequested = false;
    powerOffNow();
  }

  // action button: the events carry their own time, so a press made while
  // loop() was busy still counts with its real length
  ButtonEvent event;
  while(buttonEvent(event)) {
    if(event.down) {
      startPress = event.ms;
      buttonActive = true;
    } else if(buttonActive) {
      endPress = event.ms;
      buttonActive = false;
      // held long enough to switch styles, but released before loop() saw it
      if(!buttonSwitched && deviceState != MENU && endPress - startPress > displayTimout) {
        handleActionButton(false);
      }
      handleActionButton(true);
    }
  }
  if(buttonActive && deviceState != MENU && millis() - startPress > displayTimout) {
    handleActionButton(false);
  }

  battMillivolts = analogReadMilliVolts(BAT_ADC) * 4.9f;
  powerState = digitalRead(POWER) == HIGH;
  usbState = usb_serial_jtag_is_connected();

  // really off, and USB (which kept it awake) was unplugged or the ping is done
  if(pwr.off && !usbState && !offPing) {
    turnOff();
  }

  // the slide switch no longer turns the device off; it only hides it
  checkSwitch();
  checkFlagClearing();
  updateStealth(true);

  // // if low battery, turn off
  // if(battMillivolts < 2000 && deviceState < SENDRECEIVE) {
  //   goLowPower();
  // }

  switch(deviceState) {
    case(IDLE): {
      // don't do anything, just stay awake
      break;
    }
    case(JOIN): {
      // wait for next scheduled join-request
      if (tNow > nextUplink) {

        // test credentials, go idle if incomplete
        Serial.println("JOIN | begin");
        if(!lwBegin()) {
          deviceState = IDLE;
          return;
        }
        
        Serial.println("JOIN | restore");
        lwRestore(false);
#if RADIOLIB_LORAWAN_NODE_R          
        if(cfg.relay.enabled) {
          node.setRelayActivation(cfg.relay.mode, cfg.relay.backOff, cfg.relay.smartLevel);
        } else {
          node.setRelayActivation(0);
        }
#endif
        prevUplink = tNow;
        
        // try joining at configured datarate
        Serial.println("JOIN | activate");
        lwActivate(cfg.uplink.dr);
        displayStyle->displayFull();

        // if that failed, try once more at SF12
        if(!node.isActivated()) {
          delay(1000);
          lwActivate(0);
          displayStyle->displayFull();
        }

        tNow = time(NULL);  // update tNow as lwActivate() is blocking

        // calculate when next uplink should be scheduled
        uplinkOffset = max(dipInterval, MEDIUM);
        scheduleUplink(uplinkOffset, prevUplink);

        if(node.isActivated()) {
          deviceState = cycleStartState();
        } else {
          deviceState = SLEEP;
        }
      }
      break;
    }
    case(START_GNSS): {
      gnssPowerUp();
      displayStyle->displayFull();

      deviceState = WAIT_SATELLITE;
      break;
    }
    case(WAIT_SATELLITE): {
      if(tNow > lastDisplayUpdate) {
        displayStyle->displayLast();
        displayStyle->displayGNSS();
        lastDisplayUpdate = tNow;
      }
      if(gps.satellites.value()) {
        Serial.printf("[%d-%02d-%02d %02d:%02d:%02d] ", gps.date.year(), gps.date.month(), gps.date.day(),
                        gps.time.hour(), gps.time.minute(), gps.time.second());
        Serial.printf("% 8.5f, % 7.5f | HDOP % 4.1f | % 2d sats\n", gps.location.lat(), gps.location.lng(),
                        gps.hdop.hdop(), gps.satellites.value());

        deviceState = START_PM;

      // not a single satellite within the timeout: most likely indoors, so stop
      // waiting (and powering the receiver) and measure without a position
      } else if(tNow - gnssStartTime >= gnssTimeoutS()) {
        gnssGiveUp();
        deviceState = START_PM;
      }

      break;
    }
    case(START_PM): {
      // start and reset only once
      if(sen5xNeedsReset) {
        pinMode(V5_CTRL, OUTPUT);
        digitalWrite(V5_CTRL, HIGH);
        delay(75);   // theoretical startup time is 50ms
        sen5x.begin(Wire);
        (void)sen5x.deviceReset();
        (void)sen5x.startMeasurement();
        sen5xNeedsReset = false;
      }

      deviceState = START_MIC;
      break; 
    }
    case(START_MIC): {
      mic_stop = false;
      mic_stopped = false;

      xTaskCreatePinnedToCore(
        mic_get_db,   /* Task function. */
        "Task1",       /* name of task. */
        8192,       /* Stack size of task */
        NULL,        /* parameter of the task */
        1,         /* priority of the task */
        NULL,      /* Task handle to keep track of created task */
        0);        /* pin task to core 0 */

      tStart = time(NULL);

      deviceState = MEAS_TPH;
      break;
    }
    // first read TPH, as the pressure will be used for CO2 calculation
    case(MEAS_TPH): {
      bme.begin(118, &Wire);
      bme.setSampling(Adafruit_BME280::MODE_FORCED);
      bme.takeForcedMeasurement();
      delay(200);
      bme.takeForcedMeasurement();
      temp = bme.readTemperature();
      humi = bme.readHumidity();
      pres = bme.readPressure() / 100.0f;
      bme.setSampling(Adafruit_BME280::MODE_SLEEP);
      Serial.printf("Temp: %.2f, humi: %.2f, pres: %.2f\n", temp, humi, pres);
      
      deviceState = START_CO2;
      break;
    }
    case(START_CO2): {
      scd4x.begin(Wire, 0x62);
      // scd4x.wakeUp();
      scd4x.setAmbientPressure(pres * 100.0f);
      // scd4x.stopPeriodicMeasurement();
      
      // manually call the measureSingleShot() registers as the library does a blocking call
      uint8_t buffer_ptr[9] = { 0 };
      SensirionI2CTxFrame txFrame =
          SensirionI2CTxFrame::createWithUInt16Command(0x219d, buffer_ptr, 2);
      (void)SensirionI2CCommunication::sendFrame(0x62, txFrame, Wire);

      deviceState = MEAS_LUM;
      break;
    }
    case(MEAS_LUM): {
      tsl.begin(&Wire, 41);
      tsl.enable();
      uint32_t full = tsl.getFullLuminosity();
      lumi = tsl.calculateLux(full & 0xFFFF, full >> 16);
      tsl.disable();
      Serial.printf("Lumi: %d\n", (int)lumi);
      
      deviceState = MEAS_UV;
      break;
    }
    case(MEAS_UV): {
      uv.begin(&Wire);
      uv.enable(true);
      uv.setMode(LTR390_MODE_UVS);
      uv.setGain(LTR390_GAIN_3);
      uv.setResolution(LTR390_RESOLUTION_18BIT);  // 100ms
      delay(5 + 200);
      uva = uv.readUVS();
      uv.enable(false);
      Serial.printf("UV: %d uW/cm2\n", (int)uva);
      
      deviceState = MEAS_CO2;
      break;
    }
    case(MEAS_CO2): {
      bool co2_ready = false;
      scd4x.getDataReadyStatus(co2_ready);

      // note: spec says this can take up to 5000ms, but I've never seen more than 4500ms 
      if(co2_ready) {
        scd4x.readMeasurement(co2, scd_temp, scd_hum);
        // scd4x.powerDown();
        Serial.printf("CO2: %d\n", co2);
        Serial.printf("Temp: %.2f, humi: %.2f\n", scd_temp, scd_hum);
        
        deviceState = MEAS_MIC;
      }

      break;
    }
    case(MEAS_MIC): {
      // wait for a total of 30 seconds of measurement
      if(tNow - tStart > MEDIUM) {
        mic_stop = true;
        Serial.println("Stopping microphone");
        while (!mic_stopped)
          delay(10);
        db_min = zMeasurement.min;
        db_avg = zMeasurement.avg;
        db_max = zMeasurement.max;
        Serial.printf("dB: [%.1f | %.1f | %.1f]\n", db_min, db_avg, db_max);

        deviceState = MEAS_PM;
      }
      
      break;
    }
    case(MEAS_PM): {
      // wait for a total of 30 seconds of measurement
      if(tNow - tStart > MEDIUM) {
        (void)sen5x.readMeasuredValues(pm1_0, pm2_5, pm4_0, pm10_, hum5x, temp5x, vocIndex, noxIndex);
        Serial.printf("PM2.5: %.2f, PM10: %.2f\n", pm2_5, pm10_);
        Serial.printf("Temp: %.2f, humi: %.2f\n", temp5x, hum5x);

        // if there was motion, keep the sensor on for improved accuracy
        // otherwise if there was no motion, power it down already to save energy
        if(dipInterval == SLOW && !isMotion) {
          digitalWrite(V5_CTRL, LOW);
          sen5xNeedsReset = true;
        }
        
        if(doGNSS) {
          deviceState = WAIT_GNSS;
        } else {
          deviceState = SENDRECEIVE;
        }
      }

      break;
    }
    case(WAIT_GNSS): {
      // if got a fix for five consecutive seconds, send uplink
      if(tNow > lastDisplayUpdate) {
        displayStyle->displayLast();
        displayStyle->displayGNSS();
        lastDisplayUpdate = tNow;
      }
      if (tNow > nextUplink && gpsFixLevel == GPS_GOOD_FIX) {
        Serial.printf("[%d-%02d-%02d %02d:%02d:%02d] ", gps.date.year(), gps.date.month(), gps.date.day(),
                        gps.time.hour(), gps.time.minute(), gps.time.second());
        Serial.printf("% 8.5f, % 7.5f | % 3.2f | % 2d\n", gps.location.lat(), gps.location.lng(),
                        gps.hdop.hdop(), gps.satellites.value());
        
        gnssGotFix();

        deviceState = SENDRECEIVE;

      // no fix within the timeout (counted from starting the receiver): send
      // the measurements without a position rather than waiting indefinitely
      } else if (tNow > nextUplink && tNow - gnssStartTime >= gnssTimeoutS()) {
        gnssGiveUp();
        deviceState = SENDRECEIVE;
      }

      break;
    }
    case(SENDRECEIVE): {
      radio.standby();

      // if device stopped moving, do a quick confirmed uplink series to settle datarate
      if(wasMotion && !isMotion) {
        for(uint8_t drNew = 5; drNew >= 0; drNew--) {
          node.setDatarate(drNew);
          const uint8_t data[1] = { drNew };
          // receive into frameDown so that parseDownlink() acts on this downlink,
          // not on the previous one (which could replay a port 128 command);
          // signed, so that an error code does not read as a receive window
          int16_t rxWindow = node.sendReceive(data, 1, 128, frameDown, &frameDownSize,
                                              true, &eventUp, &eventDown);
          if(rxWindow > 0) {
            parseDownlink();
            break;
          }
          if(drNew == 0) {
            break;
          }
          delay(1000);
        }
      }

      if(isMotion) {
        numStationaryUplinks = 0;
        node.setADR(false);
        node.setDatarate(2);
      } else {
        numStationaryUplinks++;
        node.setADR(true);
      }

      sendUplink();
      uint32_t airtime = node.getLastToA();

      radio.sleep();

      // moved without a GNSS position (receiver off by DIP, timed out or
      // skipped): ask for a Wi-Fi tracking uplink instead
      if(dipGnss && positionValid()) {
        gnssFallbackWanted = false;
      } else if(isMotion) {
        gnssFallbackWanted = true;
      }

      wasMotion = isMotion;
      isMotion = false;
      attachInterrupt(ACC_INT, onMotion, RISING);   // re-attach motion detection

      tNow = time(NULL);                      // update tNow as sendUplink() is blocking

      // calculate when next uplink should be scheduled
      uplinkOffset = dipInterval;

      // if there was motion before this uplink, schedule another one soon
      if(dipInterval == SLOW && wasMotion) {
        uplinkOffset = MEDIUM;
      }
      
      Serial.printf("Next uplink in %d seconds\n", uplinkOffset);
      scheduleUplink(uplinkOffset, prevUplink);
      deviceState = SHOW_MEAS;

      break;
    }
    case(SHOW_MEAS): {
      
      // deinitialize the display backlight as it is used as eink busy input pin
      displayStyle->deinit();

      pinMode(EPD_BUSY, INPUT);
      // a hidden device keeps the e-ink as it was
      if(!displaySuppressed) {
        display_eink();
      }

      // no motion (or stolen, which tracks instead of measuring): go to sleep
      DeviceStates next = SLEEP;

      // motion: read DIP and keep going
      if(wasMotion && !pwr.stolen) {

        // reading the DIP switches requires Vext, which is off without GNSS
        bool vextWasOn = vextIsOn;
        if(!vextWasOn) {
          VextOn();
          delay(100);
        }
        Serial.println("Reading DIP registers");
        readDip();

        if(dipGnss && (doGNSS || gnssAllowed())) {
          // if we didn't do GNSS yet, start the module
          if(!doGNSS) {
            next = START_GNSS;
            doGNSS = true;

          // if we were already doing GNSS, just go to wait for fix
          } else {
            displayStyle->displayFull();
            gnssStartTime = tNow;
            next = WAIT_SATELLITE;
          }

        // if not doing GNSS (off by DIP, or skipped after timeouts), go to PM measurement
        } else {
          positionStale = true;
          if(doGNSS) {
            gnssPowerDown();
          } else if(!vextWasOn) {
            VextOff();
          }
          next = START_PM;
        }
      }

      // a tracking uplink goes out between this cycle and the next
      if(trackDue()) {
        afterTrack = next;
        deviceState = TRACK_SCAN;
      } else {
        deviceState = next;
      }

      break;
    }
    case(SLEEP): {
      if(trackDue()) {
        afterTrack = SLEEP;
        deviceState = TRACK_SCAN;
        break;
      }

      // stolen but too flat to track: look again tomorrow
      if(pwr.stolen && battMillivolts < TRACK_LOW_MV && tNow + MEDIUM >= nextUplink) {
        scheduleUplink(OFF_PING_INTERVAL, tNow);
      }

      // the next cycle has to start within MEDIUM seconds anyway
      // (always the case for FAST/MEDIUM intervals), so sleeping is pointless;
      // a stolen device tracks instead of measuring
      if(node.isActivated() && (tNow + MEDIUM >= nextUplink || (pwr.stolen && trackEventPending))) {
        if(pwr.stolen) {
          afterTrack = SLEEP;
          deviceState = TRACK_SCAN;
        } else {
          deviceState = START_PM;
        }
        break;
      }

      // if something is happening, stay active
      if(wifiMode || usbState) {
        if(!node.isActivated()) {
          deviceState = JOIN;
        }
        break;
      }

      VextOff();
      turnOff();

      deviceState = JOIN;
      break;
    }
    case(TRACK_SCAN): {
      trackApCount = wifiScanTop(trackAps, TRACK_MAX_APS);

      // stolen and hardly any Wi-Fi around: try GNSS, whatever the DIP switch says
      if(pwr.stolen && trackApCount < 2 && gnssAllowed()) {
        gnssPowerUp();
        deviceState = TRACK_GNSS;
      } else {
        deviceState = TRACK_SEND;
      }
      break;
    }
    case(TRACK_GNSS): {
      if(gpsFixLevel == GPS_GOOD_FIX) {
        gnssGotFix();
        deviceState = TRACK_SEND;
      } else if(tNow - gnssStartTime >= gnssTimeoutS()) {
        gnssGiveUp();
        deviceState = TRACK_SEND;
      }
      break;
    }
    case(TRACK_SEND): {
      sendTrackUplink();
      deviceState = afterTrack;
      break;
    }
    case MENU:
    {
      // wait for timeout and key release before selecting an item
      if(!buttonActive && millis() - endPress > displayTimout) {
        bool close = menu->ifClose(); // whether menu must be closed after execution
        menu->select();

        if(close) {
          deviceState = prevDeviceState;
          setDisplayStyle(displayStyles[styleNum], true);
          displayStyle->displayFull();
        }
      }
      break;
    }
    default: {
      deviceState = IDLE;
      break;
    }
  }

  if(usbState)
    sercmdPoll();

  if(Serial1.available())
    handleSerialNmea();

  if(wifiMode != WIFI_MODE_NULL) {
    otaLoop();                    // reboots shortly after a successful OTA upload
    if(webAccelPending) {
      webAccelPending = false;
      sendAccelEvent();
    }
  }
  
}