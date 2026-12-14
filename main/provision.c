// main/provision.c —— 齿轮入口配网(开发者 2026-11-23 令,仿 whaletalk:扫二维码→手机填 Wi-Fi/DeepSeek key)
// 屏显两码:①连 AP「AI Passport」 ②开 http://192.168.4.1 填表;保存写 NVS 后重启。
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "demo_radio.h"
#include "deepseek.h"     // ds_state():对话中不扫(约定:对话中 /scan 返 409)
#include "qwen_rt.h"      // qw_busy():实时语音 TLS/音频窗口同须避让
#include "xz_voice.h"     // xz_close/xz_busy:小智会话同收同避(2026-12-09 配网 OOM 案)
#include "esp_http_server.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_task_wdt.h"
#include "lvgl.h"
#include "bsp_display.h"
#include "demo.h"
#include "sf_chain.h"     // item84:MiMo 音色白名单
#include "mem.h"         // v1.7 对话记忆(mem_load/mem_replace)

static const char *TAG = "prov";
#define PROV_SSID   "AI Passport"
#define PROV_NS     "prov"

static bool s_on;
static httpd_handle_t s_srv;
static lv_obj_t *s_scr;
static lv_obj_t *s_prev_scr;
static lv_obj_t *s_qr;          // item93 LAN 页:lv_qrcode 动态码
static char s_lan_ip[16];       // STA IP 串,LAN 页 QR 内容与手输小字共用
// r43 三步配网:/wifi 只连 WiFi(不重启)→ STA 连接 → 得 IP 自动切 LAN 码屏
static bool s_is_lan;               // 本次配网页是否 LAN 模式(决定页面是否给「连接 WiFi」按钮)
static volatile bool s_wait_ip;     // 已保存 WiFi、等 STA 拿 IP
static int64_t s_wait_t0;
static char s_wait_ssid[33];
static lv_obj_t *s_wait_lab;        // AP 屏第三行文案(正在连接/连接失败)
static volatile bool s_dns_stop;    // captive portal DNS 任务停止旗
static TaskHandle_t s_dns_task;

// 配网期一次性池:body/v/JSON/AP 列表只在配网页活着时才占堆,常态归零还给 DS 的 TLS。
// 此前四者 9,128B 常驻 .bss;C3 无 PSRAM,静态与堆同一块 DRAM,自检 TLS 就缺这口。
// v1.4.1 瘦身(开发者批):P_BODY 4096→2048、P_VAL 1024→512、P_JSON 1800→1024,AP 缓存不动。
// 最坏用量核对:P_VAL 512 下单字段解码上限 511B;POST body 最坏 ~4,596B(人设全 '&' 编码 1,533B
// +新闻提示词 1,533B+其余字段)>2,048B 会截,form_get 按字段边界+UTF-8 不劈字,截断字段按「无该字段」处理,
// 与旧版 4,096B 池的截断语义一致(钳制,非溢出)。textarea 回填最坏 511×5(&amp;)+38B 标签≈2,593B>P_BODY,
// 转义循环 P_BODY-16 护栏截断安全。scan JSON 单条 ~51B+SSID≤32B,P_JSON 1024 约容 18 个 AP,超出者截舍。
#define P_BODY   8192   // v1.7:mem textarea 编码最坏 ~4.7KB+人设等 ~2.5KB,回 8192;截断语义不变(丢尾字段)
#define P_VAL    832    // item96:性格/口癖 250 字(≈750B)需 >512 的单字段解码上限
#define P_JSON   1024
#define MEM_CAP  2048   // v1.7:mem 解码/回显独立缓冲(原文 ≤1536B,HTML 转义截断护栏)
#define AP_CACHE_N 12   // r46:24→12,省 ~800B;预扫缓存条目减半,页面下拉够用
// item74 追加修:SoftAP 启动不能与开机自检/对话 TLS 堆峰并发。2026-12-02 实测并发时
// pool 后仅 free=11.3KB/maxblk=7.6KB,WiFi beacon alloc fail 后 hostap_attach Load access fault。
// 门槛按「pool 分配前」空闲账:正常开机后 free≈70KB/maxblk≥32KB,远低于此即先等。
#define PROV_START_MIN_FREE    16384U   // r40:固件增长后 idle 稳态 ~22KB,40KB/20KB 是旧 70KB 时代值,
#define PROV_START_MIN_MAXBLK   8192U   // 恒 abort→AP 永不广播。门槛只拦必败,各阶段自带兜底
#define PROV_START_WAIT_MS     20000
static char *s_pool, *s_body, *s_v, *s_out, *s_mem;
static wifi_ap_record_t *s_ap_rec;
static uint16_t s_ap_n;

bool prov_active(void) { return s_on; }


// ── NVS 读写(wifi_start / ds_ready 共用) ──
int prov_get(const char *key, char *buf, size_t cap) {
    nvs_handle_t h;
    if (nvs_open(PROV_NS, NVS_READONLY, &h) != ESP_OK) return -1;
    size_t len = cap;
    esp_err_t e = nvs_get_str(h, key, buf, &len);
    nvs_close(h);
    return (e == ESP_OK) ? (int)len : -1;
}

// item92:只取长度不落缓冲(nvs_get_str NULL 查询),判「已存」不受值长限制——
// 长 key(>95B)用 prov_get+小缓冲会 INVALID_LENGTH 误判未存。
static int prov_size(const char *key) {
    nvs_handle_t h;
    if (nvs_open(PROV_NS, NVS_READONLY, &h) != ESP_OK) return -1;
    size_t len = 0;
    esp_err_t e = nvs_get_str(h, key, NULL, &len);
    nvs_close(h);
    return (e == ESP_OK) ? (int)len : -1;
}

