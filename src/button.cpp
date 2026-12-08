#include "button.h"
#include "pins.h"

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#define BUTTON_POLL_US  10000   // read every 10 ms
#define BUTTON_STABLE   3       // a new level must hold for 3 reads: 20-30 ms

static QueueHandle_t queue = NULL;
static esp_timer_handle_t timer = NULL;
static volatile bool down = false;      // debounced level
static volatile bool ignoreUp = false;  // the current press is not reported, nor its release
static uint8_t count = 0;               // reads in a row that differ from `down`
static uint32_t changeAt = 0;           // millis() of the first of those

static void buttonPoll(void *) {
  bool raw = digitalRead(KEY) == LOW;
  if(raw == down) {
    count = 0;
    return;
  }
  if(count++ == 0) {
    changeAt = millis();
  }
  if(count < BUTTON_STABLE) {
    return;
  }
  count = 0;
  down = raw;

  if(!down && ignoreUp) {
    ignoreUp = false;
    return;
  }
  ButtonEvent event = { down, changeAt };
  xQueueSend(queue, &event, 0);         // full: drop it rather than block the timer
}

void buttonBegin() {
  if(timer) {
    return;
  }
  pinMode(KEY, INPUT_PULLUP);
  down = digitalRead(KEY) == LOW;
  ignoreUp = down;
  queue = xQueueCreate(16, sizeof(ButtonEvent));

  esp_timer_create_args_t args = {};
  args.callback = buttonPoll;
  args.name = "button";
  esp_timer_create(&args, &timer);
  esp_timer_start_periodic(timer, BUTTON_POLL_US);
}

bool buttonEvent(ButtonEvent &event) {
  return queue && xQueueReceive(queue, &event, 0) == pdTRUE;
}

bool buttonDown() {
  return down;
}

void buttonFlush() {
  if(queue) {
    xQueueReset(queue);
  }
  ignoreUp = down;
}
