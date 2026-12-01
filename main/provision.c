// main/provision.c —— 齿轮入口配网(爵爷 2026-11-23 令,仿 whaletalk:扫二维码→手机填 Wi-Fi/DeepSeek key)
// 屏显两码:①连 AP「AI Passport」 ②开 http://192.168.4.1 填表;保存写 NVS 后重启。
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "demo_radio.h"
#include "deepseek.h"     // ds_state():对话中不扫(约定:对话中 /scan 返 409)
#include "esp_http_server.h"
#include "nvs.h"
#include "esp_log.h"
#include "lvgl.h"
#include "bsp_display.h"
#include "demo.h"
#include "pb_qr.h"

static const char *TAG = "prov";
#define PROV_SSID   "AI Passport"
#define PROV_NS     "prov"

static bool s_on;
static httpd_handle_t s_srv;
static lv_obj_t *s_scr;
static lv_obj_t *s_prev_scr;
static lv_obj_t *s_img[2];
static lv_image_dsc_t s_dsc[2];
static uint8_t *s_px[2];

// 配网期一次性池:body/v/JSON/AP 列表只在配网页活着时才占堆,常态归零还给 DS 的 TLS。
// 此前四者 9,128B 常驻 .bss;C3 无 PSRAM,静态与堆同一块 DRAM,自检 TLS 就缺这口。
#define P_BODY   4096
#define P_VAL    1024
#define P_JSON   1800
#define AP_CACHE_N 24
static char *s_pool, *s_body, *s_v, *s_out;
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

// 链路选择(2026-11-26:配网页选 DS/Qwen,重启后运行时互斥只 init 选中者):
// 1=仅 ds(默认) 2=仅 qwen 0=auto(qwen 有 key 优先)。键缺/未知按 ds——2026-11-27 定:默认 DS。
bool prov_stream_on(void) {
    char v[8];
    return prov_get("strm", v, sizeof(v)) > 0 && v[0] == '1';
}

int prov_linkmode(void) {
    char v[8] = "";
    if (prov_get("linkmode", v, sizeof(v)) <= 0) return 1;
    if (!strcmp(v, "qwen")) return 2;
    if (!strcmp(v, "auto")) return 0;
    return 1;
}

// 定时新闻播报(2026-12-02 爵爷令):勾选才启用,默认关;走 DeepSeek 链每 10 分钟一句。
bool prov_news_on(void) {
    char v[8];
    return prov_get("news", v, sizeof(v)) > 0 && v[0] == '1';
}

// 主界面第六图标(2026-12-02):与配网页 checkbox 同写 NVS "news",即时生效不需重启。
void prov_news_set(bool on) { prov_put("news", on ? "1" : "0"); }

// ── 音色下拉(2026-12-01):NVS dvoice/qvoice,空=回落编译默认(CONFIG_DEEPSEEK_VOICE/QW_VOICE)。
// DS 官方仅 stella/tide(api-docs.deepseek.com);Qwen=qwen-audio-3.1-realtime 系统音色,
// 收百炼 3.1 TTS 中文系音色(英文-only 与小语种音色略,设备中文场景用不上)。
static const char DS_VOICE_SPEC[] =
    "|默认(stella);stella|海星·女声;tide|暗潮·男声";