static void prov_del(const char *key) {
    nvs_handle_t h;
    if (nvs_open(PROV_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_key(h, key);
    nvs_commit(h);
    nvs_close(h);
}

static void prov_put(const char *key, const char *val) {
    nvs_handle_t h;
    if (nvs_open(PROV_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, key, val);
    nvs_commit(h);
    nvs_close(h);
}

// item98:给其它模块写 NVS 的小出口(知乎已播标题等),沿用同一 namespace。
void prov_set_str(const char *key, const char *val) { prov_put(key, val); }

// v1.8:magpie 模型名/音色回显转义(仅 & < >,值短,单缓冲复用不安全故分开)
static void esc3(char *d, size_t cap, const char *s) {
    size_t o = 0;
    for (; *s && o + 8 < cap; s++) {
        const char *r = (*s == '&') ? "&amp;" : (*s == '<') ? "&lt;" : (*s == '>') ? "&gt;" : NULL;
        if (r) { size_t rl = strlen(r); memcpy(d + o, r, rl); o += rl; } else d[o++] = *s;
    }
    d[o] = 0;
}

// v1.8 magpie 迁移(设计决定):一次性把 ASR=mg / LLM=lan(magpie) / TTS=2 并写入网关三键。
// magic 键防重跑;此后用户在配网页改回其它源不会被覆盖。须在 NVS 就绪后调用。
void prov_migrate_v18(void) {
    char m[8];
    if (prov_get("v18mgw", m, sizeof(m)) > 0) return;
    prov_put("aprov", "mg");
    prov_put("lprov", "lan");
    prov_put("tts", "2");
    prov_put("mgw_url", "http://192.168.x.x:3425");
    // mgw_key 不落源码:已有 NVS 值保留,新设备由用户在配网页填一次
    prov_put("v18mgw", "1");
    ESP_LOGI(TAG, "v1.8 magpie migration applied: asr=mg llm=lan tts=2");
}

// item123 凭据防线(2026-12-06 auth 风暴锁死案):读 NVS WiFi 凭据,乱码/非法 WPA2 长度
// 一律按「未配网」返回 false——坏凭据曾把 ssid/pass 写成 ChinaNet-hf52/ywyru(5 位),
// STA 永不联网只能走 AP 兜底,而 AP 页恰逢堆尽打不开。空密码放行(开放网络语义不变)。
bool prov_wifi_cred(char *ssid, size_t scap, char *pass, size_t pcap) {
    char s[64] = "", p[64] = "";
    if (prov_get("ssid", s, sizeof(s)) <= 0 || !s[0]) return false;
    for (const char *c = s; *c; c++)
        if ((unsigned char)*c < 0x20 || (unsigned char)*c >= 0x7F) return false;
    if (prov_get("pass", p, sizeof(p)) > 0) {
        size_t l = strlen(p);
        for (const char *c = p; *c; c++)
            if ((unsigned char)*c < 0x20 || (unsigned char)*c >= 0x7F) return false;
        if (l && l < 8) return false;    // WPA2 最短 8 位
    }
    if (ssid) strlcpy(ssid, s, scap);
    if (pass) strlcpy(pass, p, pcap);
    return true;
}

// 写侧同防线:非空密码必须 >=8 位且全可见字符,否则拒存(调用方回 400 提示)
static bool pass_writable(const char *p) {
    size_t l = strlen(p);
    if (!l) return true;                 // 空=保持原值语义,不在此拦
    if (l < 8) return false;
    for (const char *c = p; *c; c++)
        if ((unsigned char)*c < 0x20 || (unsigned char)*c >= 0x7F) return false;
    return true;
}

// 链路选择(2026-11-26:配网页选 DS/Qwen,重启后运行时互斥只 init 选中者):
// 1=仅 ds(默认) 2=仅 qwen 0=auto(qwen 有 key 优先)。键缺/未知按 ds——2026-11-27 定:默认 DS。
int prov_linkmode(void) {
    // v1.9-new:小智语音 linkmode=xz→3(main/xz_voice.c);千问仍停用,余恒 1(DS/分步)。
    char v[8] = "";
    if (prov_get("linkmode", v, sizeof(v)) > 0 && !strcmp(v, "xz")) return 3;
    return 1;
}

// 定时新闻播报(2026-12-02 设计决定):勾选才启用,默认关;走 DeepSeek 链每 10 分钟一句。
bool prov_news_on(void) {
    char v[8];
    return prov_get("news", v, sizeof(v)) > 0 && v[0] == '1';
}

// 主界面第六图标(2026-12-02):与配网页 checkbox 同写 NVS "news",即时生效不需重启。
void prov_news_set(bool on) { prov_put("news", on ? "1" : "0"); }

// ── v1.4 新配置(2026-12-02 设定页改版):全部 NVS,空/缺=默认 ──
// tts      "1"/"0" 语音回复开关(默认开):"0"=DS 跳过 TTS 只显示文本;Qwen modalities 改 text。
bool prov_tts_on(void) {
    char v[8];
    if (prov_get("tts", v, sizeof(v)) <= 0) return true;   // 键缺=开
    return v[0] != '0';
}
void prov_tts_set(bool on) { prov_put("tts", on ? "1" : "0"); }

// news_int 新闻间隔(分钟):NVS "news_int",空/非法=120,钳制 10-1440。
int prov_news_int_min(void) {
    char v[16];
    if (prov_get("news_int", v, sizeof(v)) <= 0 || !v[0]) return 120;
    int n = atoi(v);
    if (n < 10) return 10;
    if (n > 1440) return 1440;
    return n;
}

// news_prompt 新闻播报自定义提示词:空=默认(返回 NULL,调用方用 ds_news_prompt 默认文案)。
// 结果拷入调用方 buf(cap 内截断)。
void prov_news_prompt(char *buf, size_t cap) {
    if (!cap) return;
    buf[0] = 0;
    prov_get("news_prompt", buf, cap);
}

// persona_on 人设启用:"0"=用内置默认 SYS_DEFAULT,忽略 NVS persona。默认开。
bool prov_persona_on(void) {
    char v[8];
    if (prov_get("persona_on", v, sizeof(v)) <= 0) return true;
    return v[0] != '0';
}

// ── MiMo 音色下拉(item84):NVS mvoice,空=默认冰糖。
// 两份音色均为官方预置中文女声,直接传 "voice":"冰糖"/"茉莉"。
static const char MIMO_VOICE_SPEC[] = "|默认(冰糖);茉莉|茉莉";
static char s_mopt[128], s_nprompt[640];   // s_nprompt:news_prompt 回填缓冲
static char s_mlm[128], s_mam[128], s_mtm[128], s_mtv[128];   // v1.8:magpie 四模型回显
static char s_mgw_url[96];                     // magpie 地址回显(非密,直接 value= 回显)

// spec="value|label;..." → <option> 串;cur 为空选 value 空项,不在表内的现值兜底成首项防静默改音。
// v1.4.1:featured/optgroup 机制删除(Qwen 只留 6 项,无需分组;DS 本就平铺)。
static int voice_opts(char *out, size_t cap, const char *spec, const char *cur) {
    size_t o = 0;
#define VLEFT() (o < cap ? cap - o : 0)
    if (cur[0]) {
        bool in = false;
        for (const char *p = spec; *p && !in; ) {
            const char *e = strchr(p, ';'); if (!e) e = p + strlen(p);
            const char *b = strchr(p, '|');
            if (b && (size_t)(b - p) == strlen(cur) && !strncmp(p, cur, b - p)) in = true;
            p = (*e == ';') ? e + 1 : e;
        }
        if (!in && VLEFT() > 8)
            o += snprintf(out + o, VLEFT(), "<option value=\"%s\" selected>%s(当前)</option>", cur, cur);
    }
    for (const char *p = spec; *p && VLEFT() > 16; ) {
        const char *e = strchr(p, ';'); if (!e) e = p + strlen(p);
        const char *b = strchr(p, '|');
        if (!b || b > e) break;
        size_t vl = (size_t)(b - p);
        bool sel = cur[0] ? (vl == strlen(cur) && !strncmp(p, cur, vl)) : (vl == 0);
        int w = snprintf(out + o, VLEFT(), "<option value=\"%.*s\"%s>", (int)vl, p, sel ? " selected" : "");
        if (w < 0 || (size_t)w >= VLEFT()) break;
        o += (size_t)w;
        for (const char *q = b + 1; q < e && VLEFT() > 12; q++) out[o++] = *q;
        w = snprintf(out + o, VLEFT(), "</option>");
        if (w < 0 || (size_t)w >= VLEFT()) break;
        o += (size_t)w;
        p = (*e == ';') ? e + 1 : e;
    }
    return (int)o;
#undef VLEFT
}

// API key 只收可打印 ASCII:网页可百分号编码出换行,绝不能让它进 HTTP header。
static bool api_key_safe(const char *v) {
    if (!v[0]) return false;
    for (const unsigned char *p = (const unsigned char *)v; *p; p++)
        if (*p < 0x21 || *p > 0x7e) return false;
    return true;
}

// ── 表单解析(application/x-www-form-urlencoded) ──
// 边解边限长:旧法先按「编码后字节数」截再解码,400 汉字(3,600B 编码)会被截在 1,023B 编码处,
// 解码得 341B,末字劈成半个 UTF-8 字符,人设静默丢一半。现在按解码后长度卡,并退到汉字边界。
static int form_get(const char *body, const char *key, char *out, size_t cap) {
    size_t kl = strlen(key);
    const char *p = body;
    if (cap == 0) return -1;
    while (p && *p) {
        const char *eq = strchr(p, '=');
        if (!eq) break;
        if ((size_t)(eq - p) == kl && strncmp(p, key, kl) == 0) {
            const char *s = eq + 1;
            size_t o = 0;
            while (*s && *s != '&') {
                char c;
                if (*s == '+') { c = ' '; s++; }
                else if (*s == '%' && s[1] && s[2]) {
                    char hex[3] = { s[1], s[2], 0 };
                    c = (char)strtol(hex, NULL, 16); s += 3;
                } else c = *s++;
                if (o + 1 >= cap) break;
                out[o++] = c;
            }
            out[o] = 0;
            {   // 只截掉残缺的末字:回退到该字首字节,按首字节算应有长度,不足才丢
                size_t i = o;
                while (i > 0 && ((unsigned char)out[i - 1] & 0xC0) == 0x80) i--;
                if (i > 0) {
                    unsigned char lead = (unsigned char)out[i - 1];
                    size_t need = ((lead & 0xE0) == 0xC0) ? 2 : ((lead & 0xF0) == 0xE0) ? 3
                                : ((lead & 0xF8) == 0xF0) ? 4 : 1;
                    if (o - (i - 1) < need) { out[i - 1] = 0; o = i - 1; }
                }
            }
            return (int)o;
        }
        p = strchr(eq + 1, '&');
        if (p) p++;
    }
    return -1;
}

static const char PAGE[] =
"<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
"<style>"
"input,textarea,select{box-sizing:border-box;padding:10px 12px;font-size:16px;line-height:1.5;"
"border-radius:8px;border:1px solid #3a3a44;background:#20202a;color:#eee;margin:4px 0}"
"textarea{min-height:300px;resize:vertical}"
"input:focus,textarea:focus,select:focus{outline:2px solid #FACC15;outline-offset:1px;border-color:#FACC15}"
"label{display:block;margin:14px 0 4px;color:#c9c9d4}"
".chk-row{display:flex;align-items:center;gap:8px;margin:10px 0}"
".chk-row input{width:auto;flex:none}"
".chk-row label{display:block;flex:1;margin:0;color:#c9c9d4;font-size:15px;line-height:1.5}"   // v1.4.2 对齐根修:flex+center 让勾选框对标签块垂直居中,label 占满余宽
".chk-row .chk-hint{color:#888;font-size:13px}"
".psub{display:block;margin:18px 0 2px;padding:7px 10px;background:#20262e;border-left:3px solid #FACC15;"
"color:#F0E6C8;font-weight:700;font-size:15px;border-radius:0 6px 6px 0}"   // item121:人设四段分区标题条(mock 定稿)
".psub small{display:block;font-weight:400;color:#888;font-size:12px;margin-top:2px}"
".kr{margin:10px 0}.req{font-size:13px;color:#888}.reqneed{color:#ff6b6b}"
"a{color:#FACC15}"
"input.ok{border-color:#3ddc84;box-shadow:0 0 0 1px #3ddc84}"
"input.bad{border-color:#ff6b6b;box-shadow:0 0 0 1px #ff6b6b}"
".off{opacity:.45}"
// v1.8 改版:分区标题/额度提示/magpie 模型行/折叠区/吸底保存
"section{margin-top:20px}"
"h2.sec{font-size:14px;color:#FACC15;margin:0 0 8px;letter-spacing:1px;font-weight:700}"
".quota{color:#58a6ff;font-size:12px;background:#16202c;border-radius:6px;padding:6px 10px;margin:6px 0;line-height:1.6}"
".mrow{display:none;align-items:center;gap:8px;margin:6px 0}"
".mrow.on{display:flex}.mrow.dim{opacity:.4}"
".mrow .klabel{flex:0 0 88px;font-size:13px;color:#c9c9d4}"
".mrow input{flex:1;min-width:0}"
".mrow .tag{flex:0 0 auto;font-size:11px;padding:2px 6px;border-radius:4px;background:#20262e;color:#FACC15}"
".mrow .req{flex:0 0 auto;font-size:12px;color:#888}"
"details{margin-top:6px}details summary{cursor:pointer;color:#c9c9d4;font-size:14px;padding:8px 0;list-style:none}"
"details summary::before{content:'▸ ';color:#FACC15}details[open] summary::before{content:'▾ '}"
".savebar{position:sticky;bottom:0;background:#111;padding:10px 0;z-index:9}"
".savebar button{width:100%;padding:12px;font-size:16px;border-radius:10px;border:0;background:#FACC15;color:#111;font-weight:700}"
"</style>"
"<body style='font-family:sans-serif;background:#111;color:#eee;padding:18px'>"
"<h2>AI Passport 配置</h2>"
"<button form=sf style='padding:10px 22px;margin:6px 0'>保存并重启</button><br>"
"<form id=sf method=POST action=/save onsubmit='return chkSsid()&&noPd()'>"
"<section><h2 class=sec>① Wi-Fi</h2>"
"Wi-Fi 名<br>"
"<select id=wsel style='width:95%;padding:10px;background:#20202a;color:#eee;"
"border:1px solid #3a3a44;border-radius:8px;font-size:16px'>"
"<option value=''>（加载中…）</option></select><br>"
"<input id=ssidin style='width:95%;display:none;margin-top:4px;padding:10px 12px;"
"font-size:16px;line-height:1.5;border-radius:8px;border:1px solid #3a3a44;"
"background:#20202a;color:#eee' placeholder='手动输入 Wi-Fi 名'><br>"
"<input type=hidden name=ssid id=ssid>"
"<span id=wstat style='color:#888;margin-left:8px'>正在搜索附近 WiFi，请稍候约 3 秒…</span>"
"<span id=ssiderr style='display:none;color:#ff6b6b'>请填写 Wi-Fi 名</span><br><br>"
"密码<br><input name=pass type=password style='width:95%'><br><br>"
"@WIFIBTN@"
"</section><section><h2 class=sec>② 语音链路（ASR / LLM / TTS）</h2>"
"<label>链路模式</label>"
"<select name=linkmode id=linkmode style='width:95%;padding:10px;"
"background:#fff;color:#111;border:2px solid #111;border-radius:8px;font-weight:600'>"
// 设计决定 2026-12-03:千问全链暂停,选项注释;恢复时去注释。
// "<option value='qwen'>Qwen 全家桶（初始 1M 免费额度）</option>"
"<option value='xz'>小智语音（xiaozhi 云端 ASR/LLM/TTS)</option>"
"<option value='split'>分步自选：ASR / LLM / TTS</option>"
"</select>"
"<div id=xzhint style='display:none;margin:8px 0;padding:8px 10px;border-radius:8px;"
"background:#2a2410;color:#ffd479;font-size:14px;line-height:1.5'>首次使用小智：保存重启后，"
"在待机屏<b>按住 OK 键</b>，屏上会出现 6 位绑定码，用手机登录 xiaozhi.me 输入绑定即可（只需绑一次）</div><br>"
"<label>语音识别 ASR</label>"
"<select name=aprov id=aprov style='width:95%'>"
"<option value='sf'>默认-免费-硅基流动 SenseVoiceSmall（速度较慢）</option>"
"<option value='ds'>低价-deepseek-api</option>"
"<option value='mg'>magpie 网关</option></select>"
"<label>语言模型 LLM</label>"
"<select name=lprov id=lprov style='width:95%'>"
"<option value='mb'>免费-面壁 MiniCPM-V-4.7</option>"
"<option value='sn'>免费-商汤 SenseNova 6.8-flash-lite</option>"
"<option value='ds'>低价-deepseek-v4.1flash</option>"
"<option value='lan'>magpie 网关</option></select>"
"<label>语音合成 TTS</label>"
"<select name=tts id=tts style='width:95%'>"
"<option value='1'>默认-免费-mimov2.5tts</option>"
"<option value='2'>magpie 网关</option>"
"<option value='0'>关闭（只显示文字）</option></select>"
"<label>MIMO 音色</label>"
"<select name=mvoice id=mvoice style='width:95%'>@MVOICEOPTS@</select>"
"</section><section><h2 class=sec>③ 云端 Key（仅所选链路需要）</h2>"
"<label>模型 Key</label>"
// 设计决定 2026-12-03:千问全链暂停——Qwen Key 框隐藏(display:none),保留 DOM 供 JS g('k_qkey')/@K_QKEY@ 不崩
"<div class=kr style='display:none'>Qwen Key <a href='https://www.qianwenai.com' target=_blank rel=noopener>千问云</a>"
" <span id=r_qkey class=req></span><br><input name=qkey id=k_qkey placeholder='sk-...' style='width:95%'></div>"
"<div class=kr>面壁 Key <a href='https://platform.modelbest.cn/console/keys' target=_blank rel=noopener>登录</a>"
" <span id=r_mbkey class=req></span><br><input name=mbkey id=k_mbkey placeholder='sk-...' style='width:95%'></div>"
"<div class=quota>ℹ MiniCPM-V-4.7 · 小参数模型 · 长期免费</div>"
"<div class=kr>商汤 Key <a href='https://platform.sensenova.cn/console/keys' target=_blank rel=noopener>登录</a>"
" <span id=r_snkey class=req></span><br><input name=snkey id=k_snkey placeholder='sk-...' style='width:95%'></div>"
"<div class=quota>ℹ 商汤 Token Plan 公测免费：每模型每 5 小时约 1500 次调用，另有积分池上限</div>"
"<div class=kr>MiMo Key <a href='https://platform.xiaomimimo.com' target=_blank rel=noopener>登录</a>"
" <span id=r_mkey class=req></span><br><input name=mkey id=k_mkey placeholder='MiMo API Key' style='width:95%'></div>"
"<div class=quota>ℹ mimov2.5-tts · 长期免费</div>"
"<div class=kr>硅基流动 Key <a href='https://cloud.siliconflow.cn' target=_blank rel=noopener>登录</a>"
" <span id=r_skey class=req></span><br><input name=skey id=k_skey placeholder='sk-...' style='width:95%'></div>"
"<div class=quota>ℹ 硅基流动 ASR 免费期至 2026-12-14，之后按量计费</div>"
"<div class=kr>DeepSeek Key <a href='https://platform.deepseek.com/api_keys' target=_blank rel=noopener>登录</a>"
" <span id=r_dkey class=req></span><br><input name=key id=k_dkey placeholder='sk-...' style='width:95%'></div>"
"<label>magpie 网关（ASR/LLM/TTS 共用地址与 Key，模型按链路填）</label>"
"地址 <span id=r_mgw_url class=req></span><br><input name=mgw_url id=k_mgw_url value='@MGW_URL@' placeholder='http://192.168.x.x:3425' style='width:95%'><br>"
"Key <span id=r_mgw_key class=req></span><br><input name=mgw_key id=k_mgw_key placeholder='sk-...' style='width:95%'><br>"
"<div class=mrow id=m_llm><span class=klabel>对话模型</span><input name=mgw_model id=k_mgw_model value='@MGW_LM@' placeholder='供应商/模型' style='flex:1'>"
"<span class=tag>LLM</span><span class=req id=r_mgw_model></span></div>"
"<div class=mrow id=m_asr><span class=klabel>识别模型</span><input name=mgw_asr_model id=k_mgw_asr_model value='@MGW_AM@' placeholder='供应商/模型' style='flex:1'>"
"<span class=tag>ASR</span><span class=req id=r_mgw_asr_model></span></div>"
"<div class=mrow id=m_tts><span class=klabel>播报模型</span><input name=mgw_tts_model id=k_mgw_tts_model value='@MGW_TM@' placeholder='供应商/模型' style='flex:1'>"
"<span class=tag>TTS</span><input name=mgw_tts_voice id=k_mgw_tts_voice value='@MGW_TV@' placeholder='音色' style='flex:0 0 80px'>"
"<span class=req id=r_mgw_tts_model></span><span class=req id=r_mgw_tts_voice></span></div>"
"<div class=quota>ℹ ASR 实测: workbuddy/workbuddy-transcribe（需 workbuddy 插件）</div>"
"<div class=quota>ℹ TTS 需返回 wav 24kHz/单声道/s16le，非流式首音慢；实测: "
"siliconflow/FunAudioLLM/CosyVoice2-0.5B:anna（最低价）· moss/moss-tts-2.0-flash-preview（音质最佳，音色填 voice_id）· "
"qwen-cn/qwen-audio-3.0-tts-flash（音色见官方文档）</div>"
"<p style='color:#888;font-size:13px;margin:4px 0 12px'>Key 只需填一次，之后开机自动使用；"
"key 保存后不回显（安全），绿框=已存。注册先把手机切回家里的 WiFi 或流量；"
"连着 AI Passport 热点时没有外网。</p>"
"</section><section><h2 class=sec>④ 个性化（人设 / 记忆 / 定时搭话）</h2>"
"<details><summary>展开编辑（不常改）</summary>"
"<div class=chk-row><input type=checkbox name=persona_on value=1 id=ck_per@PERSONA_ON@>"
"<label for=ck_per>启用人设提示词<span class=chk-hint>（关=用内置默认人设，不读下方文本）</span></label></div>"
"<label>人设</label>"
"<select name=pa id=pa style='width:95%'>@PERSONAOPTS@</select>"
"<div id=pva style='display:none'>@PVA@</div>"
"<div id=pvb style='display:none'>@PVB@</div>"
"<div id=pprev style='color:#c9c9d4;font-size:13px;line-height:1.6;margin:6px 0 10px;white-space:pre-wrap'></div>"
"<div id=pcd style='display:none'>"
"<span class=psub>① 背景<small>你是谁、在哪、做什么（≤120 字）</small></span><textarea name=pbg rows=3 style='width:95%'>@PBG@</textarea>"
"<span class=psub>② 性格<small>说话风格、情绪特点（≤250 字）</small></span><textarea name=ptr rows=4 style='width:95%'>@PTR@</textarea>"
"<span class=psub>③ 口癖<small>固定句式、称呼、语气词（≤250 字）</small></span><textarea name=phb rows=4 style='width:95%'>@PHB@</textarea>"
"<span class=psub>④ 规矩<small>绝对不能做的事（≤200 字）</small></span><textarea name=pru rows=3 style='width:95%'>@PRU@</textarea>"
"</div>"
"<p style='color:#888;margin:4px 0 12px'>内置人设自带示例对话（只读预览在上方）；选「自定义」只拼背景/性格/口癖/规矩四段。</p>"
// v1.7 记忆区:对话中说「记住/记一下」自动入 NVS mem,此处可查看/编辑/清空(留空=清空)
"<label>记忆</label>"
"<textarea name=mem id=mem rows=6 style='width:95%'>@MEM@</textarea>"
"<span style='color:#888;font-size:13px'>对话里说「记住/记一下」会自动记下，每行一条，最多 20 条共 1536 字节，超限丢最旧；留空保存=清空。条目过多时网页可能显示不全，此时保存不改动记忆。</span><br>"
"<input type=hidden name=memok value=@MEMOK@>"
// item98:恢复定时区块,改名「定时搭话」(知乎热榜,屏保空闲时抓;旧新闻播报提示词不再暴露)
"<div class=chk-row><input type=checkbox name=news value=1 id=ck_news@NEWS@>"
"<label for=ck_news>定时搭话<span class=chk-hint>（默认关;开后也可点主界面报纸图标开关;建议先选免费层模型再开）</span></label></div>"   // item122:三点提示
"<label>搭话间隔（分钟）</label>"
"<input name=news_int type=number value=@NEWS_INT@ min=10 max=1440 style='width:95%'>"
"<span style='color:#888;font-size:13px'>默认 120 分钟；对话/放音中自动跳过</span><br>"
"</details></section>"
"<p style='color:#888;font-size:13px'>留空的项保持原值</p>"
"</form>"
"<button form=sf style='padding:10px 22px;margin-top:8px'>保存并重启</button>"
"<div class=savebar><button form=sf>保存并重启</button></div>"

"<script>"
"function onSel(){var s=document.getElementById('wsel'),m=document.getElementById('ssidin'),"
"h=document.getElementById('ssid'),e=document.getElementById('ssiderr');"
"if(s.value=='__OTHER__'){m.style.display='block';h.value=m.value;}"
"else{m.style.display='none';h.value=s.value;}"
"e.style.display='none';}"
"function chkSsid(){var v=document.getElementById('ssid').value.replace(/^\\s+|\\s+$/g,'');"
"var e=document.getElementById('ssiderr');if(!v){e.style.display='inline';return false;}"
"if(g('linkmode').value=='qwen'&&!g('k_qkey').value.replace(/^\\s+|\\s+$/g,'')){alert('Qwen Key 必填');return false;}"
"return true;}"
"function noPd(){var t=g('persona');if(t&&!window.PD)t.disabled=true;return true;}"
"function renderAps(j){var sel=document.getElementById('wsel');sel.innerHTML='';"
"var h=document.getElementById('ssid'),m=document.getElementById('ssidin');"
"if(j.aps&&j.aps.length){for(var i=0;i<j.aps.length;i++){var a=j.aps[i];"
"var o=document.createElement('option');o.value=a.s;o.textContent=a.s+'  '+a.r+'dBm';sel.appendChild(o);}}"
"else{var o0=document.createElement('option');o0.value='';"
"o0.textContent='没搜到，可手动填';sel.appendChild(o0);}"
"var ot=document.createElement('option');ot.value='__OTHER__';ot.textContent='其他(手输)';sel.appendChild(ot);"
"var cur=h.value.replace(/^\\s+|\\s+$/g,'');"
"if(!cur&&j.aps&&j.aps.length)sel.value=j.aps[0].s;"
"else if(cur){sel.value=cur;if(sel.value!=cur){sel.value='__OTHER__';m.value=cur;}}"
"onSel();return j.aps&&j.aps.length?j.aps.length:0;}"
// r45:页面打开即自动扫描——先吃 prov_start 预扫缓存;缓存空才触发设备重扫(AP 模式临时开 STA 接口)
"async function loadAps(){var st=g('wstat');st.textContent='正在搜索附近 WiFi，请稍候约 3 秒…';"
"try{var r=await fetch('/scan');var j=await r.json();var n=renderAps(j);"
"if(n){st.textContent='已扫描 '+n+' 个（仅 2.4GHz）';return;}"
"st.textContent='没搜到，正在重新搜索…';"
"var r2=await fetch('/scan?fresh=1');var j2=await r2.json();var n2=renderAps(j2);"
"st.textContent=n2?('已扫描 '+n2+' 个（仅 2.4GHz）'):'没搜到，可手动填';}"
"catch(e){st.textContent='没搜到，可手动填';}}"
"document.getElementById('wsel').addEventListener('change',onSel);"
"document.getElementById('ssidin').addEventListener('input',function(){"
"if(document.getElementById('wsel').value=='__OTHER__')document.getElementById('ssid').value=this.value;"
"document.getElementById('ssiderr').style.display='none';});"
"var KY=['qkey','mbkey','snkey','mkey','skey','dkey','mgw_url','mgw_key','mgw_model','mgw_asr_model','mgw_tts_model','mgw_tts_voice'];"
"var SV={qkey:'@K_QKEY@',mbkey:'@K_MBKEY@',snkey:'@K_SNKEY@',mkey:'@K_MKEY@',skey:'@K_SKEY@',dkey:'@K_DKEY@',"
"mgw_url:'@K_MGW_URL@',mgw_key:'@K_MGW_KEY@',mgw_model:'@K_MGW_MODEL@',"
"mgw_asr_model:'',mgw_tts_model:'',mgw_tts_voice:''};"
"function g(i){return document.getElementById(i)}"
"function upd(){var lm=g('linkmode').value,q=lm=='qwen',xz=lm=='xz',a=g('aprov').value,l=g('lprov').value,t=g('tts').value,r={};"
"['aprov','lprov','tts','mvoice'].forEach(function(i){g(i).className=(q||xz)?'off':''});""g('xzhint').style.display=xz?'block':'none';"
"if(q){r.qkey=1;}else if(xz){}else{"
"g('m_llm').className='mrow'+(l=='lan'?' on':' dim');"
"g('m_asr').className='mrow'+(a=='mg'?' on':' dim');"
"g('m_tts').className='mrow'+(t=='2'?' on':' dim');"
"if(a=='sf')r.skey=1;else if(a=='mg'){r.mgw_url=1;r.mgw_key=1;r.mgw_asr_model=1;}else r.dkey=1;"
"if(l=='sf')r.skey=1;else if(l=='mb')r.mbkey=1;else if(l=='sn')r.snkey=1;else if(l=='ds')r.dkey=1;else{r.mgw_url=1;r.mgw_key=1;r.mgw_model=1;}"
"if(t=='1')r.mkey=1;else if(t=='2'){r.mgw_url=1;r.mgw_key=1;r.mgw_tts_model=1;r.mgw_tts_voice=1;}}"
"KY.forEach(function(i){var k=g('k_'+i),s=g('r_'+i),need=!!r[i],"
"v=k.value.replace(/^\\s+|\\s+$/g,'');"
"f=!!v||SV[i]=='1';"
"if(need)s.innerHTML='<span class=reqneed>必填</span>'+(f?'·已填':'·未填');"
"else s.textContent='无需';"
"k.className=need?(f?'ok':'bad'):'';});}"
"function setv(lm,ap,lp,tv,mv){g('linkmode').value=lm||'split';"
"g('aprov').value=ap;g('lprov').value=lp;g('tts').value=tv;g('mvoice').value=mv;"
"['linkmode','aprov','lprov','tts','mvoice'].forEach(function(i){g(i).addEventListener('change',upd)});"
"g('pa').addEventListener('change',pd);pd();"
"KY.forEach(function(i){g('k_'+i).addEventListener('input',upd)});upd();}"
"function pd(){var v=g('pa').value,c=v=='custom';"
"g('pcd').style.display=c?'block':'none';"
"var pv=g('pprev');if(c){pv.textContent='';return;}"
"pv.textContent=(v=='b'?g('pvb'):g('pva')).textContent;}"
"setv('@LINKMODE@','@APROV@','@LPROV@','@TTSV@','@MVOICE@');"
"loadAps();"
"</script></body>";

// 页面里 @X@ 占位符处回填 NVS 存档。用 chunk 分段发,不把整页塞进 snprintf——
// 页面里 style 带 '%',格式化会吃参数。v1.4.1:send_sub 已并入 h_root 的「最早 mark」循环,删除。

// item121:旧单段 persona 按内联标记拆四段回显(只回显不落 NVS,点保存才写四键)。
// 边界标记:性格/口癖/说话(→口癖)/规矩,半/全角冒号皆可;称呼:不算边界(留背景开头)。
// 标记前一字节不得是 ASCII 字母数字(防正文误判);字段重复或命中不足两个→不拆,全留背景。
static int persona_mark(const char *p, int *field) {
    static const struct { const char *m; int f; } mk[] = {
        {"性格", 1}, {"口癖", 2}, {"说话", 2}, {"规矩", 3},
    };
    for (int k = 0; k < 4; k++) {
        size_t ml = strlen(mk[k].m);
        if (strncmp(p, mk[k].m, ml)) continue;
        if (p[ml] == ':') { *field = mk[k].f; return (int)ml + 1; }
        if ((unsigned char)p[ml] == 0xEF && (unsigned char)p[ml + 1] == 0xBC &&
            (unsigned char)p[ml + 2] == 0x9A) { *field = mk[k].f; return (int)ml + 3; }
    }
    return 0;
}

static bool persona_boundary_ok(const char *b, const char *p) {
    if (p == b) return true;
    // 前一「字符」须为空白/ASCII 标点/CJK 句读——解码前一 UTF-8 字符判定,
    // 汉字等其它字符紧贴标记视为正文误用,拒为边界(宁可不拆)。
    const unsigned char *s = (const unsigned char *)p - 1;
    while (s > (const unsigned char *)b && (*s & 0xC0) == 0x80) s--;   // 回退到字符首字节
    uint32_t cp;
    if (*s < 0x80) cp = *s;
    else if ((*s & 0xE0) == 0xC0 && s + 1 < (const unsigned char *)p)
        cp = ((uint32_t)(*s & 0x1F) << 6) | (s[1] & 0x3F);
    else if ((*s & 0xF0) == 0xE0 && s + 2 < (const unsigned char *)p)
        cp = ((uint32_t)(*s & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    else return false;
    if (cp < 0x80) return !(cp >= '0' && cp <= '9') && !(cp >= 'A' && cp <= 'Z') &&
                           !(cp >= 'a' && cp <= 'z');
    return cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F || cp == 0xFF0C || cp == 0x3001 ||
           cp == 0xFF1B || cp == 0xFF1A || cp == ' ' || cp == '\n' || cp == '\t' || cp == '\r';
}

static void persona_split(char *b, const char **seg) {
    seg[0] = seg[1] = seg[2] = seg[3] = 0;
    int hp[16], hf[16], hl[16], n = 0;
    for (char *p = b; *p && n < 16; p++) {
        if (!persona_boundary_ok(b, p)) continue;
        int f = 0, l = persona_mark(p, &f);
        if (l) { hp[n] = (int)(p - b); hf[n] = f; hl[n] = l; n++; p += l - 1; }
    }
    if (n < 2) { seg[0] = b; return; }              // 边界不明:全留背景
    for (int i = 0; i < n; i++)                     // 同字段两段无法合并→歧义不拆
        for (int j = i + 1; j < n; j++)
            if (hf[i] == hf[j]) { seg[0] = b; return; }
    for (int i = 0; i < n; i++) {                   // 标记起点截断前段,本段从标记尾起
        b[hp[i]] = 0;
        const char *s = b + hp[i] + hl[i];
        while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
        seg[hf[i]] = s;
    }
    seg[0] = b;
}

static esp_err_t h_root(httpd_req_t *r) {
    extern const char *ds_default_persona(void);
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    if (!s_body) {
        // v1.4.1:池分配失败不再发裸模板(@占位符字面量会暴露,开发者踩坑),改独立低内存页;
        // 裸模板路径就此彻底删除——任何情况下未替换的 PAGE 都不发给用户。
        static const char LOWMEM[] =
            "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
            "<body style='font-family:sans-serif;background:#111;color:#eee;padding:18px;text-align:center'>"
            "<h2 style='color:#FACC15;margin-top:60px'>内存紧张，请刷新重试</h2>"
            "<p style='color:#c9c9d4'>若反复出现，请断开多余的设备连接后重新打开本页</p></body>";
        return httpd_resp_send(r, LOWMEM, HTTPD_RESP_USE_STRLEN);
    }
    // ① NVS 存档回填:linkmode/news/strm/tts/persona_on;键缺按默认(ds/关/开/开)
    // v1.4.2 修 checked checked:ts/po 原 [8] 装 " checked"(8 字符)无 NUL 终止,
    // strlen 读穿到相邻数组再拼出第二个 checked;nw memcpy 8B 也不带 NUL。统一 [16]+显式 NUL。
    char lm[8] = "split", ap[8] = "sf", lp[8] = "sf", tv[8] = "1";
    char mv[24] = "", nw[16] = "", po[16] = " checked";
    char ni[16] = "120";
    // 设计决定 2026-12-03:千问全链暂停——下拉无 qwen 项,回填恒 split(旧 NVS 值不读)
    // { char v[16]; if (prov_get("linkmode", v, sizeof(v)) > 0 && !strcmp(v, "qwen")) memcpy(lm, "qwen", 5); }
    { char v[16]; if (prov_get("linkmode", v, sizeof(v)) > 0 && !strcmp(v, "xz")) memcpy(lm, "xz", 3); }
    { char v[16]; if (prov_get("aprov", v, sizeof(v)) > 0) {   // v1.8:+mg 回填,否则下拉假显示 sf
          if (!strcmp(v, "ds")) memcpy(ap, "ds", 3);
          else if (!strcmp(v, "mg")) memcpy(ap, "mg", 3); } }
    { char v[16];
      if (prov_get("lprov", v, sizeof(v)) > 0) {
          if (!strcmp(v, "mb")) memcpy(lp, "mb", 3);
          else if (!strcmp(v, "sn")) memcpy(lp, "sn", 3);
          else if (!strcmp(v, "ds")) memcpy(lp, "ds", 3);
          else if (!strcmp(v, "lan")) memcpy(lp, "lan", 4);
      } }
    if (prov_news_on()) { memcpy(nw, " checked", 9); nw[8] = 0; }
    { char vt[8] = "";   // v1.8:tts=2(magpie)要原样回显,不能被 prov_tts_on 压成 0/1
      if (prov_get("tts", vt, sizeof(vt)) > 0 && vt[0] == '2') memcpy(tv, "2", 2);
      else if (!prov_tts_on()) memcpy(tv, "0", 2); }
    if (!prov_persona_on()) po[0] = 0;
    { char v[16]; int n = prov_get("news_int", v, sizeof(v));
      if (n > 0 && v[0]) snprintf(ni, sizeof(ni), "%d", prov_news_int_min()); }
    // v1.8:magpie 地址/模型名/音色回显(非密,直接 value= 回显;地址空=模板默认)
    { char v[128]; s_mgw_url[0] = 0;
      if (prov_get("mgw_url", v, sizeof(v)) > 0) strlcpy(s_mgw_url, v, sizeof(s_mgw_url)); }
    { char v[128];
      s_mlm[0] = s_mam[0] = s_mtm[0] = s_mtv[0] = 0;
      if (prov_get("mgw_model", v, sizeof(v)) > 0) esc3(s_mlm, sizeof(s_mlm), v);
      if (prov_get("mgw_asr_model", v, sizeof(v)) > 0) esc3(s_mam, sizeof(s_mam), v);
      if (prov_get("mgw_tts_model", v, sizeof(v)) > 0) esc3(s_mtm, sizeof(s_mtm), v);
      if (prov_get("mgw_tts_voice", v, sizeof(v)) > 0) esc3(s_mtv, sizeof(s_mtv), v); }
    // ② 人设(item96):选内置 A/B 预览,或四段自定义。四段转义后顺序放进 s_body,subs 用偏移取值。
    extern const char *ds_persona_builtin(int i);
    char psel[8] = "a";
    {
        char v[8] = "";
        if (prov_get("persona_sel", v, sizeof(v)) > 0 &&
            (!strcmp(v, "a") || !strcmp(v, "b") || !strcmp(v, "custom"))) strlcpy(psel, v, sizeof(psel));
        else {   // 旧版:只有单段 persona 键 → 视为自定义
            char lg[8];
            if (prov_get("persona", lg, sizeof(lg)) > 0) strlcpy(psel, "custom", sizeof(psel));
        }
    }
    size_t foff[4] = {0}, flen[4] = {0};
    {
        static const char *fk[4] = { "p_bg", "p_tr", "p_hb", "p_ru" };
        char blob[1100];                   // item121:旧单段 persona 工作区;P_VAL=1024 时代上限 1023B,840 会截掉规矩段
        const char *seg[4] = {0, 0, 0, 0};
        bool legacy = true;
        for (int i = 0; i < 4; i++) if (prov_size(fk[i]) > 1) { legacy = false; break; }
        if (legacy) {
            if (prov_get("persona", blob, sizeof(blob)) > 0) persona_split(blob, seg);
            else { seg[0] = ""; seg[1] = ""; seg[2] = ""; seg[3] = ""; }
        }
        int o = 0;
        for (int i = 0; i < 4; i++) {
            char v[820] = "";
            const char *src;
            if (legacy) src = seg[i] ? seg[i] : "";
            else {
                prov_get(fk[i], v, sizeof(v));
                if (i == 0 && !v[0]) {   // 非全空时 p_bg 单独缺:旧单段 persona 走 blob(1100)读全,勿用 v[820] 截断
                    if (prov_get("persona", blob, sizeof(blob)) > 0) src = blob;
                    else src = v;
                } else src = v;
            }
            foff[i] = (size_t)o;
            for (const char *p = src; *p && o < P_BODY - 8; p++) {     // HTML 转义
                switch (*p) {
                case '&': o += snprintf(s_body + o, P_BODY - o, "&amp;"); break;
                case '<': o += snprintf(s_body + o, P_BODY - o, "&lt;"); break;
                case '>': o += snprintf(s_body + o, P_BODY - o, "&gt;"); break;
                default:  s_body[o++] = *p; break;
                }
            }
            s_body[o] = 0;
            flen[i] = (size_t)o - foff[i];
            o++;                                                       // NUL 分隔,下一段接后
        }
        if (o >= P_BODY) o = P_BODY - 1;
        s_body[o] = 0;
    }
    char popts[192];
    snprintf(popts, sizeof(popts),
             "<option value='a'%s>傲娇大肥鱼</option><option value='b'%s>爱弥斯</option>"
             "<option value='custom'%s>自定义</option>",
             !strcmp(psel, "a") ? " selected" : "", !strcmp(psel, "b") ? " selected" : "",
             !strcmp(psel, "custom") ? " selected" : "");
    // ②b MiMo 音色回填:NVS 值选中,空=默认冰糖
    { prov_get("mvoice", mv, sizeof(mv));
      voice_opts(s_mopt, sizeof(s_mopt), MIMO_VOICE_SPEC, mv); }
    // ②c news_prompt 回填+HTML 转义(写入独立缓冲,textarea 内 & < > 都须转义)
    // v1.4.2:空=预填 ds_news_prompt 默认全文(设计决定:不再 placeholder,直接在默认文案上改);
    // h_save 侧有 same_as_def 判,未改动保存仍删键回落默认,不会把默认文案误存成 custom。
    prov_news_prompt(s_nprompt, sizeof(s_nprompt));
    if (!s_nprompt[0]) {
        extern const char *ds_news_prompt(void);
        const char *def = ds_news_prompt();
        snprintf(s_nprompt, sizeof(s_nprompt), "%s", def ? def : "");
    }
    { char tmp[640]; int m = 0;
      for (const char *p = s_nprompt; *p && m < (int)sizeof(tmp) - 8; p++) {
          if (*p == '&') { memcpy(tmp + m, "&amp;", 5); m += 5; }
          else if (*p == '<') { memcpy(tmp + m, "&lt;", 4); m += 4; }
          else if (*p == '>') { memcpy(tmp + m, "&gt;", 4); m += 4; }
          else tmp[m++] = *p;
      }
      tmp[m] = 0;
      memcpy(s_nprompt, tmp, sizeof(s_nprompt));
    }
    // ②d key 已填标志(item88/92):只回 '1'/'' 占位,不回显 key 明文;JS upd() 按 SV 判绿/红。
    // item92:改 prov_size 只查长度——prov_get+96B 缓冲对 >95B 长 key 返回 INVALID_LENGTH 误判未存。
    char kf_q[2]="", kf_b[2]="", kf_n[2]="", kf_m[2]="", kf_s[2]="", kf_d[2]="";
    char kf_gu[2]="", kf_gk[2]="", kf_gm[2]="";
    { 
      struct { const char *nk; char *fl; } kf[] = {
          {"qkey",kf_q},{"mbkey",kf_b},{"snkey",kf_n},{"mkey",kf_m},{"skey",kf_s},{"dkey",kf_d},
          {"mgw_url",kf_gu},{"mgw_key",kf_gk},{"mgw_model",kf_gm}};
      for (size_t i = 0; i < sizeof(kf)/sizeof(kf[0]); i++)
          if (prov_size(kf[i].nk) > 1) kf[i].fl[0] = '1';   // >1:滤掉空串(长度含 NUL 时空串=1)
    }
    // ②e v1.7 记忆回填:mem_load 原文 → HTML 转义进 s_mem(独立池块,不进 s_body 替换链);
    // 转义超 MEM_CAP 截断时 memok=0,h_save 跳过写回防半截覆盖旧记忆。
    char memok[2] = "1";
    s_mem[0] = 0;
    {   char memraw[1560];
        if (mem_load(memraw, sizeof(memraw)) > 0 && memraw[0]) {
            int mo = 0;
            for (const char *p = memraw; *p; p++) {
                const char *rep = (*p == '&') ? "&amp;" : (*p == '<') ? "&lt;" : (*p == '>') ? "&gt;" : NULL;
                int rl = rep ? (int)strlen(rep) : 1;
                if (mo + rl >= MEM_CAP - 8) { memok[0] = '0'; break; }
                if (rep) { memcpy(s_mem + mo, rep, (size_t)rl); mo += rl; }
                else s_mem[mo++] = *p;
            }
            s_mem[mo] = 0;
        }
    }
    // ③ 分段发送(v1.4.1 重写):subs 必须按 PAGE 模板中 mark 出现顺序处理——
    // strstr 从 tpl 当前位置向后找,顺序错位会把指针跳过未处理 mark(v1.4.1 首版实测:
    // @NEWS@ 排第二把 tpl 跳到尾部,@TTS@/@DVOICEOPTS@/@QVOICEOPTS@/@PERSONA_ON@/@PERSONA@ 全裸奔)。
    // 现按「模板中最早的 mark」逐个替换,顺序天然正确;@PERSONA@ 值是转义后的 textarea(s_body/o)。
    // (@STRM@ 已不在模板且 strm 不再由网页处理,不列入。)
    // r43:AP 模式才给「连接 WiFi」按钮;LAN 模式空串=不显示
    char wb[600] = "";
    if (!s_is_lan)
        snprintf(wb, sizeof(wb),
            "<div style='margin:4px 0 12px'>"
            // r47:改真表单提交(formaction),不依赖 JS;JS 失效也能提交 WiFi
            "<button type=submit form=sf formaction='/wifi' style='padding:10px 22px;font-size:16px;"
            "border-radius:8px;border:2px solid #111;background:#FACC15;color:#111;font-weight:700'>连接 WiFi</button>"
            "<div style='color:#888;font-size:13px;margin-top:4px'>只连 WiFi 不保存 key;"
            "连上后设备屏会出新二维码,手机切回家网络再扫。</div></div>");
    struct { const char *mark; const char *val; size_t vlen; } subs[] = {
        { "@WIFIBTN@", wb, 0 },
        { "@LINKMODE@", lm, 0 }, { "@APROV@", ap, 0 }, { "@LPROV@", lp, 0 },
        { "@TTSV@", tv, 0 }, { "@MVOICE@", mv, 0 }, { "@MVOICEOPTS@", s_mopt, 0 },
        { "@PERSONA_ON@", po, 0 },
        { "@PERSONAOPTS@", popts, 0 },
        { "@PVA@", ds_persona_builtin(0), 0 }, { "@PVB@", ds_persona_builtin(1), 0 },
        { "@PBG@", s_body + foff[0], flen[0] }, { "@PTR@", s_body + foff[1], flen[1] },
        { "@PHB@", s_body + foff[2], flen[2] }, { "@PRU@", s_body + foff[3], flen[3] },
        { "@MEM@", s_mem, 0 }, { "@MEMOK@", memok, 0 },
        { "@NEWS@", nw, 0 }, { "@NEWS_INT@", ni, 0 },
        { "@NEWSPROMPT@", s_nprompt, 0 },
        { "@K_QKEY@", kf_q, 0 }, { "@K_MBKEY@", kf_b, 0 }, { "@K_SNKEY@", kf_n, 0 },
        { "@K_MKEY@", kf_m, 0 },
        { "@K_SKEY@", kf_s, 0 }, { "@K_DKEY@", kf_d, 0 },
        { "@K_MGW_URL@", kf_gu, 0 }, { "@K_MGW_KEY@", kf_gk, 0 }, { "@K_MGW_MODEL@", kf_gm, 0 }, { "@MGW_URL@", s_mgw_url, 0 },
        { "@MGW_LM@", s_mlm, 0 }, { "@MGW_AM@", s_mam, 0 },
        { "@MGW_TM@", s_mtm, 0 }, { "@MGW_TV@", s_mtv, 0 },
    };
    for (size_t k = 0; k < sizeof(subs) / sizeof(subs[0]); k++) {
        if (!subs[k].val) subs[k].val = s_body;          // @PERSONA@ 的 val 在循环前补
        if (!subs[k].vlen) subs[k].vlen = strlen(subs[k].val);
    }
    const char *tpl = PAGE;
    for (;;) {
        const char *best = NULL; size_t bi = 0;
        for (size_t i = 0; i < sizeof(subs) / sizeof(subs[0]); i++) {
            const char *m = strstr(tpl, subs[i].mark);
            if (m && (!best || m < best)) { best = m; bi = i; }
        }
        if (!best) break;
        if (best > tpl) httpd_resp_send_chunk(r, tpl, (size_t)(best - tpl));   // 相邻 mark 间距为 0 时同样防 0 块
        // v1.4.1 铁证:空值 mark(nw/ts/po/news_prompt 可空)发 vlen=0 的 chunk,
        // httpd_resp_send_chunk 会写 "0\r\n"——chunked 编码的终止符!客户端在此截断,
        // @NEWS@ 之后整页丢失(人设后全消失案根因,非栈溢出)。空值直接跳过不发块。
        if (subs[bi].vlen) httpd_resp_send_chunk(r, subs[bi].val, subs[bi].vlen);
        tpl = best + strlen(subs[bi].mark);
    }
    if (*tpl) httpd_resp_send_chunk(r, tpl, HTTPD_RESP_USE_STRLEN);   // 尾段非空才发,防同款 0 块
    httpd_resp_send_chunk(r, NULL, 0);
    // v1.4.1 自检(首个 GET 一次):PAGE 里每个 @X@ 占位符必须在 subs 名单内——
    // 漏登记=该 mark 原样发给用户(裸奔)。按「最早 mark」循环后顺序已天然正确,只需查登记。
    static bool s_mark_audited;
    if (!s_mark_audited) {
        s_mark_audited = true;
        for (const char *p = PAGE; (p = strchr(p, '@')); ) {
            const char *e = strchr(p + 1, '@');
            if (!e || e == p + 1 || e - p > 20) { if (!e) break; p++; continue; }
            char mk[24]; size_t ml = (size_t)(e - p + 1);
            if (ml < sizeof(mk)) {
                memcpy(mk, p, ml); mk[ml] = 0;
                bool known = false;
                for (size_t i = 0; i < sizeof(subs) / sizeof(subs[0]); i++)
                    if (!strcmp(mk, subs[i].mark)) { known = true; break; }
                if (!known) ESP_LOGW(TAG, "mark %.20s not in subs list", mk);
            }
            p = e + 1;
        }
    }
    return ESP_OK;
}

// key 去空白 + 只收可打印 ASCII;不合格拒写(信任边界)
static void save_key(const char *nvs, char *v) {
    while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') v++;
    size_t l = strlen(v);
    while (l && (v[l - 1] == ' ' || v[l - 1] == '\t' || v[l - 1] == '\r' || v[l - 1] == '\n')) v[--l] = 0;
    if (api_key_safe(v)) { prov_put(nvs, v); ESP_LOGI(TAG, "%s saved %uB", nvs, (unsigned)l); }
    else ESP_LOGW(TAG, "%s rejected non-printable/empty", nvs);
}

static esp_err_t h_save(httpd_req_t *r) {
    ESP_LOGI(TAG, "save start free=%u maxblk=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    // v1.4.1:人设解码上限 511B(P_VAL 512),URL 编码最坏 3 倍 → 单字段 ~1,533B;body 2,047B 内截断,
    // form_get 按字段边界解析,截掉的字段按「无该字段」处理(留空=保持原值/默认),不产生半残写入。
    // 池在 prov_start 分配,免压 httpd 4KB 栈;配网结束即还堆。
    if (!s_body) return httpd_resp_send_500(r);
    char *body = s_body, *v = s_v;   // h_save:正文与小缓冲
    int n = 0, cap = P_BODY - 1;
    while (n < cap) {
        int k = httpd_req_recv(r, body + n, cap - n);
        if (k <= 0) break;
        n += k;
    }
    body[n] = 0;
    // v1.7:body 撞 P_BODY 上限且仍有剩余=截断;截断点之后的字段收不到,mem 值可能只收到半截,
    // 保守起见截断时凡见到 mem= 一律跳过写回保旧值(宁漏存不半残)。
    bool body_trunc = false;
    if (n >= cap - 1) { char eb; body_trunc = httpd_req_recv(r, &eb, 1) > 0; }
    // ssid 防线(2026-12-01 v1.1.2 半残案):ssid 空且无旧值=密码写了 WiFi 名没有的半残态,
    // 拒存不重启;ssid 空且有旧值=留空保持原值(只改 key/人设场景)。日志只打长度不打内容。
    {
        int sl = form_get(body, "ssid", v, P_VAL);
        ESP_LOGI(TAG, "save ssid_len=%d", sl > 0 ? sl : 0);
        bool blank = true;
        for (char *p = (sl > 0) ? v : ""; *p; p++) if (*p > ' ') { blank = false; break; }
        char old[64];
        bool have_old = prov_get("ssid", old, sizeof(old)) > 0 && old[0];
        if (sl > 0 && !blank) prov_put("ssid", v);
        else if (!have_old) {
            prov_del("ssid");
            ESP_LOGW(TAG, "save rejected: empty ssid & no previous");
            httpd_resp_set_status(r, "400 Bad Request");
            httpd_resp_set_type(r, "text/plain; charset=utf-8");
            return httpd_resp_sendstr(r, "Wi-Fi 名不能为空,请从列表选择或手填后重试");
        }   // else: 留空+有旧 ssid → 保持原值,继续存其余字段
    }
    {   // item123:WiFi 密码写侧防线——非空必须 >=8 位可见字符,坏值拒存整页(防半残凭据锁死 STA)
        if (form_get(body, "pass", v, P_VAL) > 0) {
            if (pass_writable(v)) prov_put("pass", v);
            else {
                ESP_LOGW(TAG, "save rejected: bad wifi pass len=%u", (unsigned)strlen(v));
                httpd_resp_set_status(r, "400 Bad Request");
                httpd_resp_set_type(r, "text/plain; charset=utf-8");
                return httpd_resp_sendstr(r, "Wi-Fi 密码至少 8 位,且不能含控制字符,请检查后重试");
            }
        }
    }
    if (form_get(body, "key",  v, P_VAL) > 0) save_key("dkey", v);
    if (form_get(body, "qkey", v, P_VAL) > 0) save_key("qkey", v);    // 2026-11-25 qwen realtime
    if (form_get(body, "mbkey", v, P_VAL) > 0) save_key("mbkey", v);  // item90 面壁
    if (form_get(body, "snkey", v, P_VAL) > 0) save_key("snkey", v);  // item90 商汤
    // MiMo TTS 测试版(item74):网页留空沿用「保持原值」惯例;重填即覆盖(item88 删 clear 勾选)。
    if (form_get(body, "mkey", v, P_VAL) > 0) {
        save_key("mkey", v);
    }
    // SiliconFlow(item75):同 mkey 语义,留空保持,重填覆盖。
    if (form_get(body, "skey", v, P_VAL) > 0) {
        save_key("skey", v);
    }
    // magpie 网关(item80):三键同语义,留空保持,重填覆盖。key/url/model 不要求 sk- 形状。
    {
        if (form_get(body, "mgw_url", v, P_VAL) > 0) prov_put("mgw_url", v);
        if (form_get(body, "mgw_key", v, P_VAL) > 0) prov_put("mgw_key", v);
        if (form_get(body, "mgw_model", v, P_VAL) > 0) prov_put("mgw_model", v);
        // v1.8:ASR/TTS 独立模型键(空=保持原值,与 mgw_model 同语义)
        if (form_get(body, "mgw_asr_model", v, P_VAL) > 0) prov_put("mgw_asr_model", v);
        if (form_get(body, "mgw_tts_model", v, P_VAL) > 0) prov_put("mgw_tts_model", v);
        if (form_get(body, "mgw_tts_voice", v, P_VAL) > 0) prov_put("mgw_tts_voice", v);
    }
    // MiMo 音色(item84):空=删键回落冰糖;非空限 冰糖/茉莉 白名单
    if (form_get(body, "mvoice", v, P_VAL) >= 0) {
        if (!*v) { prov_del("mvoice"); ESP_LOGI(TAG, "mvoice -> default 冰糖"); }
        else if (mimo_voice_valid(v)) { prov_put("mvoice", v); ESP_LOGI(TAG, "mvoice=%s", v); }
        else ESP_LOGW(TAG, "mvoice rejected (not 冰糖/茉莉)");
    }
    // LAN 泵流暗桩(2026-11-26 吞吐案):pump=<IP> 注入则会话键改测局域网裸 TCP 吞吐;空值清桩
    if (strstr(body, "pump=")) {
        if (form_get(body, "pump", v, P_VAL) > 0) { prov_put("pump", v); ESP_LOGI(TAG, "pump=%s", v); }
        else { prov_del("pump"); ESP_LOGI(TAG, "pump cleared"); }
    }
    // strm 不再由网页处理:入口已隐藏(2026-11-30),保留 NVS 原值,仅首次无键默认关。
    { char sv[8]; if (prov_get("strm", sv, sizeof(sv)) <= 0) prov_put("strm", "0"); }
    // v1.4 勾选框组(checkbox 不勾不提交,form_get 按字段边界判):news/persona_on
    prov_put("news", form_get(body, "news", v, P_VAL) >= 0 ? "1" : "0");
    // TTS 下拉(item84):1=mimo 0=关;Qwen 全家桶强制开(用 Qwen 默认音色)
    {
        bool is_q = (form_get(body, "linkmode", v, P_VAL) > 0) ? !strcmp(v, "qwen")
                                                              : prov_linkmode() == 2;
        int t = form_get(body, "tts", v, P_VAL);
        // v1.8:保留 '2'=magpie 测试链;'1'=mimo;'0'/其它=关
        prov_put("tts", is_q ? "1" : (t >= 0 && v[0] == '2') ? "2" : (t >= 0 && v[0] == '1') ? "1" : "0");
    }
    bool persona_on = form_get(body, "persona_on", v, P_VAL) >= 0;
    prov_put("persona_on", persona_on ? "1" : "0");
    if (!persona_on) prov_del("persona");   // 关=用内置默认,清掉自定义免下次打开误用
    // news_int(分钟):数字输入,空=删键回落 120;范围钳制在读取侧(prov_news_int_min)
    if (form_get(body, "news_int", v, P_VAL) >= 0) {
        char *t = v;
        while (*t == ' ' || *t == '\t') t++;
        if (!*t) { prov_del("news_int"); ESP_LOGI(TAG, "news_int -> default 120"); }
        else {
            bool digits = true;
            for (char *p = t; *p; p++) if (*p < '0' || *p > '9') { digits = false; break; }
            if (digits) { prov_put("news_int", t); ESP_LOGI(TAG, "news_int=%s", t); }
            else ESP_LOGW(TAG, "news_int rejected non-digit");
        }
    }
    // news_prompt(自定义播报提示词):v1.4.2 起 textarea 预填默认全文,未改动保存=删键回落默认
    // (同 persona same_as_def 判);用户改过才存 custom,走 v1.4 前缀+约束段拼接。
    if (form_get(body, "news_prompt", v, P_VAL) >= 0) {
        char *t = v;
        while (*t == ' ' || *t == '\t' || *t == '\r' || *t == '\n') t++;
        size_t len = strlen(t);
        while (len > 0 && (t[len - 1] == ' ' || t[len - 1] == '\t' || t[len - 1] == '\r' || t[len - 1] == '\n')) t[--len] = 0;
        extern const char *ds_news_prompt(void);
        const char *def = ds_news_prompt();
        bool same_as_def = t[0] && def && !strcmp(t, def);
        if (!t[0] || same_as_def) { prov_del("news_prompt"); ESP_LOGI(TAG, "news_prompt %s(default)", t[0] ? "== default" : "cleared"); }
        else if (len > 500) { t[500] = 0; prov_put("news_prompt", t); ESP_LOGI(TAG, "news_prompt saved 500B(trunc)"); }
        else { prov_put("news_prompt", t); ESP_LOGI(TAG, "news_prompt saved %uB", (unsigned)len); }
    }
    // item84 顶层二选一 + ASR/LLM 分步选路
    bool is_qwen = false;
    if (form_get(body, "linkmode", v, P_VAL) > 0) {
        if (!strcmp(v, "qwen")) { prov_put("linkmode", "qwen"); is_qwen = true; }
        else if (!strcmp(v, "xz")) { prov_put("linkmode", "xz"); }
        else if (!strcmp(v, "split") || !strcmp(v, "ds")) { prov_put("linkmode", "split"); }
    } else is_qwen = prov_linkmode() == 2;
    if (!is_qwen) {
        if (form_get(body, "aprov", v, P_VAL) > 0 &&
            (!strcmp(v, "sf") || !strcmp(v, "ds") || !strcmp(v, "mg"))) prov_put("aprov", v);   // v1.8:+mg
        if (form_get(body, "lprov", v, P_VAL) > 0 &&
            (!strcmp(v, "sf") || !strcmp(v, "mb") || !strcmp(v, "sn") || !strcmp(v, "ds") || !strcmp(v, "lan")))
            prov_put("lprov", v);
    }
    // item96 人设:选内置 A/B,或四段自定义(背景/性格/口癖/规矩)
    // item97 修:只要选过合法 pa,就视为启用(勾选框不再能默默否决)→ 强制 persona_on=1。
    // 注意顺序:persona_on 的勾选框写点在本块之前,这里覆盖,保证最终为 1。
    if (form_get(body, "pa", v, P_VAL) > 0) {
        if (!strcmp(v, "a") || !strcmp(v, "b")) {
            prov_put("persona_sel", v);
            prov_put("persona_on", "1");
            ESP_LOGI(TAG, "persona sel=%s on=1", v);
        } else if (!strcmp(v, "custom")) {
            prov_put("persona_sel", "custom");
            prov_put("persona_on", "1");
            static const struct { const char *form, *key; size_t cap; } pf[] = {
                {"pbg", "p_bg", 360}, {"ptr", "p_tr", 750}, {"phb", "p_hb", 750}, {"pru", "p_ru", 600},
            };
            for (size_t i = 0; i < sizeof(pf) / sizeof(pf[0]); i++) {
                if (form_get(body, pf[i].form, v, P_VAL) < 0) continue;
                char *t = v;
                while (*t == ' ' || *t == '\t' || *t == '\r' || *t == '\n') t++;
                size_t len = strlen(t);
                while (len > 0 && (t[len - 1] == ' ' || t[len - 1] == '\t' || t[len - 1] == '\r' || t[len - 1] == '\n')) t[--len] = 0;
                if (!t[0]) { prov_del(pf[i].key); continue; }
                if (len > pf[i].cap) { t[pf[i].cap] = 0; len = pf[i].cap; }
                prov_put(pf[i].key, t);
            }
            prov_del("persona");   // 旧单段不再用,防新旧混淆
            ESP_LOGI(TAG, "persona sel=custom on=1 saved");
        }
    }
    // v1.7 记忆:mem textarea 整体写回 mem 键;独立 MEM_CAP 解码(P_VAL=832 装不下 1.5KB 中文)。
    // memok=0(回显截断)或 body 截断且含 mem= 时跳过,防半截覆盖。
    {   char mok[8] = "";
        bool mem_trunc = form_get(body, "memok", mok, sizeof(mok)) > 0 && mok[0] == '0';
        if (!mem_trunc && !body_trunc && form_get(body, "mem", s_mem, MEM_CAP) >= 0) {
            mem_replace(s_mem);
            ESP_LOGI(TAG, "mem saved %uB", (unsigned)strlen(s_mem));
        } else if (mem_trunc) ESP_LOGW(TAG, "mem skipped: display truncated");
        else if (body_trunc && strstr(body, "mem=")) ESP_LOGW(TAG, "mem skipped: body truncated");
    }
    prov_put("prov_done", "1");   // item95:配网完成标记,配网页首次提示据此永不再显示
    ESP_LOGI(TAG, "saved, rebooting");
    httpd_resp_send_chunk(r, "OK,重启中…", HTTPD_RESP_USE_STRLEN);
    httpd_resp_send_chunk(r, NULL, 0);   // chunked 终结符,flush 后再重启免截断
    vTaskDelay(pdMS_TO_TICKS(800));
    esp_restart();
    return ESP_OK;
}

// 小智解绑(2026-12-09):清 xzv 命名空间(cloud 凭据+UUID),重启后按 OK 重新出绑定码。
// 隐藏端点:不配界面入口,开发者手开 /xzbreset 即可;只清 xzv,不动 prov(WiFi/key/音量)。
static esp_err_t h_xzbreset(httpd_req_t *r) {
    nvs_handle_t h;
    esp_err_t e = nvs_open("xzv", NVS_READWRITE, &h);
    if (e == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    esp_err_t e2 = nvs_open("xiaozhi", NVS_READWRITE, &h);
    if (e2 == ESP_OK) {
        nvs_erase_key(h, "uuid");
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGW(TAG, "xzbreset: xzv erased rc=%d uuid rc=%d", (int)e, (int)e2);
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_sendstr(r, "<meta charset=utf-8><body style='background:#181820;color:#eee;font-family:sans-serif;padding:2em'>"
        "<h2>小智绑定已清除</h2><p>设备回待机屏后,按住 OK 键开会话,屏上会出现 6 位绑定码,"
        "用 xiaozhi.me 重新绑定即可。</p><p><a href='/' style='color:#7af'>返回配置页</a></p></body>");
    return ESP_OK;
}

// ── 附近 Wi-Fi(网页下拉用):预扫一次入缓存,/scan 再按需重扫 ──
// 依据 Docs/调研-WiFi名下拉选择可行性与做法-2026-11-23.md:
// 驻留压到 active.max=120ms、home 30ms 缩短断流;取记录即释放驱动侧列表内存。
static volatile bool s_scan_done;
static void on_scan_done(void *a, esp_event_base_t b, int32_t id, void *d) {
    (void)a; (void)b; (void)id; (void)d; s_scan_done = true;
}
static bool scan_fill(void) {
    if (!s_ap_rec) return false;
    s_ap_n = 0;   // 失败清零,免旧缓存冒充新结果
    static bool scan_ev_reg;
    if (!scan_ev_reg) {
        scan_ev_reg = esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE,
                                                        on_scan_done, NULL, NULL) == ESP_OK;
    }
    wifi_scan_config_t c = { .show_hidden = false, .scan_type = WIFI_SCAN_TYPE_ACTIVE };
    c.scan_time.active.min = 0;
    c.scan_time.active.max = 120;
    c.home_chan_dwell_time = 30;
    s_scan_done = false;
    esp_err_t e = esp_wifi_scan_start(&c, false);   // 非阻塞:阻塞版在按键任务里可超看门狗
    if (e == ESP_ERR_WIFI_STATE) {
        // r40:STA 重连风暴(init↔auth)中 WiFi 状态机拒扫;仅未关联时断开重试一次(已连不动,保 LAN)
        wifi_ap_record_t ai;
        if (esp_wifi_sta_get_ap_info(&ai) != ESP_OK) {
            ESP_LOGW(TAG, "scan state-busy, disconnect+retry");
            esp_wifi_disconnect();
            vTaskDelay(pdMS_TO_TICKS(200));
            s_scan_done = false;
            e = esp_wifi_scan_start(&c, false);
        }
    }
    if (e != ESP_OK) { ESP_LOGW(TAG, "scan start %s(%d)", esp_err_to_name(e), e); return false; }
    // 等 WIFI_EVENT_SCAN_DONE(get_ap_num 在扫完前返回值不可信),期间条件喂狗;上限 15s
    for (int i = 0; i < 150 && !s_scan_done; i++) {
        if (esp_task_wdt_status(NULL) == ESP_OK) esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!s_scan_done) { ESP_LOGW(TAG, "scan done timeout"); esp_wifi_scan_stop(); return false; }
    uint16_t n = AP_CACHE_N;
    e = esp_wifi_scan_get_ap_records(&n, s_ap_rec);
    if (e != ESP_OK) { ESP_LOGW(TAG, "scan get %s", esp_err_to_name(e)); return false; }   // 必须取走,否则驱动那块钱不还
    s_ap_n = n;
    ESP_LOGI(TAG, "scan %u ap", (unsigned)s_ap_n);
    return true;
}

static esp_err_t h_scan(httpd_req_t *r) {
    if (ds_state() != DS_IDLE) {                   // 对话中不扫:免打断 chat/TTS(约定 409)
        httpd_resp_set_status(r, "409 Conflict");
        httpd_resp_set_type(r, "text/plain");
        return httpd_resp_sendstr(r, "busy");
    }
    if (!s_out || !s_ap_rec) return httpd_resp_send_500(r);
    // 2026-12-01 v1.1.4 AP 首连案:页面 loadCache 自动 fetch /scan,旧码每次进页都全扫——
    // APSTA+活跃 scan 让 AP 离家频道,手机关联即被踢(「反复无法加入」)。
    // 改:默认回缓存(prov_start 已预扫);仅 ?fresh=1 或缓存空才真扫。
    char q[24] = "";
    httpd_req_get_url_query_str(r, q, sizeof(q));
    bool fresh = strstr(q, "fresh=1") != NULL;
    bool ok;
    if (!s_is_lan) {
        // r46:AP 模式绝不再切 APSTA——一次补扫就把 STA 侧内存(~20KB)钉死,页面发不出。
        // 只给 prov_start 预扫缓存;缓存空就回空,页面提示手填。
        ok = (s_ap_n > 0);
    } else {
        ok = (!fresh && s_ap_n > 0) ? true : scan_fill();   // LAN:STA 在,直接扫
    }
    char *out = s_out;
    int off = snprintf(out, P_JSON, "{\"scanned\":%s,\"aps\":[", ok ? "true" : "false");
    for (int i = 0; i < (int)s_ap_n && off < (int)P_JSON - 64; i++) {
        if (i) out[off++] = ',';
        off += snprintf(out + off, P_JSON - off, "{\"s\":\"");
        for (const char *p = (const char *)s_ap_rec[i].ssid; *p && off < (int)P_JSON - 32; p++) {
            unsigned char ch = (unsigned char)*p;
            if (ch == '"' || ch == '\\') { out[off++] = '\\'; out[off++] = (char)ch; }
            else if (ch < 0x20) out[off++] = ' ';   // 控制字符换空格,免坏 JSON
            else out[off++] = (char)ch;             // 中文 SSID 原样字节(浏览器按 UTF-8 显示)
        }
        off += snprintf(out + off, P_JSON - off, "\",\"r\":%d}", (int)s_ap_rec[i].rssi);
    }
    off += snprintf(out + off, P_JSON - off, "]}");
    httpd_resp_set_type(r, "application/json");
    return httpd_resp_send(r, out, off);
}

// ── r43 三步配网:captive portal DNS + /wifi 只连 WiFi + 得 IP 自动切 LAN 码 ──
// AP 模式专用:任何 A 查询回 192.168.4.1,配合 httpd "/*" 302,手机连热点即弹配置页。
// 顺带做「等 IP 30s 超时」看门狗(本任务每 200ms 一拍)。
static void prov_screen(bool lan);   // 前向:prov_on_sta_ip 建 LAN 页用

static void dns_stop(void) {
    if (!s_dns_task) return;
    s_dns_stop = true;
    for (int i = 0; i < 50 && s_dns_task; i++) vTaskDelay(pdMS_TO_TICKS(20));
    if (s_dns_task) { vTaskDelete(s_dns_task); s_dns_task = NULL; }
    ESP_LOGI(TAG, "portal stop(dns)");
}

static void dns_task(void *arg) {
    (void)arg;
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) { ESP_LOGW(TAG, "portal dns socket fail"); s_dns_task = NULL; vTaskDelete(NULL); return; }
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET; a.sin_port = htons(53); a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        ESP_LOGW(TAG, "portal dns bind fail");
        close(fd);
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ESP_LOGI(TAG, "portal dns up");
    uint8_t q[512], rsp[600];
    while (!s_dns_stop) {
        if (s_wait_ip && esp_timer_get_time() - s_wait_t0 > 30000000LL) {   // 30s 无 IP:屏上给失败提示,留在 AP 页可重试
            s_wait_ip = false;
            ESP_LOGW(TAG, "sta connect timeout ssid=%s", s_wait_ssid);
            esp_wifi_set_mode(WIFI_MODE_AP);   // r44:连接失败回 AP-only 省内存,页面可重试
            if (s_wait_lab && bsp_lvgl_lock(200)) {
                lv_label_set_text(s_wait_lab, "连接失败,请检查 WiFi 名/密码后重试");
                bsp_lvgl_unlock();
            }
        }
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(fd, q, sizeof(q), 0, (struct sockaddr *)&from, &fl);
        if (n < 12 || (q[2] & 0x80)) continue;        // 太短/响应包忽略
        int i = 12;
        while (i < n && q[i]) i += (int)q[i] + 1;
        i++;
        if (i + 4 > n) continue;                       // 问题段不完整
        if (i + 4 + 16 > (int)sizeof(rsp)) continue;
        memcpy(rsp, q, (size_t)i + 4);
        rsp[2] = 0x81; rsp[3] = 0x80;                  // QR=1 RD RA
        rsp[6] = 0; rsp[7] = 1;                        // ANCOUNT=1
        rsp[8] = rsp[9] = rsp[10] = rsp[11] = 0;
        int o = i + 4;
        rsp[o++] = 0xC0; rsp[o++] = 0x0C;              // 指向问题名
        rsp[o++] = 0; rsp[o++] = 1;                    // A
        rsp[o++] = 0; rsp[o++] = 1;                    // IN
        rsp[o++] = 0; rsp[o++] = 0; rsp[o++] = 0; rsp[o++] = 60;
        rsp[o++] = 0; rsp[o++] = 4;
        rsp[o++] = 192; rsp[o++] = 168; rsp[o++] = 4; rsp[o++] = 1;
        sendto(fd, rsp, o, 0, (struct sockaddr *)&from, fl);
    }
    close(fd);
    ESP_LOGI(TAG, "portal dns exit");
    s_dns_task = NULL;
    vTaskDelete(NULL);
}

// 未知路径/捕获探测(connectivitycheck 等):302 回配置页,系统据此弹「需登录」页
static esp_err_t h_portal(httpd_req_t *r) {
    httpd_resp_set_status(r, "302 Found");
    httpd_resp_set_hdr(r, "Location", "http://192.168.4.1/");
    httpd_resp_set_type(r, "text/plain");
    return httpd_resp_sendstr(r, "go to http://192.168.4.1/");
}

// 只连 WiFi:写 NVS 后即时切 STA,不重启;成功后屏自动换 LAN 码(见 prov_on_sta_ip)
static esp_err_t h_wifi(httpd_req_t *r) {
    ESP_LOGI(TAG, "wifi-only req");   // r47:确认请求到达(form 提交路径)
    if (!s_on || s_is_lan) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "仅首次配网可用");
    if (!s_body) return httpd_resp_send_500(r);
    char *body = s_body;
    int n = 0, cap = P_BODY - 1;
    while (n < cap) {
        int k = httpd_req_recv(r, body + n, cap - n);
        if (k <= 0) break;
        n += k;
    }
    body[n] = 0;
    char ssid[64] = "", pass[64] = "";
    int sl = form_get(body, "ssid", ssid, sizeof(ssid));
    int pl = form_get(body, "pass", pass, sizeof(pass));
    if (sl <= 0 || !ssid[0]) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "WiFi 名不能为空");
    for (const char *c = ssid; *c; c++)                    // item123:ssid 控制符同拒
        if ((unsigned char)*c < 0x20 || (unsigned char)*c >= 0x7F)
            return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "WiFi 名含非法字符");
    prov_put("ssid", ssid);
    if (pl > 0 && !pass_writable(pass))                     // item123:非空密码 <8 位/控制符拒存
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "Wi-Fi 密码至少 8 位,且不能含控制字符");
    if (pl >= 0) prov_put("pass", pass);                    // pl==0 空密码=开放网络语义不变
    ESP_LOGI(TAG, "wifi-only save ssid=%s passlen=%d", ssid, pl > 0 ? pl : 0);   // 只打长度,不打密码
    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password));
    // r44:配网期是 AP-only,连接时临时回 APSTA(页面要接着发);得 IP 后 prov_on_sta_ip 切 STA-only
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    esp_wifi_connect();                                 // 失败不自动风暴:on_wifi_disc 在 prov_active 期被抑制
    s_wait_ip = true; s_wait_t0 = esp_timer_get_time();
    strlcpy(s_wait_ssid, ssid, sizeof(s_wait_ssid));
    if (s_wait_lab && bsp_lvgl_lock(200)) {
        char t[64];
        snprintf(t, sizeof(t), "正在连接 %.32s…请稍候", ssid);
        lv_label_set_text(s_wait_lab, t);
        bsp_lvgl_unlock();
    }
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    return httpd_resp_sendstr(r,
        "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
        "<body style='font-family:sans-serif;background:#111;color:#eee;padding:18px;line-height:1.7'>"
        "<h3 style='color:#FACC15;margin-top:24px'>正在连接 WiFi…</h3>"
        "<p>成功后设备屏幕会出现新二维码。<br>请把手机 WiFi 切回家里的网络,再扫屏上二维码继续填 key。</p>"
        "<p style='color:#999'>连接失败可回来改密码重试。</p>"
        "<p><a style='color:#7dd3fc' href='/'>返回</a></p></body>");
}

