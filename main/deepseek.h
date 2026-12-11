// main/deepseek.h —— DeepSeek 直连轮次语音(录音→ASR→chat→TTS)对外接口。
// 方案: Docs/DeepSeek直连语音-方案-2026-11-19.md(维护者过目后动手)。
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    DS_IDLE = 0,   // 空闲(key 未配=永远此态)
    DS_REC,       // 录音中:audio_task 每轮调 ds_feed_mic 落 flash
    DS_THINK,     // 停录上云:ASR+chat 请求中
    DS_PLAY,      // TTS 播放中:audio_task 每轮调 ds_play_drain 喂喇叭
} ds_state_t;

ds_state_t ds_state(void);
uint32_t ds_play_rate(void);            // 当前 DS TTS 目标播放率(MiMo 96%速率,DS 24k)
bool ds_ready(void);                 // key 已配置且 pcm 分区在
void ds_turn_start(void);            // OK 短按:开始录音(内部自带失败字幕)
void ds_turn_stop(void);             // OK 再按:停录→起 ds_task 上云
void ds_turn_abort(void);            // 退出页/挂断:请求中止,最多等 2s 收尾
bool ds_session_active(void);        // B 案会话中(答完自动续录)
void ds_hangup(void);                // 长按 OK:挂断会话清上下文
void ds_selftest(void);             // 上云链路自检:静音走一遍 ASR,只打日志
void ds_turn_text(const char *txt); // 隐藏对话轮(定时新闻用):免录音免 ASR,直接上云
const char *ds_news_prompt(void);   // 新闻播报 prompt(含 SNTP 当日日期,未同步回退无日期版)
const char *ds_news_prompt_rss(void); // v1.5 板载 RSS 材料版 prompt(材料已注入,免 web search)
bool ds_news_try_rss(void);         // v1.5 板载 RSS 抓取+筛选+去重;true=材料已备好走 RSS 轮
void ds_sntp_start(void);           // WiFi 通后起 SNTP 对时(新闻日期锚)
bool ds_news_idle(void);            // 距上次按键 >60s(定时播报静默门槛)
void ds_hist_init(void);             // 进对话页前绑定/扫描 flash 会话史(不依赖 DS key)
int  ds_hist_doc(char *buf, size_t cap);  // 全页浏览:flash 会话史拼成可读文本(已按14字折行),返回字节数,-1=无,-2=内存不足
bool ds_feed_mic(const int16_t *pcm, size_t bytes);   // 录音期 audio_task 调
size_t ds_play_drain(uint8_t *dst, size_t cap);       // 播放期 audio_task 调(非阻塞)
bool ds_play_drain_starved(void);                     // 本次 drain 是否把 ring 读空(用于 fade-out)
