// main/xz_voice.h —— 小智(xiaozhi)云语音通路(v1.9-new,维护者令)。
// 链路:OTA HTTPS(api.tenclass.net/xiaozhi/ota/)取 MQTT 凭据→mqtts://控制面(JSON)
//      →hello v3/udp→UDP Opus16k/60ms,AES-128-CTR 加密;下行同法解密解码。
// 交互:PTT 按住说话/松手发送(2026-12-09 维护者令,与 qwen_rt 分层 PTT 同款):
//      按下即开会话(连接期按住不放,连上即录);listen 手动模式 start/stop;
//      播报/思考期按下=打断(abort)并立刻起录;松开后 300ms 内再按=续录,
//      不足 300ms 的废轮发 abort 弃发。会话空闲 180s 自动收,下次按压重连。
//      首次用需 xiaozhi.me 绑定(屏显 6 位码)。
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "qwen_rt.h"   // 复用 qw_state_t/QW_* 状态枚举,UI 层少一套分支

bool       xz_ready(void);            // linkmode==3 即可用(云端自动配,无需本地 key)
qw_state_t xz_state(void);
bool       xz_busy(void);             // 非 IDLE(demo_stream 互斥/锁 16k 依据)
void       xz_open(void);             // 开:起 xz_task 建连(非阻塞)
void       xz_close(void);            // 关:发 goodbye 并拆除
void       xz_hold(bool on);          // PTT:按下开会话/起录/打断,松手提交/弃发(250ms 容迟)
bool       xz_holding(void);          // 真在录(聆听相位已起)
bool       xz_waiting_for_mic(void);  // 已按住但聆听未起(连接中/打断进行中)
bool       xz_ptt_busy(void);         // 物理按住或松开容迟窗内(导航锁键用)

// audio_task 钩子(每 20ms 节拍):会话期 mic 帧进上行队列;返回 true=本拍被 xz 占用。
bool       xz_audio_tick(const int16_t *mic24, size_t mic_bytes, uint32_t cur_sr);
bool       xz_play_muted(void);       // tts=0 时静音下行
size_t     xz_play_drain(uint8_t *dst, size_t cap);  // 出 16k PCM 喂喇叭行
bool       xz_playing(void);
bool       xz_want_mic(void);         // 仅 ACTIVE 且聆听期才读 mic,播报期不阻塞喇叭写

int        xz_ui_state(void);         // 同 qw_ui_state 口径:0闲 1听 2连/等 3播
