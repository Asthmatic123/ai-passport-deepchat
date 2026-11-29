// main/stream_video.h —— 320x240 满屏推流(条带 zlib/FoloTV 法)
// 协议: [0xA5 0x5A][w:u16le][h:u16le] 头照旧,新帧型 w=320,h=240 走条带 zlib;
//       保留 w=0,h=256 色表帧(兼旧)。
// 推流模式独占屏与 CPU:进入时 swap_xy 转横屏 320x240,暂停立绘/嘴型;
// 退出还原竖屏 240x320,立绘层重贴。TCP 服务 :8080 同旧。
#pragma once
#include <stdbool.h>
#include <stdint.h>

// 推流模式开关。enter 在推流页/或按键触发时调;exit 退回待机。
// 返回 false=内存不足进不了。须已连 WiFi(IP 到手),否则只起服务等连。
bool stream_video_enter(void);
void stream_video_exit(void);
bool stream_video_active(void);

// 帧率计数(串口/按键查询用)
int  stream_video_fps(void);
int  stream_video_frames(void);
int  stream_video_bad(void);

// 由 demo_stream 的 WiFi 状态机喂给推流:IP 到手 true,断链 false
void stream_video_wifi_up(bool up);

// PC 断开推流回调:上层据此重贴原模式(待机/对话/屏保)
void stream_video_set_release_cb(void (*cb)(void));
