#ifndef _BUTTON_H
#define _BUTTON_H

#include <Arduino.h>

// The action button (KEY), read every 10 ms and debounced on its own timer, so
// that presses are seen and timed right however long loop() is busy. Each
// press and release is queued with the millis() at which it happened.
struct ButtonEvent {
  bool down;      // pressed (true) or released (false)
  uint32_t ms;    // when
};

void buttonBegin();                     // a button held already is ignored until released
bool buttonEvent(ButtonEvent &event);   // the next event, false if there is none
bool buttonDown();                      // the debounced level
void buttonFlush();                     // drop queued events, e.g. after reading the button directly

#endif