// 前 10 项=精选(爵爷 2026-12-01 定,男女 4:6),其余收 <optgroup label="更多音色">。
static const char QW_VOICE_SPEC[] =
    "|默认(longanqian);"
    "qiaoxiaojiao_v3.1|乔小娇;yunhuanhuan_v3.1|云欢欢;wenhuaiqing_v3.1|温怀清;"
    "xunanchuan_v3.1|许南川;anmingyuan_v3.1|安明远;longlaotie_v3.1|龙老铁;"
    "longnan_v3.1|龙楠;longze_v3.1|龙泽;libai_v3.1|李白;"
    "longanqian_v3.1|晴心·官方默认;longanlingxin_v3.1|龙安灵心;"
    "longanhuan_v3.1|龙安欢;longanfengyue_v3.1|龙安风悦;"
    "yuxiaoyun_v3.1|于小云;xiaxiaochen_v3.1|夏小晨;"
    "anxiaolan_v3.1|安小岚;xieshurou_v3.1|谢舒柔;baiqinglan_v3.1|白清岚;"
    "xuyuyuan_v3.1|许玉远;anruorou_v3.1|安若柔;wenhuaizhi_v3.1|闻怀之;"
    "xiaoxingzhi_v3.1|萧行之;guyunshu_v3.1|顾云舒;huozhuoshi_v3.1|霍拙石;yeqinghe_v3.1|叶清禾;"
    "xuxiaoqiao_v3.1|徐小俏;baianran_v3.1|白安然;"
    "xuyanchu_v3.1|许言初;yezhiqing_v3.1|叶知晴;andi_v3.1|安迪;"
    "anyuqing_v3.1|安语晴;linxiaoling_v3.1|林小灵;longfeifei_v3.1|龙菲菲;"
    "longjing_v3.1|龙婧;longqiang_v3.1|龙嫱;longyan_v3.1|龙颜;"
    "longxiaobai_v3.1|龙小白;longyue_v3.1|龙悦;longcheng_v3.1|龙橙;"
    "longshao_v3.1|龙邵;longshu_v3.1|龙书;"
    "longhao_v3.1|龙浩;longjin_v3.1|龙津;"
    "longshuo_v3.1|龙硕;longtian_v3.1|龙天;"
    "longxiaocheng_v3.1|龙小诚;longke_v3.1|龙可;loongbella_v3.1|Bella;"
    "longanyuanfei_v3.1|龙安元妃;longjielidou_v3.1|龙杰力豆;longanlingxi_v3.1|龙安灵希;"
    "longhuohuo_v3.1|龙火火;longyingtao_v3.1|龙应桃;longanya_v3.1|龙安雅;"
    "longwan_v3.1|龙婉;longxing_v3.1|龙星;longhua_v3.1|龙华;"
    "longhan_v3.1|龙寒;longanzhi_v3.1|龙安智;longzhe_v3.1|龙哲;"
    "longanyang_v3.1|龙安洋;longling_v3.1|龙铃;"
    "longniuniu_v3.1|龙牛牛;longshanshan_v3.1|龙闪闪;longpaopao_v3.1|龙泡泡;"
    "loongstella_v3.1|loongstella;longyuan_v3.1|龙媛;longmiao_v3.1|龙妙;"
    "longsanshu_v3.1|龙三叔;longanli_v3.1|龙安莉;longanwen_v3.1|龙安温;"
    "longanlang_v3.1|龙安朗;longxiaoxia_v3.1|龙小夏;longanchong_v3.1|龙安冲";
static char s_dopt[1024], s_qopt[6144];

// spec="value|label;..." → <option> 串;cur 为空选 value 空项,不在表内的现值兜底成首项防静默改音。
// featured>0:前 featured 项平铺,其余包 <optgroup label="更多音色">(optgroup 内 selected 照常回显)。
static int voice_opts(char *out, size_t cap, const char *spec, const char *cur, int featured) {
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
    int idx = 0; bool grouped = false;
    for (const char *p = spec; *p && VLEFT() > 16; ) {
        const char *e = strchr(p, ';'); if (!e) e = p + strlen(p);
        const char *b = strchr(p, '|');
        if (!b || b > e) break;
        if (featured > 0 && idx == featured && !grouped) {
            int w = snprintf(out + o, VLEFT(), "<optgroup label=\"更多音色\">");
            if (w < 0 || (size_t)w >= VLEFT()) break;
            o += (size_t)w; grouped = true;
        }
        size_t vl = (size_t)(b - p);
        bool sel = cur[0] ? (vl == strlen(cur) && !strncmp(p, cur, vl)) : (vl == 0);
        int w = snprintf(out + o, VLEFT(), "<option value=\"%.*s\"%s>", (int)vl, p, sel ? " selected" : "");
        if (w < 0 || (size_t)w >= VLEFT()) break;
        o += (size_t)w;
        for (const char *q = b + 1; q < e && VLEFT() > 12; q++) out[o++] = *q;
        w = snprintf(out + o, VLEFT(), "</option>");
        if (w < 0 || (size_t)w >= VLEFT()) break;
        o += (size_t)w;
        idx++;
        p = (*e == ';') ? e + 1 : e;
    }
    if (grouped && VLEFT() > 12) o += snprintf(out + o, VLEFT(), "</optgroup>");
    return (int)o;
#undef VLEFT
}

