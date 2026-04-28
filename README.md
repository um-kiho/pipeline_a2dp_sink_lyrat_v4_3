# A2DP Bluetooth sink — ESP32-LyraT V4.3 (ES8388)

Smartphone **A2DP** → ESP32 **Classic BT** → **I2S** → **ES8388** → speaker/headphone.  
Board pins: `components/audio_board/lyrat_v4_3/`.

## Build

```bash
cd examples/player/pipeline_a2dp_sink_lyrat_v4_3
idf.py set-target esp32
idf.py menuconfig   # optional: Audio HAL → ESP32-LyraT V4.3
idf.py build flash monitor
```

Default `sdkconfig.defaults.esp32` selects **ESP32-LyraT V4.3**.

Bluetooth device name: **ESP32-LyraT-BT**.

**ESP32-A1S 모듈**을 쓰는 경우에는 `examples/player/pipeline_a2dp_sink_esp32_a1s` 예제와 **ESP32-A1S (ES8388) GPIO** `sdkconfig`를 사용하세요.
