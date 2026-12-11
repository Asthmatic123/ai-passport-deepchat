# FoloToy AI Passport 固件

ESP32-C3 智能语音终端固件，基于 ESP-IDF，LVGL UI。

## 功能

- **赛博 HUD 界面**：240×320 整屏底图 + 52 帧眨眼动带，11 片屏保循环，开机先播显形片。
- **语音对话**：按住说话（PTT），多链路可选：
  - 小智（xiaozhi）云端：OTA/MQTT/UDP/Opus，手机扫码绑定。
  - DeepSeek、MiMo、硅基流动、magpie LAN 网关。
- **配网页**：WiFi 扫码配网，模型 Key 在线填写，即时生效。
- **定时新闻**：板载 RSS 抓取，结构化摘要播报。
- **记忆**：NVS 持久化用户设定与对话摘要。

## 硬件

FoloToy AI Passport：ESP32-C3 + 240×320 LCD + 麦克风 + 喇叭 + 按键 + 电池计。

## 构建与烧录

```bash
export PATH=~/.espressif/python_env/idf5.5_py3.12_env/bin:$PATH
idf.py -B build-prod build
idf.py -B build-prod -p /dev/ttyACM0 flash monitor
```

## 固件镜像

Release 提供 `merged-binary.bin`（从 0x0 起始，含 bootloader + partition + app）。

## 版本

见 `CHANGELOG.md`。当前 v1.9.0。

## 许可

MIT（见 `LICENSE`）。