static bool voice_safe(const char *v) {   // 音色进 JSON body,只收白名单字符防注入
    size_t n = strlen(v);
    if (!n || n > 47) return false;
    for (const char *p = v; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '.' || *p == '_' || *p == '-')) return false;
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
"</style>"
"<body style='font-family:sans-serif;background:#111;color:#eee;padding:18px'>"
"<h2>AI Passport 配置</h2><form method=POST action=/save onsubmit='return chkSsid()'>"
"Wi-Fi 名<br>"
"<select id=wsel style='width:95%;padding:10px;background:#20202a;color:#eee;"
"border:1px solid #3a3a44;border-radius:8px;font-size:16px'>"
"<option value=''>（加载中…）</option></select><br>"
"<input id=ssidin style='width:95%;display:none;margin-top:4px;padding:10px 12px;"
"font-size:16px;line-height:1.5;border-radius:8px;border:1px solid #3a3a44;"
"background:#20202a;color:#eee' placeholder='手动输入 Wi-Fi 名'><br>"
"<input type=hidden name=ssid id=ssid>"
"<button type=button onclick='rescan()' style='margin:6px 0;padding:8px 16px'>搜索附近 Wi-Fi</button>"
"<span id=wstat style='color:#888;margin-left:8px'>重扫会短暂断开热点连接，失败请刷新页面重连</span>"
"<span id=ssiderr style='display:none;color:#ff6b6b'>请填写 Wi-Fi 名</span><br><br>"
"密码<br><input name=pass type=password style='width:95%'><br><br>"
"<label>语音链路（选谁开机只起谁，互不抢内存）</label>"
"<select name=linkmode id=linkmode style='width:95%;padding:10px;"
"background:#fff;color:#111;border:2px solid #111;border-radius:8px;font-weight:600'>"
"<option value='ds'>DeepSeek 按住说话</option>"
"<option value='qwen'>Qwen 实时语音</option>"
"<option value='auto'>自动</option>"
"</select><br>"
"<label style='display:inline'><input type=checkbox name=news value=1 style='width:auto;margin:0 6px 0 0'@NEWS@>"
"定时新闻播报（每 10 分钟一句，走 DeepSeek 网搜；按键/对话中自动跳过）</label><br>"
"<script>document.getElementById('linkmode').value='@LINKMODE@';"
"</script><br>"
"DeepSeek Key<br><input name=key placeholder='sk-...' style='width:95%'><br>"
"Qwen Key（可空，配了走实时语音）<br><input name=qkey placeholder='sk-...' style='width:95%'><br>"
"DeepSeek 音色<br><select name=dvoice style='width:95%'>@DVOICEOPTS@</select><br>"
"Qwen 音色<br><select name=qvoice style='width:95%'>@QVOICEOPTS@</select><br>"
"<div style='background:#1b1b24;border-left:3px solid #FACC15;padding:10px 12px;border-radius:6px;"
"margin:10px 0;font-size:15px;line-height:1.6'>"
"<b style='color:#FACC15'>Key 只需填一次，之后开机自动使用。</b><br>还没有 Key？按下面五步来："
"<ol style='padding-left:20px;margin:8px 0'>"
"<li><b>切回家里的 WiFi，或打开手机流量。</b><br>"
"<span style='color:#aaa'>连着 AI Passport 热点时没有外网，打不开下面两个网站。</span></li>"
"<li><b>DeepSeek：打开 <a href='https://platform.deepseek.com' target='_blank' rel='noopener' style='color:#FACC15'>"
"platform.deepseek.com</a>；Qwen：打开 <a href='https://www.qianwenai.com' target='_blank' rel='noopener' style='color:#FACC15'>"
"千问云 qianwenai.com</a>。登录。</b><br><span style='color:#aaa'>新标签打开，本页不会关。</span></li>"
"<li><b>进「API keys」页，点「创建」，复制新 Key。</b><br>"
"<span style='color:#aaa'>形如 sk-... 的一长串，别复制错。</span></li>"
"<li><b>切回 AI Passport 热点，重新扫码或重开 192.168.4.1 回到本页。</b><br>"
"<span style='color:#aaa'>切走 WiFi 后本页会断开，属正常，重连即可。</span></li>"
"<li><b>把 Key 粘贴到上面对应输入框。</b></li></ol></div><br>"
"<label>人设提示词（留空=默认大肥鱼；改这里等于换角色）</label>"
"@PERSONA@"
"<p style='color:#888;margin:4px 0 12px'>上限约 340 字（1,023 字节），超长自动截断；"
"想恢复出厂人设，清空后保存即可。</p>"
"<button style='padding:10px 22px'>保存并重启</button></form>"
"<p style='color:#888'>留空的项保持原值；人设留空=恢复默认</p>"

