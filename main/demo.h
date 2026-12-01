// main/demo.h —— 每个演示页实现的统一接口。
// 新增演示页 = 实现 enter/exit/key，慢服务按需实现 start/stop，再注册到 DEMOS[]。
#pragma once

#include "bsp_button.h"
#include <stdbool.h>

typedef struct {
    const char *name;
    void (*enter)(void);                          // 持 LVGL 锁创建并载入页面
    void (*exit)(void);                           // lifecycle stop 成功后,持 LVGL 锁删除页面
    void (*key)(bsp_btn_t btn, bsp_btn_ev_t ev);  // lifecycle task 调用;函数自行缩短 LVGL 锁范围
    esp_err_t (*start)(void);                     // 可选:页面创建后,不持 LVGL 锁启动慢服务
    esp_err_t (*stop)(void);                      // 可选:删页面前,不持 LVGL 锁停止 producer
} demo_entry_t;

// 各演示页(定义在各自的 .c 里)
void demo_display_enter(void); void demo_display_exit(void);
void demo_display_key(bsp_btn_t btn, bsp_btn_ev_t ev);

void demo_pixel_enter(void);  void demo_pixel_exit(void);
void demo_pixel_key(bsp_btn_t btn, bsp_btn_ev_t ev);

void demo_stream_enter(void); void demo_stream_exit(void);
void demo_stream_key(bsp_btn_t btn, bsp_btn_ev_t ev);
void demo_playback_reset(void);              // 本地轮播:回到片头(推流恢复后下次起播用)
bool demo_playback_tick(void);               // 推流空闲时喂;到点解/画一帧,返回是否真画了
bool demo_playback_wake(int btn);             // 任意键:唤醒待机动态并重置 120s 计时;真=本键仅唤醒
bool demo_playback_key_swallow(int btn, int ev); // 只吞唤醒那一次按键的后续事件(350ms 内)
int  demo_playback_pending(void);              // >=0 表示正在切态(淡入淡出),此时勿丢键
// 台词卡分页(假流式,爵爷 2026-11-24):翻到末页停住,下一轮复位
int  demo_playback_card_adv(void);
bool demo_playback_card_more(void);
void demo_playback_card_reset(void);
void demo_playback_card_next_page(void);
int  demo_playback_mode(void);               // 0=屏保 1=待机
void demo_playback_touch(void);              // 重置 120s 计时
void demo_playback_hold(bool on);            // 暂停 120s 计时(对话/文字页中)
void demo_playback_page(bool on);            // 全屏文字页在身:停播/退页重贴续播
void demo_playback_wake_remote(void);        // 非按键亮屏(定时播报用):屏保→待机切态+重置计时
void demo_playback_msg_trim(bool free_it);   // 上云期让渡气泡画布(13.2KB)
void demo_playback_restore(void);           // 退页即时整屏重贴底图+小鲸
bool prov_active(void);                     // 配网页在身
bool prov_news_on(void);                    // 定时新闻播报勾选(默认关)
void prov_news_set(bool on);                // 主界面第六图标:写同一 NVS key,即时生效
void ds_news_activity(void);                // 按键活动打点(定时播报据此跳过)
bool ds_news_idle(void);                    // 距上次按键 >60s(对话/录音忙闲由调用方另查)
void prov_start(void);                      // 齿轮:开 AP+配网页+屏显二维码
void prov_exit(void);                       // 退配网页
int  prov_get(const char *key, char *buf, size_t cap);   // 读 NVS("ssid"/"pass"/"dkey")
void demo_playback_bubble_refresh(void);      // 2026-11-23:字幕出字后强贴气泡(不靠一次性 dirty)
int  demo_stream_icon_sel(void);             // 焦点:0音量− 1音量+ 2台词卡/Mic 3展开 4齿轮 5新闻播报
bool demo_stream_news_on(void);              // 新闻播报当前态(图标三态/签名用,stream_task 每拍刷新)
bool demo_stream_icon_pressed(void);         // OK 按下态
int  demo_stream_ui_state(void);             // 卡六态:0待机 1录音 2识别 3用户 4思考 5回答
int  demo_stream_ui_tone(void);              // 文字色档:0象牙白 1暖金 2红(错) 3冰青 4琥珀 5珊瑚
int  demo_stream_ui_secs(void);              // 当前状态已持续秒数(卡上「识别中 3s」用)
bool demo_stream_ui_text(char *buf, size_t cap);  // 卡上文字(居中态给固定串,正文态给最新一句)
const char *demo_stream_ui_text_ref(void);        // 同上只读指针版:正文态直取 s_msg 静态 1024,状态态内部小静态
int  demo_stream_rec_secs(void);             // 录音秒数(居中态拼 02s)
int  demo_stream_ui_sig(void);               // 绘制签名:选中/按下/六态/秒数 任一变化即重贴
int  demo_stream_volume(void);               // 当前音量百分比
void demo_stream_msg_clear(void);            // 屏保触发:清台词卡文字(全屏页与历史不动)
uint8_t demo_stream_mouth_frame(void);      // 嘴型 0=闭 1=微开 2=开 3=大张(TTS lip-sync)

void demo_button_enter(void);  void demo_button_exit(void);
void demo_button_key(bsp_btn_t btn, bsp_btn_ev_t ev);

void demo_audio_enter(void);   void demo_audio_exit(void);
void demo_audio_key(bsp_btn_t btn, bsp_btn_ev_t ev);
esp_err_t demo_audio_start(void); esp_err_t demo_audio_stop(void);

void demo_battery_enter(void); void demo_battery_exit(void);
void demo_battery_key(bsp_btn_t btn, bsp_btn_ev_t ev);

void demo_wifi_enter(void);    void demo_wifi_exit(void);
void demo_wifi_key(bsp_btn_t btn, bsp_btn_ev_t ev);
esp_err_t demo_wifi_start(void); esp_err_t demo_wifi_stop(void);

void demo_ble_enter(void);     void demo_ble_exit(void);
void demo_ble_key(bsp_btn_t btn, bsp_btn_ev_t ev);
esp_err_t demo_ble_start(void); esp_err_t demo_ble_stop(void);

void demo_low_power_enter(void); void demo_low_power_exit(void);
void demo_low_power_key(bsp_btn_t btn, bsp_btn_ev_t ev);
esp_err_t demo_low_power_start(void); esp_err_t demo_low_power_stop(void);