// demo_stream 的 GOT_IP 回调转进来:配网等待态 → 切 LAN 码屏 + 停 AP/DNS
void prov_on_sta_ip(const char *ip) {
    if (!s_on || !s_wait_ip || !ip || !ip[0]) return;
    s_wait_ip = false;
    s_is_lan = true;
    snprintf(s_lan_ip, sizeof(s_lan_ip), "%s", ip);
    ESP_LOGI(TAG, "sta got ip=%s -> lan screen, portal stop", s_lan_ip);
    dns_stop();
    esp_wifi_set_mode(WIFI_MODE_STA);   // 停 AP:手机自动退回家里网络;httpd 仍 0.0.0.0,STA IP 可访问
    esp_wifi_connect();                 // 模式切换若断链则立即重连(已连时返回 ERR_WIFI_CONN,无害)
    if (bsp_lvgl_lock(500)) {
        lv_obj_t *old = s_scr;
        s_scr = NULL; s_qr = NULL; s_wait_lab = NULL;
        prov_screen(true);
        lv_screen_load(s_scr);
        if (old) lv_obj_delete(old);
        lv_obj_invalidate(s_scr);
        bsp_lvgl_unlock();
    }
}

static lv_obj_t *mk_label(lv_obj_t *par, const char *t, int x, int y) {
    extern const lv_font_t yumenBold17;
    lv_obj_t *l = lv_label_create(par);
    lv_obj_set_style_text_font(l, &yumenBold17, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(0x111111), 0);
    lv_label_set_text(l, t);
    lv_obj_set_pos(l, x, y);
    return l;
}