"<script>"
"function onSel(){var s=document.getElementById('wsel'),m=document.getElementById('ssidin'),"
"h=document.getElementById('ssid'),e=document.getElementById('ssiderr');"
"if(s.value=='__OTHER__'){m.style.display='block';h.value=m.value;}"
"else{m.style.display='none';h.value=s.value;}"
"e.style.display='none';}"
"function chkSsid(){var v=document.getElementById('ssid').value.replace(/^\\s+|\\s+$/g,'');"
"var e=document.getElementById('ssiderr');if(!v){e.style.display='inline';return false;}return true;}"
"function renderAps(j){var sel=document.getElementById('wsel');sel.innerHTML='';"
"var h=document.getElementById('ssid'),m=document.getElementById('ssidin');"
"if(j.aps&&j.aps.length){for(var i=0;i<j.aps.length;i++){var a=j.aps[i];"
"var o=document.createElement('option');o.value=a.s;o.textContent=a.s+'  '+a.r+'dBm';sel.appendChild(o);}}"
"else{var o0=document.createElement('option');o0.value='';"
"o0.textContent=j.scanned?'没搜到,可手填':'扫描失败,可手填';sel.appendChild(o0);}"
"var ot=document.createElement('option');ot.value='__OTHER__';ot.textContent='其他(手输)';sel.appendChild(ot);"
"var cur=h.value.replace(/^\\s+|\\s+$/g,'');"
"if(!cur&&j.aps&&j.aps.length)sel.value=j.aps[0].s;"
"else if(cur){sel.value=cur;if(sel.value!=cur){sel.value='__OTHER__';m.value=cur;}}"
"onSel();return j.aps&&j.aps.length?j.aps.length:0;}"
"async function loadCache(){try{var r=await fetch('/scan');"
"if(r.status==409){document.getElementById('wstat').textContent='设备正在对话，稍后再试';return;}"
"var j=await r.json();var n=renderAps(j);"
"document.getElementById('wstat').textContent=n?'缓存 '+n+' 个（点下拉选）':'没搜到缓存，可手填或点搜索';}"
"catch(e){document.getElementById('wstat').textContent='加载缓存失败，可手填';}}"
"async function rescan(){var s=document.getElementById('wstat');s.textContent='搜索中…约2秒（重扫会断线）';"
"try{var r=await fetch('/scan?fresh=1');"
"if(r.status==409){s.textContent='设备正在对话，稍后再试';return;}"
"var j=await r.json();var n=renderAps(j);"
"s.textContent=n?'找到 '+n+' 个（仅 2.4GHz）':'没搜到，可手填';}"
"catch(e){s.textContent='扫描失败，可手填';loadCache();}}"
"document.getElementById('wsel').addEventListener('change',onSel);"
"document.getElementById('ssidin').addEventListener('input',function(){"
"if(document.getElementById('wsel').value=='__OTHER__')document.getElementById('ssid').value=this.value;"
"document.getElementById('ssiderr').style.display='none';});"
"loadCache();"
"</script></body>";

// 页面里 @LINKMODE@/@NEWS@/@STRM@ 处回填 NVS 存档,@PERSONA@ 处动态填 textarea。
// 用 chunk 分段发,不把整页塞进 snprintf——页面里 style 带 '%',格式化会吃参数。
static void send_sub(httpd_req_t *r, const char *tpl, const char *mark,
                     const char *subst, size_t subst_len) {
    const char *m = strstr(tpl, mark);
    if (!m) { httpd_resp_send_chunk(r, tpl, HTTPD_RESP_USE_STRLEN); return; }
    httpd_resp_send_chunk(r, tpl, (size_t)(m - tpl));
    httpd_resp_send_chunk(r, subst, subst_len);
    httpd_resp_send_chunk(r, m + strlen(mark), HTTPD_RESP_USE_STRLEN);
}

