# DeepChat — ai passport 自制固件

基于 [FoloToy ai-passport](https://github.com/FoloToy/ai-passport) 固件深度改造的私有化版本：傲娇大肥鱼 AI 伙伴，跑在 ESP32-C3 上。

<p align="center"><img src="assets/images/demo.gif" alt="大肥鱼"></p>

## 与上游的差异

本仓库在 FoloToy 原版基础上做了大量重写，已与上游显著分叉：

### 双对话链路
- **Qwen realtime**（阿里云百炼实时语音）：按住说话、松手应答的全双工语音链路；拆 TX/RX 双任务解决 TLS 写拥塞连环死；断链自愈（会话死亡自动重开、无网拒建连）
- **DeepSeek 链**：ASR 识别 → DeepSeek chat（声明 `deepseek_web_search` 服务端网搜工具）→ TTS 合成播报；会话历史存于 flash 分区，自适应总量闸门

### UI 全面重写（pb 直写像素管线）
- 傲娇大肥鱼立绘 + 台词卡，底部图标轮转（音量±/麦克风/翻页/齿轮/新闻），顶栏电池（lucide 图标 + 电量填充）
- 全屏文字页浏览长回复（UP/DOWN 滚动）
- 像素级逐扫描行渲染，不建画布省堆

### 内存与稳定性（ESP32-C3 寡内存生存实录）
- 静态大缓冲按需化、dyn 单盒 1024 长回复显示（守卫 maxblk/free 门槛，失败回退静态）
- 堆完整性巡检、TLS 水位账（待机 ~83KB，会话期 ~26KB）
- 多起重疾根修：double-free、栈爆、freelist 腐蚀、背光闪烁/卡死重启

### 自定义角色人设
- 配网页可改 system 人设（存 NVS，上限 1KB），留空即用内置默认「大肥鱼」：
  鲸系少女、自称「本鱼」、称用户「主人」，元气爱白米饭、轻微傲娇
- 恒定 system 段兼顾 KV 缓存命中率

### 定时新闻播报（开发中，未定稿）
- DeepSeek 网搜链定时强行亮屏播报一句当日新闻（SNTP 日期锚定、强制搜索语义防幻觉）
- 用户操作中跳过不补；板载图标一键开关（配网页 checkbox 同源 NVS）；播报收尾傲娇求搭话
- ⚠️ 交互与提示词仍在迭代，本小节描述以最新固件为准

### 配网页（provisioning）
- WiFi 配置 + dp/qw 链路选择 + 新闻播报开关
- OTA/推流入口收敛、下拉白底可读性修正

## 构建

ESP-IDF v5.5（PlatformIO 管理的 esp-idf 亦可）：

```bash
cd firmware
idf.py -B build-prod build
idf.py -B build-prod -p /dev/ttyACM0 -b 460800 flash
```

**发布净身**：构建前将 sdkconfig 的 `CONFIG_DEMO_WIFI_SSID/PASSWORD` 置空；发布前 `strings` 验明无凭据残留。

## 版本归档

发布固件归档于仓库外层 `版本归档/`（净身 bin + sha256 + README），GitHub Release 附净身 bin。当前 v1.1（2026-11-30）。

## 许可与出处

上游 [FoloToy/ai-passport](https://github.com/FoloToy/ai-passport)，LICENSE 随上游。改造由 Asthmatic123 与 AI 编程助手协作完成。定时新闻播报功能开发中，未随 v1.1 发布。

## 致谢与参考

- **角色形象**：鲸鱼娘女仆设计，作者 bilibili [@ZipZipPipe](https://www.bilibili.com/video/BV1tE9XBbErS/)（CC BY-NC-SA 4.0）；原创角色溟月，作者上善无形
- **[livliv-dev/player](https://github.com/livliv-dev/player)**：2.5D 角色播放器，立绘动画管线参考
- **[78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)**：小智固件，音频链路与设备交互参考
- **[lengmodkx/dsh-mimo-tts](https://github.com/lengmodkx/dsh-mimo-tts)**：MiMo TTS/ASR 插件，语音方案参考