static void prov_screen(bool lan) {
    extern const lv_font_t yumenBold17;
    s_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_pad_all(s_scr, 0, 0);
    lv_obj_set_style_border_width(s_scr, 0, 0);

    if (lan) {
        // item93 LAN 配网页(2026-12-03):STA 已有 IP,httpd 0.0.0.0:80 同页复用;
        // 屏显一个动态二维码 http://<sta-ip>(80 端口免写)。item95:底部小字行删除——
        // montserrat_14 无中文字形全变方框,开发者定不显示 IP。
        char url[32];
        snprintf(url, sizeof(url), "http://%s", s_lan_ip);
        s_qr = lv_qrcode_create(s_scr);
        lv_qrcode_set_size(s_qr, 200);
        lv_qrcode_set_quiet_zone(s_qr, true);
        lv_qrcode_set_data(s_qr, url);
        lv_obj_set_pos(s_qr, (240 - 200) / 2, 48);
        // v1.8:码下方注释——同 WiFi 任意设备可开设定页(动态 sta-ip)
        char note[48];
        snprintf(note, sizeof(note), "同WiFi访问设定页 http://%s/", s_lan_ip);
        lv_obj_t *nl = mk_label(s_scr, note, 8, 254);
        lv_obj_set_width(nl, 224);
        lv_label_set_long_mode(nl, LV_LABEL_LONG_WRAP);
        return;
    }

    // item123 二维码改版:弃用 RGB565 静态位图(峰值 61KB 堆,预算闸把码压到 66px 扫不了),
    // 改 lv_qrcode 1bpp 画布(120px≈1.8KB/个,两码合计 ~3KB)——堆底线问题连根消失,码可以放大。
    // JOIN=WIFI 加网串(开放网络 nopass),PAGE=http://192.168.4.1 仅兜底
    // (连上 WiFi 后 captive portal 自动弹页,正常路径用不到 PAGE 码)。
    char join[48], page[24];
    snprintf(join, sizeof(join), "WIFI:T:nopass;S:%s;;", PROV_SSID);
    snprintf(page, sizeof(page), "http://192.168.4.1");
    ESP_LOGI(TAG, "ap qr data: %.40s / %.23s", join, page);

    mk_label(s_scr, "① 连 Wi-Fi: AI Passport", 16, 14);
    lv_obj_t *qj = lv_qrcode_create(s_scr);
    lv_qrcode_set_size(qj, 120);
    lv_qrcode_set_quiet_zone(qj, true);
    lv_qrcode_set_data(qj, join);
    lv_obj_set_pos(qj, 60, 36);                 // (240-120)/2 居中

    lv_obj_t *qp = lv_qrcode_create(s_scr);
    lv_qrcode_set_size(qp, 92);
    lv_qrcode_set_quiet_zone(qp, true);
    lv_qrcode_set_data(qp, page);
    lv_obj_set_pos(qp, 146, 168);                // 右上,右缘贴屏;左缘让开说明文字
    mk_label(s_scr, "② 没自动跳转?", 16, 184);
    mk_label(s_scr, "扫码开 192.168.4.1", 16, 266);   // v1.8:移到码下方,不再压码

    // r43:连接等待/失败文案复用(connect 成功后整屏换 LAN 码);放底部
    s_wait_lab = mk_label(s_scr, "填 WiFi 后点「连接 WiFi」", 16, 292);
    lv_obj_set_width(s_wait_lab, 224);
    lv_label_set_long_mode(s_wait_lab, LV_LABEL_LONG_WRAP);
    (void)yumenBold17;
}

