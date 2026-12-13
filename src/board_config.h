#pragma once
// Board pinout and RF configuration for iohc-matter
// Target: Heltec Wireless Paper v1.1 / v1.1.1 / v1.2 (ESP32-S3FN8, 8 MB Flash, no PSRAM)

#define BOARD_NAME       "heltec_paper"

// SX1262 868 MHz radio (FSPI / default SPI bus)
#define PIN_SPI_SCK      9
#define PIN_SPI_MOSI     10
#define PIN_SPI_MISO     11
#define PIN_LORA_CS      8
#define PIN_LORA_BUSY    13
#define PIN_LORA_RST     12
#define PIN_LORA_DIO1    14
#define LORA_TCXO_VOLT   RadioLibTCXOVoltage_t::Voltage1V8

// 2.13" E-Paper Display (auto-detected: LCMEN2R13EFC1 or E0213A367, 250x122, separate HSPI bus)
#define PIN_EPD_MOSI     2
#define PIN_EPD_CLK      3
#define PIN_EPD_CS       4
#define PIN_EPD_DC       5
#define PIN_EPD_RST      6
#define PIN_EPD_BUSY     7

// Board power rail & user controls
// VEXT (GPIO45, active LOW) powers both the E-Ink panel and SX1262 rail on Wireless Paper.
#define PIN_VEXT         45
#define PIN_BTN_PRG      0
#define PIN_LED          18

static inline void boardPreRadioInit() {
  pinMode(PIN_EPD_CS, OUTPUT);   digitalWrite(PIN_EPD_CS, HIGH);
  pinMode(PIN_LORA_CS, OUTPUT);  digitalWrite(PIN_LORA_CS, HIGH);
  pinMode(PIN_LED, OUTPUT);      digitalWrite(PIN_LED, LOW);
  pinMode(PIN_BTN_PRG, INPUT_PULLUP);
  pinMode(PIN_VEXT, OUTPUT);     digitalWrite(PIN_VEXT, LOW);  // Active LOW = power ON
  delay(80);
}
