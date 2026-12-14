# FoloToy AI Passport 固件

ESP32-C3 语音终端固件。240×320 屏，按住说话，语音识别 → 对话 → 语音播报。

## 功能

- 按住 OK 说话，松手发送；ASR / LLM / TTS 可分别选路
- 配网页：手机扫码进入，填 WiFi 与模型 Key，保存即生效
- 待机动画：眨眼、动耳，屏保轮播
- 定时新闻播报（默认关）
- 设定与人设存 NVS，重启不丢

## 硬件

ESP32-C3 · 240×320 LCD · 麦克风 · 喇叭 · 按键 · 电池计

## 构建

需要 ESP-IDF 5.x：

    idf.py set-target esp32c3
    idf.py build

烧录：

- 整包 `merged-binary.bin` 写 `0x0`（首次刷机）
- 只换固件 `FoloToy-AI-Passport.bin` 写 `0x10000`（保留 WiFi 与 Key）

## 配网与设定

开机按齿轮键进配网页，扫码打开。填 WiFi，选 ASR / LLM / TTS，填对应 Key。
Key 保存后不回显，输入框绿框表示已存。

## 致谢

- 角色形象：上善若水（B 站 @上善若水），动态形象制作于 LivLiv（livliv.ai）
- 语音合成：dsh-mimo-tts

## 形象版权

形象版权归原作者，未随仓库授权。

## 许可

见 LICENSE。