static esp_err_t h_root(httpd_req_t *r) {
    extern const char *ds_default_persona(void);
    static const char MARK[] = "@PERSONA@";
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    if (!s_body) return httpd_resp_send(r, PAGE, HTTPD_RESP_USE_STRLEN);
    // ① NVS 存档回填:linkmode/news/strm;键缺按默认(ds/关/关)
    char lm[8] = "ds", nw[16] = "", sm[4] = "0";
    if (prov_get("linkmode", lm, sizeof(lm)) <= 0) memcpy(lm, "ds", 3);
    if (strcmp(lm, "qwen") && strcmp(lm, "auto")) memcpy(lm, "ds", 3);
    if (prov_news_on()) memcpy(nw, " checked", 8);
    { char v[8]; if (prov_get("strm", v, sizeof(v)) > 0 && v[0] == '1') sm[0] = '1'; }
    // ② persona 转义填 textarea
    char per[1100];
    int n = prov_get("persona", per, sizeof(per));
    const char *src = (n > 0 && per[0]) ? per : ds_default_persona();
    int o = snprintf(s_body, P_BODY, "<textarea name=persona rows=10 spellcheck=false>");
    for (const char *p = src; *p && o < P_BODY - 16; p++) {          // HTML 转义,免人设里的尖括号坏页
        switch (*p) {
        case '&': o += snprintf(s_body + o, P_BODY - o, "&amp;"); break;
        case '<': o += snprintf(s_body + o, P_BODY - o, "&lt;"); break;
        case '>': o += snprintf(s_body + o, P_BODY - o, "&gt;"); break;
        default:  s_body[o++] = *p; break;
        }
    }
    o += snprintf(s_body + o, P_BODY - o, "</textarea>");
    // ②b 音色下拉回填:NVS 值选中,空=默认项
    { char dv[48] = "", qv[48] = "";
      prov_get("dvoice", dv, sizeof(dv)); prov_get("qvoice", qv, sizeof(qv));
      voice_opts(s_dopt, sizeof(s_dopt), DS_VOICE_SPEC, dv, 0);
      voice_opts(s_qopt, sizeof(s_qopt), QW_VOICE_SPEC, qv, 10); }
    // ③ 分段发送:@LINKMODE@→@NEWS@→@STRM@→@DVOICEOPTS@→@QVOICEOPTS@→@PERSONA@ 依序替换(表驱动,免嵌套地狱)
    struct { const char *mark; const char *val; } subs[] = {
        { "@LINKMODE@", lm }, { "@NEWS@", nw }, { "@STRM@", sm },
        { "@DVOICEOPTS@", s_dopt }, { "@QVOICEOPTS@", s_qopt },
    };
    const char *tpl = PAGE;
    for (size_t i = 0; i < sizeof(subs) / sizeof(subs[0]); i++) {
        const char *m = strstr(tpl, subs[i].mark);
        if (!m) continue;
        httpd_resp_send_chunk(r, tpl, (size_t)(m - tpl));
        httpd_resp_send_chunk(r, subs[i].val, strlen(subs[i].val));
        tpl = m + strlen(subs[i].mark);
    }
    send_sub(r, tpl, MARK, s_body, (size_t)o);
    httpd_resp_send_chunk(r, NULL, 0);
    return ESP_OK;
}

