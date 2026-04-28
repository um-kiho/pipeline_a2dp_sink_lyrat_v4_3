# A2DP Bluetooth sink - ESP32-LyraT V4.3 (ES8388)

Smartphone A2DP -> ESP32 Classic BT -> I2S -> ES8388 -> speaker/headphone

This example is configured for ESP32-LyraT V4.3 by default.
Bluetooth device name: ESP32-LyraT-BT

## 1) Prerequisites

- ESP-IDF v5.5.x installed
- ESP-ADF checked out (this project lives inside ESP-ADF examples)
- ESP32-LyraT V4.3 board connected by USB

On Windows PowerShell (example):

$env:IDF_PATH = "C:\Users\User\esp\v5.5.1\esp-idf"

## 2) Build

From this project directory:

idf.py set-target esp32
idf.py menuconfig
idf.py build

In menuconfig, confirm board setting:

- Audio HAL -> Audio board -> ESP32-LyraT V4.3

## 3) Flash and Monitor

Select serial port first (replace COM5 with your port):

idf.py -p COM5 flash
idf.py -p COM5 monitor

To exit monitor: Ctrl + ]

## 4) Pairing Test

After boot:

- Enable Bluetooth on phone
- Search and connect to ESP32-LyraT-BT
- Start audio playback on phone

## 5) Notes

- Default config file: sdkconfig.defaults.esp32
- Board pin definitions: components/audio_board/lyrat_v4_3/

If you use ESP32-A1S module, use the example below instead:

- examples/player/pipeline_a2dp_sink_esp32_a1s

## 6) Troubleshooting

1. Error: include could not find /CMakeLists.txt or /components path
Cause: ADF_PATH is empty in environment.
Action: This project CMakeLists already includes a fallback path resolver. Re-run full clean + build.

2. Error: ninja: loading build.ninja failed
Action:
- idf.py fullclean
- idf.py build

3. Repository warning: fatal: not a git repository
This warning can appear when building from a copied folder and is usually non-fatal.
