#pragma once

// Good Display ESP32 Development Kit (ESP32-L / ESP32-L(C73) + DESPI-C73 adapter) pinout:
// CS -> GPIO 27, DC -> GPIO 14, RST -> GPIO 12, BUSY -> GPIO 13, SCK -> GPIO 18, MOSI -> GPIO 23
#ifndef EPD_CS_PIN
#define EPD_CS_PIN 27
#endif
#ifndef EPD_DC_PIN
#define EPD_DC_PIN 14
#endif
#ifndef EPD_RST_PIN
#define EPD_RST_PIN 12
#endif
#ifndef EPD_BUSY_PIN
#define EPD_BUSY_PIN 13
#endif
#ifndef EPD_SCK_PIN
#define EPD_SCK_PIN 18
#endif
#ifndef EPD_MOSI_PIN
#define EPD_MOSI_PIN 23
#endif
#ifndef SETUP_BUTTON_PIN
#define SETUP_BUTTON_PIN 33
#endif
#ifndef EPD_WIDTH
#define EPD_WIDTH 800
#endif
#ifndef EPD_HEIGHT
#define EPD_HEIGHT 480
#endif
#ifndef EPD_ROTATION
#define EPD_ROTATION 180
#endif