static esp_err_t h_save(httpd_req_t *r) {
    // 人设 maxlength=300 字(汉字 UTF-8 3B、URL 编码 3 倍→约 2,700B),加其余字段 < 4,096,故 body 够用。
    // 池在 prov_start 分配,免压 httpd 4KB 栈;配网结束即还堆。
    if (!s_body) return httpd_resp_send_500(r);
    char *body = s_body, *v = s_v;
    int n = 0, cap = P_BODY - 1;
    while (n < cap) {
        int k = httpd_req_recv(r, body + n, cap - n);
        if (k <= 0) break;
        n += k;
    }
    body[n] = 0;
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
    if (form_get(body, "pass", v, P_VAL) > 0) prov_put("pass", v);
    if (form_get(body, "key",  v, P_VAL) > 0) prov_put("dkey", v);
    if (form_get(body, "qkey",  v, P_VAL) > 0) prov_put("qkey", v);    // 2026-11-25 qwen realtime
    // 音色下拉(2026-12-01):空=删键回落编译默认;非空走白名单校验,下次会话生效
    if (form_get(body, "dvoice", v, P_VAL) >= 0) {
        if (!*v) { prov_del("dvoice"); ESP_LOGI(TAG, "dvoice -> compile default"); }
        else if (voice_safe(v)) { prov_put("dvoice", v); ESP_LOGI(TAG, "dvoice=%s", v); }
    }
    if (form_get(body, "qvoice", v, P_VAL) >= 0) {
        if (!*v) { prov_del("qvoice"); ESP_LOGI(TAG, "qvoice -> compile default"); }
        else if (voice_safe(v)) { prov_put("qvoice", v); ESP_LOGI(TAG, "qvoice=%s", v); }
    }
    // LAN 泵流暗桩(2026-11-26 吞吐案):pump=<IP> 注入则会话键改测局域网裸 TCP 吞吐;空值清桩
    if (strstr(body, "pump=")) {
        if (form_get(body, "pump", v, P_VAL) > 0) { prov_put("pump", v); ESP_LOGI(TAG, "pump=%s", v); }
        else { prov_del("pump"); ESP_LOGI(TAG, "pump cleared"); }
    }
    // strm 不再由网页处理:入口已隐藏(2026-11-30),保留 NVS 原值,仅首次无键默认关。
    { char sv[8]; if (prov_get("strm", sv, sizeof(sv)) <= 0) prov_put("strm", "0"); }
    // news 勾选框(2026-12-02):勾选=1,未勾=0(checkbox 不勾不提交,form_get 按字段边界判)
    prov_put("news", form_get(body, "news", v, P_VAL) >= 0 ? "1" : "0");
    if (form_get(body, "linkmode", v, P_VAL) > 0) {
        if (!strcmp(v,"ds") || !strcmp(v,"qwen") || !strcmp(v,"auto")) prov_put("linkmode", v);
    }
    if (form_get(body, "persona", v, P_VAL) >= 0) {      // 存在即处理:空=删键恢复默认
        char *t = v;
        while (*t == ' ' || *t == '\t' || *t == '\r' || *t == '\n') t++;
        size_t len = strlen(t);
        while (len > 0 && (t[len - 1] == ' ' || t[len - 1] == '\t' || t[len - 1] == '\r' || t[len - 1] == '\n')) t[--len] = 0;
        // 长度与 UTF-8 边界已由 form_get 保证(<=1,023B 且不劈字),此处只管去空白
        extern const char *ds_default_persona(void);
        const char *def = ds_default_persona();
        // 页面已把默认全文填进框:用户不改直接保存时,提交的是默认的前 1,023 字节(被截断),
        // 若照存会把人设砍短。故判为「未改」即删键,走内置默认。
        bool same_as_def = t[0] && strncmp(t, def, strlen(t)) == 0 && strlen(t) + 4 >= strlen(def);
        if (!t[0]) { prov_del("persona"); ESP_LOGI(TAG, "persona cleared (default)"); }
        else if (same_as_def) { prov_del("persona"); ESP_LOGI(TAG, "persona == default, keep built-in"); }
        else { prov_put("persona", t); ESP_LOGI(TAG, "persona saved %uB", (unsigned)strlen(t)); }
    }
    ESP_LOGI(TAG, "saved, rebooting");
    httpd_resp_send(r, "OK,重启中…", HTTPD_RESP_USE_STRLEN);
    httpd_resp_send_chunk(r, NULL, 0);   // chunked 终结符,flush 后再重启免截断
    vTaskDelay(pdMS_TO_TICKS(800));
    esp_restart();
    return ESP_OK;
}

