// main/qwen_rt.h —— Qwen realtime 实时语音通路(维护者 2026-11-25 批,大肥鱼-维护者终案)对外接口。
// 交互:press-to-connect + PTT 手动分轮;250ms 松开容迟,300ms 最小成轮,空闲 180s 后关闭不自动重连。
// 与 DeepSeek 链路互斥:开 qwen 会话前须 ds 在 IDLE,且互斥期 ds 不开录(由 demo_stream 调度)。
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    QW_IDLE = 0,    // 无会话
    QW_CONNECTING,  // TLS+WS 握手/会话配置中
    QW_ACTIVE,      // 会话中:上行 mic(门控),下行随收随播
    QW_CLOSING,     // 拆除中
} qw_state_t;

bool     qw_ready(void);          // qkey 已配(千问云无空间ID)
qw_state_t qw_state(void);
void     qw_open(void);           // 开:起 qw_task 建连(非阻塞返回)
void     qw_close(void);          // 关/退出页:请求拆除
bool     qw_busy(void);           // 非 IDLE 即真(demo_stream 据此互斥 DS)
void     qw_hold(bool on);        // PTT:按住录音,250ms 松开容迟后提交/弃发
bool     qw_holding(void);        // 已开始供 mic 的录音中(UI 状态显示用)
bool     qw_waiting_for_mic(void);// 已按住但首个有效 mic 节拍未到
bool     qw_ptt_busy(void);       // 物理按住或松开容迟窗内(导航锁键用)
int      qw_ui_state(void);       // UI 粗态:0闲 1听(red) 2连/等(think) 3播(play)

// audio_task 钩子(每 20ms 节拍调一次,勿阻塞):
//   会话期 mic 帧经此进上行(门控在内);返回 true 表示本拍被 qwen 占用(DS 勿抢)。
//   喇叭侧经 qw_play_drain 取 16k PCM(已降采样),返回字节数,0=本拍无音。
bool   qw_audio_tick(const int16_t *mic24, size_t mic_bytes, uint32_t cur_sr);
bool   qw_play_muted(void);
size_t qw_play_drain(uint8_t *dst, size_t cap);
bool   qw_playing(void);          // 下行播报中(含尾护):audio_task 嘴型/UI 用
