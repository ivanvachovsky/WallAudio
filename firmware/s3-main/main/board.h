/*
 * Streamer-Amp Rev C.4 — ESP32-S3 (U10) pin map.
 * Taken from the board netlist (zamp/model.py, back board U10); module pin -> GPIO per the
 * ESP32-S3-WROOM-1 datasheet. Do not edit by hand without re-checking the board files.
 */
#pragma once
#include "driver/gpio.h"

/* Audio out (PCM5102A) and Bluetooth audio in: I2S1, S3 is clock master for both. */
#define PIN_I2S_BCK        GPIO_NUM_5
#define PIN_I2S_WS         GPIO_NUM_6
#define PIN_I2S_DOUT       GPIO_NUM_7    /* to the DAC */
#define PIN_I2S_DIN_BT     GPIO_NUM_15   /* from the Bluetooth ESP32 (I2S slave on the same clocks) */

/* Microphones: 2 x IM69D130 on one PDM line (left/right), I2S0 (only I2S0 has PDM RX on the S3). */
#define PIN_PDM_CLK        GPIO_NUM_13
#define PIN_PDM_DATA       GPIO_NUM_14
#define PIN_MIC_PWR        GPIO_NUM_3    /* high = mics powered; also SELECT of the right mic */

/* Amplifier (TPA3255) and DAC control. Hardware pull-downs keep both muted until we drive them. */
#define PIN_AMP_RESET      GPIO_NUM_16   /* low = amplifier in reset (silent) */
#define PIN_DAC_XSMT       GPIO_NUM_17   /* low = DAC soft-muted */
#define PIN_AMP_FAULT      GPIO_NUM_18   /* low = fault (open drain, 100k pull-up) */
#define PIN_AMP_OTW        GPIO_NUM_8    /* low = over-temperature warning */

/* Analog (ADC1) */
#define PIN_PVDD_SENSE     GPIO_NUM_1    /* ADC1_CH0: 240k/10k divider, 2.016 V at 50.4 V */
#define PIN_IMON           GPIO_NUM_2    /* ADC1_CH1: INA293 input current, 0.6 V per A */
#define PIN_NTC            GPIO_NUM_4    /* ADC1_CH3: 10k NTC (B 3380) to GND, 10k pull-up to 3.3 V */
#define PVDD_DIVIDER       25.0f
#define IMON_V_PER_A       0.6f

/* Keys (front board, pulled up, low = pressed) */
#define PIN_BTN_UP         GPIO_NUM_9    /* VOL+ */
#define PIN_BTN_DN         GPIO_NUM_10   /* VOL- */

/* I2C: VEML6030 (0x10) light, SHT40 (0x44) temperature/humidity */
#define PIN_I2C_SDA        GPIO_NUM_11
#define PIN_I2C_SCL        GPIO_NUM_12
#define I2C_ADDR_VEML6030  0x10
#define I2C_ADDR_SHT40     0x44

/* Radar HLK-LD2410B (UART 256000) */
#define PIN_RADAR_TX       GPIO_NUM_47   /* S3 TX -> radar RX */
#define PIN_RADAR_RX       GPIO_NUM_48   /* S3 RX <- radar TX */
#define PIN_RADAR_OUT      GPIO_NUM_38   /* radar presence output */

/* LEDs: 28 x WS2812B-2020 in one chain */
#define PIN_LED_DATA       GPIO_NUM_21
#define PIN_LED_STAT       GPIO_NUM_46   /* back-board debug LED */
#define LED_COUNT          28
#define LED_HALO_UP0       0             /* 0-1: VOL+ halo */
#define LED_LINE0          2             /* 2-21: light line, right (VOL+ side) to left */
#define LED_LINE_N         20
#define LED_HALO_DN0       22            /* 22-23: VOL- halo */
#define LED_ST_WIFI        24
#define LED_ST_BT          25
#define LED_ST_MIC         26
#define LED_ST_RADAR       27

/* Bluetooth ESP32 (U11): control + UART (its UART0) */
#define PIN_BT_EN          GPIO_NUM_39   /* low = held in reset */
#define PIN_BT_IO0         GPIO_NUM_40   /* low at reset = ROM bootloader */
#define PIN_BT_TXD_S3      GPIO_NUM_41   /* S3 TX -> BT RX (its GPIO3) */
#define PIN_BT_RXD_S3      GPIO_NUM_42   /* S3 RX <- BT TX (its GPIO1) */
#define BT_UART            UART_NUM_2
#define RADAR_UART         UART_NUM_1