// ── 附近 Wi-Fi(网页下拉用):预扫一次入缓存,/scan 再按需重扫 ──
// 依据 Docs/调研-WiFi名下拉选择可行性与做法-2026-11-23.md:
// 驻留压到 active.max=120ms、home 30ms 缩短断流;取记录即释放驱动侧列表内存。
static bool scan_fill(void) {
    if (!s_ap_rec) return false;
    s_ap_n = 0;   // 失败清零,免旧缓存冒充新结果
    wifi_scan_config_t c = { .show_hidden = false, .scan_type = WIFI_SCAN_TYPE_ACTIVE };
    c.scan_time.active.min = 0;
    c.scan_time.active.max = 120;
    c.home_chan_dwell_time = 30;
    esp_err_t e = esp_wifi_scan_start(&c, true);
    if (e != ESP_OK) { ESP_LOGW(TAG, "scan start %s", esp_err_to_name(e)); return false; }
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
    bool ok = (s_ap_n > 0 && !fresh) ? true : scan_fill();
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

// ── 屏:白底两码 ──
static void qr_px(const uint8_t *m, int n, int stride, int scale, uint16_t *out) {
    for (int y = 0; y < n * scale; y++) {
        int my = y / scale;
        for (int x = 0; x < n * scale; x++) {
            int mx = x / scale;
            int bit = (m[my * stride + (mx >> 3)] >> (7 - (mx & 7))) & 1;
            out[y * (n * scale) + x] = bit ? 0x0000 : 0xFFFF;   // LVGL 原生 RGB565,不经直写 bswap
        }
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

static int s_qr_sc = 2;   // QR 实际 scale:按内存 4→3→2 退让,配网结束随 s_px 一起释放

static void prov_screen(void) {
    extern const lv_font_t yumenBold17;
    s_scr = lv_obj_create(NULL);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_pad_all(s_scr, 0, 0);
    lv_obj_set_style_border_width(s_scr, 0, 0);

    static const struct { const uint8_t *m; int n; } qr[2] = {
        { QR_JOIN, QR_JOIN_N }, { QR_PAGE, QR_PAGE_N },
    };
    // 两码一次分配再切分:分两次 malloc 时第二个常因最大连续块不足而失败(只出一个码)。
    // 内存账(2026-12-01 整屏无码案):scale4 两码共 61,760B 连续块,配网期最大空闲块常不足
    // → 单块 malloc 失败双码俱隐。改 4→3→2 逐级退让:sc4=61.8KB、sc3=34.7KB、sc2=15.4KB,
    // 保底 sc2 必显;每档失败都留 heap 实况日志。
    static const int SC_TRY[] = { 4, 3, 2 };
    int w[2] = { 0, 0 };
    for (int t = 0; t < 3 && !s_px[0]; t++) {
        int sc = SC_TRY[t];
        w[0] = qr[0].n * sc; w[1] = qr[1].n * sc;
        size_t need = (size_t)w[0] * w[0] * 2 + (size_t)w[1] * w[1] * 2;
        uint8_t *blk = malloc(need);
        if (blk) {
            s_px[0] = blk;
            s_px[1] = blk + (size_t)w[0] * w[0] * 2;
            s_qr_sc = sc;
            ESP_LOGI(TAG, "qr sc=%d %dx%d+%dx%d need=%uB ok free=%u maxblk=%u",
                     sc, w[0], w[0], w[1], w[1], (unsigned)need,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        } else {
            ESP_LOGW(TAG, "qr sc=%d need=%uB fail free=%u maxblk=%u",
                     sc, (unsigned)need,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        }
    }
    if (!s_px[0]) { w[0] = w[1] = 0; }

    // 布局:标签-码-标签-码-标签上下排,按实际码高整体垂直居中(屏 240x320)
    const int lh = 18, gp = 3;   // lh≈yumenBold17 行高,gp 小缝
    int total = 3 * lh + 4 * gp + w[0] + w[1];
    int dy = s_px[0] ? (320 - total) / 2 : 40;
    if (dy < 0) dy = 0;
    int y_lab[3], y_qr[2];
    y_lab[0] = dy;                    y_qr[0] = dy + lh + gp;
    y_lab[1] = y_qr[0] + w[0] + gp;   y_qr[1] = y_lab[1] + lh + gp;
    y_lab[2] = y_qr[1] + w[1] + gp;
    mk_label(s_scr, "① 连 Wi-Fi: AI Passport", 8, y_lab[0]);
    mk_label(s_scr, "② 扫码开 192.168.4.1 填表", 8, y_lab[1]);
    mk_label(s_scr, "填好保存,设备自动重启", 8, y_lab[2]);

    for (int i = 0; i < 2; i++) {
        int n = qr[i].n, sc = s_qr_sc, w = n * sc, stride = (n + 7) / 8;
        if (!s_px[i]) continue;
        qr_px(qr[i].m, n, stride, sc, (uint16_t *)s_px[i]);
        memset(&s_dsc[i], 0, sizeof(s_dsc[i]));
        s_dsc[i].header.w = (uint32_t)w;
        s_dsc[i].header.h = (uint32_t)w;
        s_dsc[i].header.cf = LV_COLOR_FORMAT_RGB565;
        s_dsc[i].data_size = (size_t)w * w * 2;
        s_dsc[i].data = s_px[i];
        s_img[i] = lv_image_create(s_scr);
        lv_image_set_src(s_img[i], &s_dsc[i]);
        lv_obj_set_pos(s_img[i], (240 - w) / 2, y_qr[i]);
    }
    (void)yumenBold17;
}

void prov_start(void) {
    if (s_on) return;
    s_on = true;
    if (!s_pool) {          // 配网期一次性池,配网结束/重启即还堆(常态 0B .bss)
        s_pool = malloc(P_BODY + P_VAL + P_JSON + AP_CACHE_N * sizeof(wifi_ap_record_t));
        if (s_pool) {
            s_body = s_pool;
            s_v    = s_body + P_BODY;
            s_out  = s_v + P_VAL;
            s_ap_rec = (wifi_ap_record_t *)(s_out + P_JSON);
        } else ESP_LOGW(TAG, "pool alloc fail");
    }
    // 2026-11-23 铁证:此前从未建 AP 的 netif,故 AP 起不来、无 DHCP、192.168.4.1 不存在,
    // 手机连上拿不到地址,②码自然打不开页。APSTA 模式下 STA netif 由 wifi_start 建,AP 须在这里另建。
    demo_radio_network_prepare();          // netif 栈先就绪,建 AP netif 才有依赖
    if (!esp_netif_get_handle_from_ifkey("WIFI_AP_DEF")) {
        if (!esp_netif_create_default_wifi_ap()) { ESP_LOGW(TAG, "ap netif fail"); return; }
    }
    wifi_config_t ap = {0};
    memcpy(ap.ap.ssid, PROV_SSID, strlen(PROV_SSID));
    ap.ap.ssid_len = (uint8_t)strlen(PROV_SSID);
    ap.ap.max_connection = 4;
    ap.ap.authmode = WIFI_AUTH_OPEN;
    if (ds_state() == DS_IDLE) scan_fill();                    // 预扫:此刻 AP 未起,断流不伤手机;对话中不扫
    esp_err_t e = esp_wifi_set_mode(WIFI_MODE_APSTA);          // STA 不动,DS 照连
    if (e != ESP_OK) ESP_LOGW(TAG, "mode %s", esp_err_to_name(e));
    e = esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (e != ESP_OK) ESP_LOGW(TAG, "ap cfg %s", esp_err_to_name(e));
    e = esp_wifi_start();                                      // 已起则幂等
    if (e != ESP_OK && e != ESP_ERR_WIFI_CONN) ESP_LOGW(TAG, "wifi start %s", esp_err_to_name(e));
    {   // 报出 AP 实况:没 IP 即证明手机连上也打不开页
        esp_netif_t *apn = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
        esp_netif_ip_info_t ip = {0};
        if (apn && esp_netif_get_ip_info(apn, &ip) == ESP_OK)
            ESP_LOGI(TAG, "ap up ssid=%s ip=" IPSTR, PROV_SSID, IP2STR(&ip.ip));
    }

    if (!s_srv) {
        httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
        cfg.stack_size = 4096;
        cfg.max_uri_handlers = 4;
        cfg.lru_purge_enable = true;
        if (httpd_start(&s_srv, &cfg) == ESP_OK) {
            httpd_register_uri_handler(s_srv, &(httpd_uri_t){ .uri = "/", .method = HTTP_GET, .handler = h_root });
            httpd_register_uri_handler(s_srv, &(httpd_uri_t){ .uri = "/save", .method = HTTP_POST, .handler = h_save });
            httpd_register_uri_handler(s_srv, &(httpd_uri_t){ .uri = "/scan", .method = HTTP_GET, .handler = h_scan });
            ESP_LOGI(TAG, "http://192.168.4.1/ up");
        } else ESP_LOGW(TAG, "httpd start fail");
    }
    if (bsp_lvgl_lock(500)) {
        s_prev_scr = lv_screen_active();
        demo_playback_page(true);          // 停立绘,同锁放行 LVGL 刷屏
        prov_screen();
        lv_screen_load(s_scr);
        lv_obj_invalidate(s_scr);          // 强制全屏重画
        bsp_lvgl_unlock();
    }
}

void prov_exit(void) {
    if (!s_on) return;
    s_on = false;
    free(s_pool);
    s_pool = s_body = s_v = s_out = NULL;
    s_ap_rec = NULL; s_ap_n = 0;
    if (s_srv) { httpd_stop(s_srv); s_srv = NULL; }
    if (bsp_lvgl_lock(500)) {
        if (s_prev_scr) lv_screen_load(s_prev_scr);
        s_prev_scr = NULL;
        if (s_scr) { lv_obj_delete(s_scr); s_scr = NULL; s_img[0] = s_img[1] = NULL; }
        demo_playback_page(false);
        bsp_lvgl_unlock();
    }
    free(s_px[0]); s_px[0] = NULL;
    s_px[1] = NULL;
    demo_playback_restore();
}