void prov_start(void) {
    if (s_on) return;
    xz_close();             // 小智/qwen 会话在途先收(异步,下行循环 xz_busy 等拆完)——不堵则堆被 mic/opus 缓冲占死,httpd 起不来(2026-12-09 实证 free=5852)
    qw_close();
    s_on = true;            // 先置位:stream_task 自检/新闻见 prov_active 即让路,堵住启动竞态
    s_is_lan = false;       // 进入时未知;AP 分支保持 false,LAN 分支置 true
    s_wait_ip = false; s_wait_lab = NULL;
    int waited = 0;
    for (;;) {
        unsigned free8 = (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT);
        unsigned maxblk = (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
        bool cloud_busy = demo_stream_selftest_busy() || ds_state() != DS_IDLE || qw_busy() || xz_busy();
        bool heap_risk = free8 < PROV_START_MIN_FREE || maxblk < PROV_START_MIN_MAXBLK;
        if (!cloud_busy && !heap_risk) break;
        if (!waited)
            ESP_LOGW(TAG, "prov start defer: cloud=%d(st=%d ds=%d qw=%d xz=%d) free=%u maxblk=%u",
                     (int)cloud_busy, (int)demo_stream_selftest_busy(), (int)ds_state(), (int)qw_busy(), (int)xz_busy(),
                     free8, maxblk);
        if (waited >= PROV_START_WAIT_MS) {
            ESP_LOGE(TAG, "prov start abort: cloud/heap busy after %dms free=%u maxblk=%u(需>=%u/%u)",
                     PROV_START_WAIT_MS, free8, maxblk, PROV_START_MIN_FREE, PROV_START_MIN_MAXBLK);
            s_on = false;
            return;
        }
        if (esp_task_wdt_status(NULL) == ESP_OK) esp_task_wdt_reset();   // demo_input 未订阅 TWDT,裸 reset 只刷错误
        vTaskDelay(pdMS_TO_TICKS(100));
        waited += 100;
    }
    if (waited) ESP_LOGI(TAG, "prov start ready after %dms free=%u", waited,
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    // item123 堆底线(2026-12-06 heap=1404 案):手机连 AP 后驱动+httpd 会话再吃 ~13KB,
    // 配网页各件(s_pool/QR/LVGL/httpd/DNS)必须在进屏前就给它留够。
    if (!s_pool) {          // 配网期一次性池,配网结束/重启即还堆(常态 0B .bss)
        size_t need = P_BODY + P_VAL + P_JSON + AP_CACHE_N * sizeof(wifi_ap_record_t) + MEM_CAP;
        s_pool = malloc(need);
        if (!s_pool) {      // v1.4.1 开发者批:失败 500ms 后重试一次(碎片/瞬时占用常可恢复);仍败由 h_root 低内存页兜底
            ESP_LOGW(TAG, "pool alloc fail need=%u free=%u, retry in 500ms",
                     (unsigned)need, (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
            vTaskDelay(pdMS_TO_TICKS(500));
            s_pool = malloc(need);
            if (!s_pool) ESP_LOGW(TAG, "pool alloc retry fail free=%u maxblk=%u",
                                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        }
        if (s_pool) {
            s_body = s_pool;
            s_v    = s_body + P_BODY;
            s_out  = s_v + P_VAL;
            s_ap_rec = (wifi_ap_record_t *)(s_out + P_JSON);
            s_mem   = (char *)(s_ap_rec + AP_CACHE_N);
            ESP_LOGI(TAG, "pool ok %uB free=%u maxblk=%u", (unsigned)need,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        }
    }
    // item93(2026-12-03 设计决定):STA 已拿到 IP → LAN 配网页——不切 AP 热点、不停外网,
    // httpd 本就绑 0.0.0.0:80,局域网手机直连;屏显 http://<sta-ip> 二维码。
    // 未连 WiFi 维持原 AP 配网流程,页面/保存/NVS 全复用,此处只分流 WiFi 侧动作。
    bool lan = false;
    {
        // r40 修:只看 IP 非零不够——断开后 netif 残留旧 DHCP IP,wifi=0 仍误判 lan
        // → 跳过建 AP,「AI Passport」热点不广播(断网按齿轮进不去案)。必须 STA 真关联。
        wifi_ap_record_t ap_info;
        bool wifi_conn = esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK;
        esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        esp_netif_ip_info_t ip = {0};
        bool ip_ok = sta && esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.ip.addr;
        if (wifi_conn && ip_ok) {
            char essid[33] = {0};
            memcpy(essid, ap_info.ssid, 32);
            snprintf(s_lan_ip, sizeof(s_lan_ip), IPSTR, IP2STR(&ip.ip));
            lan = true;
            ESP_LOGI(TAG, "lan sta ip=%s ssid=%s", s_lan_ip, essid);
        } else {
            ESP_LOGW(TAG, "lan check fail wifi_conn=%d sta=%s ip=" IPSTR,
                     (int)wifi_conn, sta ? "ok" : "null", IP2STR(&ip.ip));
        }
    }
    if (lan) {
        ESP_LOGI(TAG, "lan mode sta ip=%s url=http://%s/", s_lan_ip, s_lan_ip);
        if (ds_state() == DS_IDLE) scan_fill();      // 页面 SSID 下拉缓存,与 AP 路径同预扫
    } else {
        // 2026-11-23 铁证:此前从未建 AP 的 netif,故 AP 起不来、无 DHCP、192.168.4.1 不存在,
        // 手机连上拿不到地址,②码自然打不开页。APSTA 模式下 STA netif 由 wifi_start 建,AP 须在这里另建。
        esp_wifi_disconnect();   // r40:断 STA 重连风暴(密码错 init↔auth 循环),否则 scan_fill 全 ESP_ERR_WIFI_STATE
        demo_radio_network_prepare();          // netif 栈先就绪,建 AP netif 才有依赖
        if (!esp_netif_get_handle_from_ifkey("WIFI_AP_DEF")) {
            if (!esp_netif_create_default_wifi_ap()) { ESP_LOGW(TAG, "ap netif fail"); s_on = false; return; }
        }
        wifi_config_t ap = {0};
        memcpy(ap.ap.ssid, PROV_SSID, strlen(PROV_SSID));
        ap.ap.ssid_len = (uint8_t)strlen(PROV_SSID);
        ap.ap.max_connection = 4;
        ap.ap.authmode = WIFI_AUTH_OPEN;
        // 预扫:此刻仍带 STA 接口,断流不伤手机;对话中不扫。r46:AP-only 后没有 STA,补扫已删,这里必须尽力成功
        if (ds_state() == DS_IDLE) {
            scan_fill();
            ESP_LOGI(TAG, "pre-scan n=%u", (unsigned)s_ap_n);
        } else ESP_LOGI(TAG, "pre-scan skipped(ds busy)");
        // r44 紧急减负:配网期改 AP-only,释放 STA 侧内存(r43 实测配网期 heap 只剩 ~2KB,httpd 发不出页)。
        // AP-only 下 /scan?fresh=1 会带护栏临时回 APSTA 扫一次(r45 页面自动扫描);/wifi 连接时同样临时回 APSTA。
        esp_err_t e = esp_wifi_set_mode(WIFI_MODE_AP);
        if (e != ESP_OK) ESP_LOGW(TAG, "mode %s(%d)", esp_err_to_name(e), e);
        e = esp_wifi_set_config(WIFI_IF_AP, &ap);
        if (e != ESP_OK) ESP_LOGW(TAG, "ap cfg %s(%d)", esp_err_to_name(e), e);
        e = esp_wifi_start();                                  // 已起则幂等
        if (e != ESP_OK && e != ESP_ERR_WIFI_CONN) ESP_LOGW(TAG, "wifi start %s(%d)", esp_err_to_name(e), e);
        {   // 报出 AP 实况:没 IP 即证明手机连上也打不开页
            wifi_config_t rc = {0};
            if (esp_wifi_get_config(WIFI_IF_AP, &rc) == ESP_OK)
                ESP_LOGI(TAG, "ap cfg readback ssid=%.32s auth=%d", rc.ap.ssid, rc.ap.authmode);
            esp_netif_t *apn = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
            esp_netif_ip_info_t ip = {0};
            if (apn && esp_netif_get_ip_info(apn, &ip) == ESP_OK)
                ESP_LOGI(TAG, "ap up ssid=%s ip=" IPSTR " free=%u maxblk=%u", PROV_SSID, IP2STR(&ip.ip),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                         (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
            else ESP_LOGW(TAG, "ap up fail: no ap netif/ip");
        }
        // r43 captive portal:任意域名解析到本机 + "/*" 302,手机连热点即弹配置页
        // r44:按堆实况分级——heap 不足宁可放弃 captive portal,先保页面/AP 主功能
        unsigned free2 = (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT);
        unsigned maxb2 = (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
        if (!s_dns_task && free2 >= 10240 && maxb2 >= 6144) {
            s_dns_stop = false;
            if (xTaskCreate(dns_task, "provdns", 3072, NULL, 4, &s_dns_task) != pdPASS) {
                s_dns_task = NULL;
                ESP_LOGW(TAG, "portal dns start fail, captive portal degraded");
            }
        } else if (!s_dns_task) {
            ESP_LOGW(TAG, "portal dns skip: heap low free=%u maxblk=%u, 手输 192.168.4.1", free2, maxb2);
        }
    }
    s_is_lan = lan;

    if (!s_srv) {
        httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
        cfg.stack_size = 8192;   // v1.4.1:4096 实测溢出(串口 stack overflow in task httpd),h_root 分段
                                // 发送+转义循环+httpd 内部缓冲超 4KB;取 8192 留一倍余量,DRAM 代价 4KB
        cfg.max_uri_handlers = 8;
        cfg.uri_match_fn = httpd_uri_match_wildcard;   // r43:"/*" 兜底(无通配的 handler 仍精确匹配)
        cfg.lru_purge_enable = true;
        if (httpd_start(&s_srv, &cfg) == ESP_OK) {
            httpd_register_uri_handler(s_srv, &(httpd_uri_t){ .uri = "/", .method = HTTP_GET, .handler = h_root });
            httpd_register_uri_handler(s_srv, &(httpd_uri_t){ .uri = "/save", .method = HTTP_POST, .handler = h_save });
            httpd_register_uri_handler(s_srv, &(httpd_uri_t){ .uri = "/scan", .method = HTTP_GET, .handler = h_scan });
        httpd_register_uri_handler(s_srv, &(httpd_uri_t){ .uri = "/xzbreset", .method = HTTP_GET, .handler = h_xzbreset });
            httpd_register_uri_handler(s_srv, &(httpd_uri_t){ .uri = "/wifi", .method = HTTP_POST, .handler = h_wifi });
            httpd_register_uri_handler(s_srv, &(httpd_uri_t){ .uri = "/*", .method = HTTP_ANY, .handler = h_portal });
            ESP_LOGI(TAG, "httpd up free=%u maxblk=%u",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        } else ESP_LOGW(TAG, "httpd start fail");
    }
    if (bsp_lvgl_lock(500)) {
        s_prev_scr = lv_screen_active();
        demo_playback_page(true);          // 停立绘,同锁放行 LVGL 刷屏
        prov_screen(lan);
        lv_screen_load(s_scr);
        lv_obj_invalidate(s_scr);          // 强制全屏重画
        bsp_lvgl_unlock();
    }
    ESP_LOGI(TAG, "prov screen up lan=%d free=%u maxblk=%u", (int)lan,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

void prov_exit(void) {
    if (!s_on) return;
    s_wait_ip = false;
    s_wait_lab = NULL;
    dns_stop();
    s_on = false;
    free(s_pool);
    s_pool = s_body = s_v = s_out = s_mem = NULL;
    s_ap_rec = NULL; s_ap_n = 0;
    if (s_srv) { httpd_stop(s_srv); s_srv = NULL; }
    {   // r40/r44:配网期是 AP-only(STA 内存已释放),退出时恢复 STA 模式并重连(已连则幂等跳过)
        extern bool demo_stream_wifi_ok(void);
        if (!demo_stream_wifi_ok()) { esp_wifi_set_mode(WIFI_MODE_STA); esp_wifi_connect(); }
    }
    if (bsp_lvgl_lock(500)) {
        if (s_prev_scr) lv_screen_load(s_prev_scr);
        s_prev_scr = NULL;
        if (s_scr) { lv_obj_delete(s_scr); s_scr = NULL; s_qr = NULL; }
        demo_playback_page(false);
        bsp_lvgl_unlock();
    }
    demo_playback_restore();
}
