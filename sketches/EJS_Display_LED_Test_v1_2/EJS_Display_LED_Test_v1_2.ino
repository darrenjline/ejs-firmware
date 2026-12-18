#include <Adafruit_NeoPixel.h>

Adafruit_NeoPixel blue(211, 2, NEO_GRB + NEO_KHZ800);  // D0
Adafruit_NeoPixel red(211, 3, NEO_GRB + NEO_KHZ800);   // D1

void setup() {
  blue.begin();
  red.begin();
  blue.setBrightness(50);
  red.setBrightness(50);
  blue.fill(blue.Color(255, 255, 255));
  red.fill(red.Color(255, 255, 255));
  blue.show();
  red.show();
}

void loop() {
}
