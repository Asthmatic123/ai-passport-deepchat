// main/deepseek.c —— DeepSeek 直连轮次语音:录音(→flash pcm 分区)→ASR→chat→TTS(24k PCM 流)。
// 先例:鲸语同硬件 bin 为 PTT 轮次制(PWR hold 800ms -> ASR start),本功能同制。
// 堆红线(C3 无 PSRAM):上云前查 free 堆,不足 32KB 报错弃本轮,不死机。
// 2026-11-25 维护者批(批一):keep-alive 连接复用——每轮一只 client 句柄串起 ASR→chat→TTS 三个
// 请求,后两个省 TLS 握手(实测每握手 ~1s+)。跨轮不缓存:句柄随任务销毁,不占待机堆。
// 传输一错即 esp_http_client_close 关死 transport,下次 open 自动重建,不死锁。
#include "deepseek.h"
#include "demo.h"
#include "news_rss.h"
#include "zhihu_hot.h"
#include "chat_meta_scan.h"
#include "mimo_stream_parse.h"
#include "mimo_play_gate.h"
#include "mimo_rate_stretch.h"
#include "mimo_flash_ring.h"
#include "sf_chain.h"
#include "magpie_chain.h"
#include "mem.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/sha256.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "esp_task_wdt.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "apps/esp_sntp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

#define DS_HOST       "api.deepseek.com"
#define DS_URL_ASR    "https://" DS_HOST "/v1/tools/asr"
#define DS_URL_CHAT   "https://" DS_HOST "/v1/chat/completions"
#define MIMO_URL_TTS  "https://api.xiaomimimo.com/v1/chat/completions"
#define SF_HOST       "api.siliconflow.cn"
#define SF_URL_ASR    "https://" SF_HOST "/v1/audio/transcriptions"
#define SF_URL_CHAT   "https://" SF_HOST "/v1/chat/completions"
#define MB_URL_CHAT   "https://api.modelbest.cn/v1/chat/completions"
#define MB_MODEL_DEF  "MiniCPM-V-4.7-35B-A3B"
#define SN_URL_CHAT   "https://token.sensenova.cn/v1/chat/completions"
#define SN_MODEL_DEF  "sensenova-6.8-flash-lite"
#define SF_ASR_MODEL_DEF  "XingChenAGI/XingChenASR-V3.2"
#define SF_ASR_MODEL_CFG  SF_ASR_MODEL_DEF   // 维护者令:ASR 改回 V3.2,def==cfg
#define SF_CHAT_MODEL_DEF "XingChenAGI/Xing4.1-Preview"
// 维护者定案:硅基流动自带级联备选链,不设第二可配置槽位
#define SF_CHAT_MODEL_2   "XingChenAGI/Xing4.0-29B"
#define SF_CHAT_MODEL_3   "Qwen/Qwen3-8B"
#define DS_SR         16000                 // mic 采样率(ASR 收 16k WAV)
// 2026-11-24 抬高(编程II 核算):TLS 峰值约 40KB + ds_chat 自有 8,192(BODY)+4,096(resp)≈48,200
// 下界。原 32,768 门槛太低,明明过门槛、发起 TLS 却必然失败,用户只看到沉默。宁可早失败并报「内存不足」。
#define DS_HEAP_GUARD 48640                 // HTTPS 前堆护栏(TLS 40K + 请求体 8K)
// 2026-11-24 真机铁证:复杂对话必触发 server_tool_calls,该块在 content 之前,4KB 装不下,
// 截断后 json_get_str 取不到 content,表现为「HTTP 200 但对话失败(200)」。加大到 8KB。
#define DS_RESP_CAP   2048                  // ASR/chat 响应缓冲(web 工具的 server_tool_calls 块在前,content 在后,需大口)
#define DS_READ_CAP   1024                  // multipart 上传 flash 读块(堆上临时)
#define DS_PLAY_BUF   6144                  // DS TTS 后备 StreamBuffer(128ms@24k)
#define DS_TTS_FLASH_CAP   (384U * 1024U)   // MiMo flash jitter ring:8.192s@24k(少留一扇)
#define DS_TTS_FLASH_GATE  24000U           // 起播预缓冲 500ms@24k;仅此一次,欠载不重攒
// 停顿-积攒-续播(维护者口径):欠载不插碎静音,整段停,攒够才续。阈值可调。
#ifndef DS_TTS_HOLD_ENABLE
#define DS_TTS_HOLD_ENABLE 0                // 七轮对照:0=旁路 hold-resume,回到垫静音基线
#ifndef DS_TTS_STRETCH_ENABLE
#define DS_TTS_STRETCH_ENABLE 1             // r27 回退 PCM:恢复 96% 消费(24->25 插值)
#endif
#endif
#define DS_TTS_HOLD_LOW     480U            // <10ms 视为欠载
#define DS_TTS_HOLD_RESUME  57600U          // 续播阈值 1200ms@24k
#define DS_TTS_HOLD_MAX_US  8000000LL       // 兜底 8s:攒不够也恢复,免永久静音
#define DS_TTS_FLASH_SEC   4096U
#define DS_MIMO_PLAY_SR    24000U           // 硬件 24k;MiMo 裸 PCM 直接 100% 消费(不再插值拉伸)
#define DS_TEXT_CAP   1024                  // ASR/回复文本上限(超长截断)
#define DS_TTS_CHUNK  1024                  // TTS 响应体读块(ds_task 栈上;1024 读回更频繁,抗下行空洞)
// chat 等待上限按联网搜索开关分档:搜索轮要服务端先跑 tool call 再续生成,30s 内几乎不可能完成。
#if CONFIG_DEEPSEEK_WEB_SEARCH
#define DS_CHAT_TIMEOUT 60000               // 带搜索:放宽,免得可答的题被截断
#else
#define DS_CHAT_TIMEOUT 30000               // 无搜索:30s 封顶,卡住也不至于久等
#endif

static const char *TAG = "ds";
static SemaphoreHandle_t s_mtx;            // 状态/录音指针互斥(key/audio/ds 三方)
static volatile ds_state_t s_state = DS_IDLE;
// 轮次世代:维护者 2026-11-24 令「新一轮须立即打断旧 TTS」。强先行时 s_gen++,
// 旧 ds_task 见世代不符即不再动 s_play/s_state/上屏,免把新一轮的缓冲删掉。
static volatile uint32_t s_gen;
static uint32_t s_task_gen;
static volatile bool s_abort;
static const esp_partition_t *s_part;        // "pcm" data 分区(录音缓冲)
static size_t s_rec_off, s_rec_len, s_erased_to;
static size_t s_rec_max;                   // = min(MAX_REC_S*DS_SR*2, 分区大小)
static StreamBufferHandle_t s_play;
static mimo_play_gate_t s_play_gate = { 0, false, true };   // 默认放行;MiMo 每轮重建门槛
static mimo_flash_ring_t s_tts_ring;
static volatile bool s_tts_ring_on;
static uint8_t s_tts_incache[256];
static mimo_stretch_t s_stretch;      // 消费侧 0.96x 线性插值(24 入→25 出),不碰 ring 记账
static size_t s_tts_in_pos, s_tts_in_len;
// item76 三轮诊断:欠载计数、末行时间、io_err 只报一次(仅日志,不改播放语义)
static unsigned s_diag_starve;
#if DS_TTS_HOLD_ENABLE
static unsigned s_diag_hold;
#endif
static bool s_drain_starved;   // 本次 drain 把 ring 读空了(供 audio_task 做 fade-out)
static bool s_tts_hold;
static int64_t s_tts_hold_us;
static int64_t s_diag_play_us;
static bool s_diag_ioerr;
static volatile bool s_fw_stop, s_fw_net_done, s_fw_error;   // r22:writer 已裁,只剩错误标志
static volatile bool s_tts_raw;                        // v1.8:magpie wav 24k 精确,消费侧跳过 0.96x 拉伸
static volatile bool s_fw_exited = true;
static unsigned s_fw_block;                 // ring 满等待计数(诊断)
static volatile uint32_t s_play_rate = 24000;               // 硬件播放率;MiMo 的 0.96x 由插值完成
static size_t tts_buffered_avail(void);
static bool tts_read_sample(int16_t *out);
static bool tts_read_stretched(int16_t *out);
static void tts_flash_writer_stopwait(void);
static char s_auth[128];                   // "Bearer <key>"(留足配网页 key)
static char s_sf_auth[160];                // item75: "Bearer <SiliconFlow key>"
static char s_mb_auth[256];                // item90: "Bearer <面壁 key>"
static char s_sn_auth[256];                // item90: "Bearer <商汤 key>"
// item84: ASR 与 LLM 各自选路(旧 s_use_sf 一个开关绑死两条)
enum { ASR_SF = 0, ASR_DS, ASR_MGW };   // v1.8:ASR_MGW=magpie workbuddy-transcribe
enum { LLM_SF = 0, LLM_MB, LLM_SN, LLM_DS, LLM_LAN };
// v1.8 测试档:magpie ASR/TTS 型号写死,只吃 mgw_url/mgw_key 两键
#define MGW_ASR_MODEL "workbuddy/workbuddy-transcribe"
#define MGW_TTS_MODEL "siliconflow/FunAudioLLM/CosyVoice2-0.5B"
#define MGW_TTS_VOICE "FunAudioLLM/CosyVoice2-0.5B:anna"
static int s_asr, s_llm;
static bool s_inited;

static char *trim_ws(char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = 0;
    return s;
}

// API key 进 HTTP header:只收可打印 ASCII(防 header 注入)
static bool key_ok(const char *key) {
    if (!key[0]) return false;
    for (const unsigned char *p = (const unsigned char *)key; *p; p++)
        if (*p < 0x21 || *p > 0x7e) return false;
    return true;
}

static void sf_model_pick(const char *nvs_key, const char *cfg_model, const char *def_model,
                          char *out, size_t cap) {
    char nv[96] = "";
    const char *nvv = NULL;
    if (nvs_key && prov_get(nvs_key, nv, sizeof(nv)) > 0) nvv = trim_ws(nv);
    const char *m = sf_pick_model(nvv, cfg_model, def_model);
    snprintf(out, cap, "%s", m);
}
// 延时分段埋点(2026-11-28 维护者批,调研末节第1条):仅打点不改逻辑。
// t_rec_stop=松手录音毕;t_asr/t_chat/t_voice=识别完/对话完/首帧出声。
static volatile int64_t s_lat_stop_us, s_lat_asr_us, s_lat_chat_us, s_lat_voice_us;
static volatile bool s_lat_voiced_logged;

// ── 定时新闻播报(2026-12-02 维护者令):间隔 NVS news_int(默认 120 分钟,钳 10-1440),
// 勾选开关在 prov/news,默认关。按键近 60s 有活动或对话/录音在途即跳过本次不补。
// v1.5(2026-12-02 维护者批):板载 RSS 主线——定时器先抓中新网 RSS,结构化「材料」注入
// 隐藏轮,模型只口语化播报,不再自搜;抓取失败/无新鲜条目/全重复→回退 v1.4 自搜路径,
// 再失败=本轮跳过不播。去重:上次播报标题存 RAM(重启清零可接受,免 NVS 磨损)。
#define DS_NEWS_IDLE_US     60000000LL     // 按键静默门槛 60s
#define DS_NEWS_MAT         640             // 材料串容量:标题96+来源24+时间32+摘要~480(UTF-8)
static int64_t s_last_key_us;
static volatile bool s_news_turn;          // 本轮 ds_task 走隐藏对话(免 ASR)
static volatile bool s_news_material;      // 本轮 ds_task 用 RSS 材料版 prompt(不带 tools)
static volatile bool s_zhihu_material;     // item98:本轮为知乎搭话(材料轮,不带 tools)
static char s_news_mat[DS_NEWS_MAT];       // RSS 结构化材料(抓取成功才有,轮毕前有效)
// 2026-12-02 维护者三令(幻觉根修):deepseek_web_search 不支持 tool_choice 强制
// (api-docs:tool_choice 点名即 400,required 按 auto 处理),强制只能走 prompt 语义。
// 实测泛搜回陈旧新闻(query 无日期锚),故 prompt 注入 SNTP 当日日期,要求"今天"出稿。
static char s_news_prompt[768];   // item98:知乎材料(标题+摘要)+搭话指令要装下,512 太挤
static bool s_sntp_started;
void ds_sntp_start(void) {                      // WiFi 通后调一次(on_got_ip)
    if (s_sntp_started) return;
    s_sntp_started = true;
    setenv("TZ", "CST-8", 1); tzset();
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();
}
const char *ds_news_prompt(void) {
    // v1.4:用户自定义提示词(NVS news_prompt)非空时用其作 system 前缀,后接默认约束段;
    // 空=纯默认。s_news_prompt 512B:前缀截 192B,余量留默认约束段。
    char custom[224];
    extern void prov_news_prompt(char *buf, size_t cap);
    prov_news_prompt(custom, sizeof(custom));
    size_t clen = strlen(custom);
    if (clen > 180) { custom[180] = 0; clen = 180; }
    char prefix[192];
    prefix[0] = 0;
    if (clen) snprintf(prefix, sizeof(prefix), "角色设定:%.*s。", (int)clen, custom);
    time_t now = time(NULL);
    struct tm t;
    if (now > 1760000000 && localtime_r(&now, &t)) {   // 2025-10 以后才算同步过
        snprintf(s_news_prompt, sizeof(s_news_prompt),
            "%s今天是%d年%d月%d日。先调用 web search 搜\"%d月%d日新闻\","
            "再用不超过50字口语一句话播报搜索结果第一条,点明来源(如据新华社),"
            "须是%d月%d日或前一日新鲜事,禁凭记忆编造、禁拿旧闻充数、禁跳过搜索",
            prefix,
            t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_mon + 1, t.tm_mday,
            t.tm_mon + 1, t.tm_mday);
    } else {
        snprintf(s_news_prompt, sizeof(s_news_prompt),
            "%s先调用 web search 搜今日最新新闻,再用不超过50字口语一句话播报搜索结果第一条,"
            "点明来源(如据新华社),须是今天或昨天新鲜事,禁凭记忆编造、禁拿旧闻充数、禁跳过搜索",
            prefix);
    }
    ESP_LOGI(TAG, "news prompt: %.96s", s_news_prompt);
    return s_news_prompt;
}

// v1.5 板载 RSS 材料版 prompt:材料已抓好,模型只口语化播报,本轮不开 web search。
// s_news_mat 形如「标题:…|来源:中新网|时间:12月2日 01:37|摘要:…」;前缀仍吃 NVS 自定义角色设定。
const char *ds_news_prompt_rss(void) {
    char custom[224];
    extern void prov_news_prompt(char *buf, size_t cap);
    prov_news_prompt(custom, sizeof(custom));
    size_t clen = strlen(custom);
    if (clen > 180) { custom[180] = 0; clen = 180; }
    char prefix[192];
    prefix[0] = 0;
    if (clen) snprintf(prefix, sizeof(prefix), "角色设定:%.*s。", (int)clen, custom);
    // 材料串已限长(DS_NEWS_MAT=640),s_news_prompt 512 会截断,但 prompt 语义完整即可
    snprintf(s_news_prompt, sizeof(s_news_prompt),
        "%s材料:%.*s。用不超过50字口语一句话播报此材料,点明来源。"
        "只复述材料明示的事实,不补时间地点数字,不确定处说暂不清楚;"
        "禁止凭记忆编造、禁止拿旧闻充数、禁止声称搜索过网络",
        prefix, (int)(sizeof(s_news_prompt) - strlen(prefix) - 160), s_news_mat);
    ESP_LOGI(TAG, "news rss prompt: %.96s", s_news_prompt);
    return s_news_prompt;
}
// 板载 RSS 新闻轮(v1.5):先抓中新网即时新闻 RSS,筛 24h 新鲜+去重,成功则把结构化
// 「材料」存进 s_news_mat 置 s_news_material;失败/无新鲜/全重复→清旗返回 false,
// 调用方落回 v1.4 自搜路径(ds_news_prompt)。去重标题存 RAM:重启清零可接受,
// 播报间隔默认 120min,NVS 每次写磨损不值当,冷启动重复播一条可接受。
// 返回 true=本轮走 RSS 材料版,免 ASR 直接上云。
bool ds_news_try_rss(void) {
    if (!ds_ready()) return false;              // ds 未就绪(无 key/分区)直接落回退
    s_news_mat[0] = 0;
    s_news_material = false;
    // 2026-12-02 v1.5:heap 护栏比 chat 略松——RSS 轮不带 web search 工具,
    // chat body 小一截,但 TLS 握手峰值同级;仍要 DS_HEAP_GUARD 起步,失败落回退由 chat 自己再判。
    if (heap_caps_get_free_size(MALLOC_CAP_8BIT) < DS_HEAP_GUARD) {
        ESP_LOGW(TAG, "news rss skip: heap %u < %d",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), DS_HEAP_GUARD);
        return false;
    }
    // ponytail:items 静态而非栈上——ds_news_try_rss 跑在 stream_task(8KB 栈),
    // 5×~480B 栈帧叠加 RSS 抓取内部缓冲曾触发栈保护 panic(2026-12-02 实测)。
    // 单调用者无并发,静态安全;升级点=多任务并发时改 malloc。
    static news_item_t items[NEWS_MAX_ITEMS];
    int n = news_rss_fetch(items, NEWS_MAX_ITEMS);
    if (n <= 0) {
        ESP_LOGW(TAG, "news rss fetch fail/empty n=%d -> fallback", n);
        return false;
    }
    // 去重:同标题跳过取次新;全重复→回退(自搜路径可能给出不同结果,仍值得一试)
    int pick = -1;
    for (int i = 0; i < n; i++) {
        if (!news_rss_dup_check(items[i].title)) { pick = i; break; }
        ESP_LOGI(TAG, "news rss dup skip: %.40s", items[i].title);
    }
    if (pick < 0) {
        ESP_LOGW(TAG, "news rss all %d items dup -> fallback", n);
        return false;
    }
    const news_item_t *it = &items[pick];
    // 材料串:标题|来源|时间|摘要。来源固定「中新网」(RSS 源即中新网);时间本地化成「12月2日 01:37」。
    struct tm t;
    char tbuf[24];
    tbuf[0] = 0;
    time_t pub = it->pub_epoch;
    if (pub > 0 && localtime_r(&pub, &t)) {
        // 手动拼接避免 snprintf 截断警告(月/日/时/分都是 1-2 位,24B 足够)
        int n = snprintf(tbuf, sizeof(tbuf), "%d", t.tm_mon + 1);
        n += snprintf(tbuf + n, sizeof(tbuf) - (size_t)n, "月%d日 %02d:%02d",
                      t.tm_mday, t.tm_hour, t.tm_min);
        (void)n;
    } else {
        snprintf(tbuf, sizeof(tbuf), "时间未知");
    }
    int m = snprintf(s_news_mat, sizeof(s_news_mat),
        "标题:%s|来源:%s|时间:%s|摘要:%s",
        it->title, NEWS_SOURCE_NAME, tbuf, it->summary);
    if (m <= 0 || m >= (int)sizeof(s_news_mat) - 1) {
        ESP_LOGW(TAG, "news rss mat overflow m=%d", m);
        s_news_mat[0] = 0;
        return false;
    }
    news_rss_dup_mark(it->title);              // 记上次播报标题(成功后才走 TTS,先记防重入)
    s_news_material = true;
    ESP_LOGI(TAG, "news rss pick[%d/%d]: %.60s", pick, n, it->title);
    return true;
}

// item98 知乎热榜搭话(试做):抓前 5 条,取第 1 条;已播过取第 2 条;再重复则本轮放弃。
// 已播标题存 NVS ztitles(最近 5 条,重启不清)。失败/0 条/解析失败→false,本轮不退回其它源。
bool ds_zhihu_try(void) {
    if (!ds_ready()) return false;
    s_news_mat[0] = 0;
    s_zhihu_material = false;
    if (heap_caps_get_free_size(MALLOC_CAP_8BIT) < DS_HEAP_GUARD) {
        ESP_LOGW(TAG, "zhihu skip: heap %u < %d",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), DS_HEAP_GUARD);
        return false;
    }
    bool ok = false;
    zhihu_item_t *it = calloc(ZH_MAX_ITEMS, sizeof(*it));   // stream_task 栈小;只抓榜几秒占用,勿常驻 .bss
    if (!it) { ESP_LOGW(TAG, "zhihu items alloc fail"); return false; }
    // item104:抓取是 stream 任务里最长的阻塞(TLS 握手单次可达 5-8s > TWDT 5s),
    // 抓取期间临时退订看门狗,抓完立即订回——只在 stream 任务里调用本函数。
    esp_task_wdt_delete(NULL);
    int n = zhihu_fetch(it, ZH_MAX_ITEMS);
    esp_task_wdt_add(NULL);
    if (n <= 0) { ESP_LOGW(TAG, "zhihu fetch fail n=%d -> skip", n); goto out; }
    ESP_LOGI(TAG, "zhihu fetch ok n=%d", n);
    int pick = -1;
    for (int i = 0; i < n; i++) {          // 按顺序往下找:第 1 条播过就第 2 条…直到找到未播的
        if (!zhihu_seen(it[i].title)) { pick = i; ESP_LOGI(TAG, "zhihu pick scan #%d", i + 1); break; }
        ESP_LOGI(TAG, "zhihu dup skip #%d %.40s", i + 1, it[i].title);
    }
    if (pick < 0) { ESP_LOGI(TAG, "zhihu all %d played -> skip", n); goto out; }
    int m = it[pick].summary[0]
          ? snprintf(s_news_mat, sizeof(s_news_mat), "标题:%s|摘要:%s", it[pick].title, it[pick].summary)
          : snprintf(s_news_mat, sizeof(s_news_mat), "标题:%s", it[pick].title);   // 部分条目无 description
    if (m <= 0 || m >= (int)sizeof(s_news_mat) - 1) {
        ESP_LOGW(TAG, "zhihu mat overflow m=%d -> skip", m);
        s_news_mat[0] = 0;
        goto out;
    }
    zhihu_mark(it[pick].title);
    s_zhihu_material = true;
    ESP_LOGI(TAG, "zhihu picked #%d %.50s", pick + 1, it[pick].title);
    ok = true;
out:
    free(it);
    return ok;
}

// 知乎搭话 prompt:材料已抓好,只要求一两句人话闲聊,不念标题不新闻腔。
const char *ds_zhihu_prompt(void) {
    snprintf(s_news_prompt, sizeof(s_news_prompt),
        "材料:%.*s。这是知乎热榜的一条。用一两句口语跟人搭话聊它:"
        "别念标题、别新闻腔,可以说说你的看法,结尾可以顺口问一句。总长不超过200字,只依据材料,不编细节。",
        (int)(sizeof(s_news_prompt) - 320), s_news_mat);
    ESP_LOGI(TAG, "zhihu prompt: %.96s", s_news_prompt);
    return s_news_prompt;
}
void ds_news_activity(void) { s_last_key_us = esp_timer_get_time(); }
bool ds_news_idle(void) {
    return s_last_key_us == 0 ||
           esp_timer_get_time() - s_last_key_us >= DS_NEWS_IDLE_US;
}

// ── 会话历史(B 案,维护者 2026-11-20 准):存 pcm 分区末 16KB,追加式日志;
// 请求只带最近 DS_HIST_MAX_MSG 条(=10 轮一问一答)。满则整段重开。
// shortcut: 不做环形压缩,region 满(~40+轮)整段重开;升级点=环形搬迁。
#define DS_HIST_SIZE    0x4000
#define DS_HIST_MAX_MSG 20                // 条数上限(短对话可多带)
#define DS_HIST_TXT_MAX 1024              // 单条入史截断:约 340 汉字(2026-11-30 单盒案:回复 dyn 上限 1024,入史无需更大)
#define DS_DOC_COLS     24                // 全屏页折行宽度(半角单位):24 半角=12 全角汉字,与页宽 214/17px 对得上
// 维护者 2026-11-24 令:总量设闸,超过即丢最旧一轮(自适应),不死板固定轮数。
// 2026-11-24 实测:cap 16KB 时 malloc 后仅余 40,408、maxblk 28,672,TLS 连不上
// (http open fail ESP_ERR_HTTP_CONNECT)。8KB 是实测安全线,故不加到 12/16KB。
#define DS_CHAT_BUDGET  8192
#define DS_CHAT_CAP     8192
#define DS_CHAT_MAX_TOKENS        800      // 普通首轮:够用且省 token;空答再放宽重试
#define DS_CHAT_MAX_TOKENS_RETRY 4096      // 推理/网搜吞完 800 时的兜底上限(与新闻轮同额)
#define DS_NEWS_MAX_TOKENS       4096      // 新闻轮强制网搜,推理吞 token 前科(勿降)
static volatile bool s_session;           // 会话中:答完自动续录,长按 OK 挂断
static size_t s_hist_len;
static SemaphoreHandle_t s_hist_mtx;       // 会话史扫描/读/写互斥(与录音状态锁分家)
static bool s_hist_scanned;
static bool s_hist_tail_dirty;

extern void stream_set_paused(bool p);      // demo_stream.c:推流暂停开关
extern bool demo_stream_ds_heap(bool release);   // demo_stream.c:DS 上云期堆腾挪(释/复 s_chunk)
// demo_stream.c 提供:0=状态行 1=维护者字幕 2=鱼鱼字幕 3=错误(红)
extern void demo_stream_ds_notify(int kind, const char *txt);
extern void demo_stream_md_strip(const char *src, char *dst, size_t cap);   // 入史前剥 MD 标记

static void lock(void) { xSemaphoreTake(s_mtx, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_mtx); }

static void core_init_once(void) {
    if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
    if (!s_hist_mtx) s_hist_mtx = xSemaphoreCreateMutex();
    if (!s_part) {
        s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                          ESP_PARTITION_SUBTYPE_ANY, "pcm");
    }
}
static bool hist_lock(void) {
    return s_hist_mtx && xSemaphoreTake(s_hist_mtx, pdMS_TO_TICKS(1000)) == pdTRUE;
}
static void hist_unlock(void) { xSemaphoreGive(s_hist_mtx); }
static bool hist_ready(void) {
    if (!s_part) {
        s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                          ESP_PARTITION_SUBTYPE_ANY, "pcm");
    }
    return s_part && s_part->size > DS_HIST_SIZE;
}
static bool session_hist_reset_locked(void);   // 前向:item116 迁移在 hist_scan 内调用
static bool hist_scan(void) {
    if (s_hist_scanned) return true;
    if (!hist_ready()) return false;
    size_t pos = 0;
    while (pos + 3 <= DS_HIST_SIZE) {
        uint8_t hdr[3];
        if (esp_partition_read(s_part, s_part->size - DS_HIST_SIZE + pos,
                               hdr, 3) != ESP_OK) return false;   // 未扫描完:下次重试
        const size_t len = hdr[0] | ((size_t)hdr[1] << 8);
        const bool erased = hdr[0] == 0xFF && hdr[1] == 0xFF && hdr[2] == 0xFF;
        const bool valid = len >= 1 && len <= DS_HIST_TXT_MAX && hdr[2] <= 2 &&
                           pos + 3 + len <= DS_HIST_SIZE;
        if (!valid) {
            if (!erased) s_hist_tail_dirty = true;
            break;                                             //  erased=日志尾;脏尾留到真实写入再轮转
        }
        pos += 3 + len;
    }
    s_hist_len = pos;
    s_hist_scanned = true;
    // item116:一次性迁移——旧版把知乎搭话回复以 role=1 写进史,即便新版改 role=2,
    // 旧条目仍会被 ds_chat 当 assistant 重发→跨轮串榜。挂在首次成功扫描:
    // ds_hist_init 只在进对话页时跑,搭话轮不经过。代价=文字页/API 史各清一次。
    {
        char fl[8];
        if (prov_get("hist_purge1", fl, sizeof(fl)) <= 0 &&
            session_hist_reset_locked()) {
            prov_set_str("hist_purge1", "1");
            ESP_LOGI(TAG, "hist purge1: legacy zhihu replies cleared");
        }
    }
    return true;
}

void ds_hist_init(void) {
    core_init_once();
    if (!hist_lock()) return;
    hist_scan();
    hist_unlock();
}

static bool session_hist_reset_locked(void) {
    if (!hist_ready()) return false;
    if (esp_partition_erase_range(s_part, s_part->size - DS_HIST_SIZE,
                                  DS_HIST_SIZE) != ESP_OK) {
        ESP_LOGW(TAG, "hist erase fail");
        return false;
    }
    s_hist_len = 0;
    s_hist_tail_dirty = false;
    return true;
}
static void session_hist_reset(void) {     // 会话起头:一次性擦 16KB,之后纯追加(零擦写)
    if (!hist_lock()) return;
    (void)session_hist_reset_locked();
    hist_unlock();
}

// qwen_rt.c 复用入史与人物(2026-11-25 qwen realtime 落地):外衣不变,心脏可换
static void hist_append(uint8_t role, const char *txt);
static const char *sys_load(void);
void ds_hist_append(uint8_t role, const char *txt) { hist_append(role, txt); }
const char *ds_persona_text(void) { return sys_load(); }

static void hist_append(uint8_t role, const char *txt) {   // role: 0=维护者 1=鱼鱼 2=搭话(仅文字页,不进API史)
    char clean[DS_HIST_TXT_MAX + 64];    // 栈 1088B(单盒案:TXT_MAX=1024):调用方 ds_task 10240 / qw_task 8192 均够
                                          // 入史先剥 MD 标记,全屏文字页直读此史,不剥则页上仍见 ** ~~ 之类
    if (!txt || !hist_lock()) return;
    if (!hist_scan()) { hist_unlock(); return; }
    demo_stream_md_strip(txt, clean, sizeof(clean));
    txt = clean;
    size_t len = strlen(txt);
    if (len > DS_HIST_TXT_MAX) {
        len = DS_HIST_TXT_MAX;
        // 截断点可能落在汉字中间:查「被丢弃的第一个字节」是否为续字节,是则退到该字首字节。
        // 2026-11-24 踩坑:勿改成查 txt[len-1] 且无条件执行,那会把末尾完整汉字退成只剩首字节,
        // 服务端报 `invalid unicode code point`(HTTP 400)。
        while (len > 0 && (((unsigned char)txt[len]) & 0xC0) == 0x80) len--;
    }
    if (!len) { hist_unlock(); return; }                 // 空文本不占日志槽
    if (s_hist_tail_dirty) ESP_LOGW(TAG, "hist dirty tail, rotate before append");
    else if (s_hist_len + 3 + len > DS_HIST_SIZE) ESP_LOGW(TAG, "hist full, 重开(约40+轮一次)");
    if ((s_hist_tail_dirty || s_hist_len + 3 + len > DS_HIST_SIZE) &&
        !session_hist_reset_locked()) {
        hist_unlock();
        return;
    }
    uint8_t hdr[3] = { (uint8_t)(len & 0xFF), (uint8_t)(len >> 8), role };
    if (esp_partition_write(s_part, s_part->size - DS_HIST_SIZE + s_hist_len,
                            hdr, 3) != ESP_OK ||
        esp_partition_write(s_part, s_part->size - DS_HIST_SIZE + s_hist_len + 3,
                            txt, len) != ESP_OK) {
        ESP_LOGW(TAG, "hist write fail");
        s_hist_tail_dirty = true;
        hist_unlock();
        return;
    }
    s_hist_len += 3 + len;
    hist_unlock();
}

// mine=本任务私产的播放缓冲(可为 NULL)。2026-11-24 天机指出:旧任务被强先后若靠全局
// s_play 判归属,其指针已被新任务覆盖,旧那份 6KB 就永远没人删。改为各任务持有自己的指针,
// 收尾时只删 mine,并顺带摘掉全局引用(仅当全局仍指向它)。
static void turn_end(const char *status, StreamBufferHandle_t mine, bool answer_complete) {
    const bool superseded = (s_task_gen != s_gen);
    // 顺序要紧(2026-11-24 天机指出):①先摘全局指针 ②置 IDLE ③延时等 audio_task 退出
    // (它每 20ms 看一次 s_state,可能正卡在 xStreamBufferReceive 里)④最后才真删。
    // 先删后延时就是 use-after-free,轻则 panic、重则跳回屏保。
    tts_flash_writer_stopwait();
    if (s_play == mine) s_play = NULL;
    s_tts_ring_on = false;
    s_fw_exited = true;
    mimo_fr_reset_positions(&s_tts_ring);
    mimo_play_gate_init(&s_play_gate, 0);
    s_tts_hold = false;
    s_tts_hold_us = 0;
    s_play_gate.upstream_done = true;
    if (!superseded) s_state = DS_IDLE;
    vTaskDelay(pdMS_TO_TICKS(50));
    if (mine) vStreamBufferDelete(mine);
    if (superseded) {                        // 已被新一轮取代:不碰全局状态与上屏
        ESP_LOGW(TAG, "turn_end superseded gen=%u!=%u free=%u maxblk=%u",
                 (unsigned)s_task_gen, (unsigned)s_gen,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        return;
    }
    const bool failed = status && *status;
    if (failed || !answer_complete) demo_stream_msg_clear();   // 成功完整答话留屏;失败/半残轮仍清
    demo_stream_ds_heap(false);             // 复原推流缓冲须在解暂停之前(rgb 模式不依赖,失败也不死)
    // 维护者 2026-11-20 令:不再自动续录——答完即回「对话」,按 OK 才录下一轮(会话记忆保留至长按挂断)
    stream_set_paused(false);
    if (status && *status) {
        demo_stream_ds_notify(0, status);
        demo_stream_ds_notify(3, status);    // 失败原因上台词卡且标红(2026-11-25):与答话一眼可分
    } else demo_stream_ds_notify(0, "");
    ESP_LOGI(TAG, "turn end free=%u hwm=%u reason=%s", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), (unsigned)uxTaskGetStackHighWaterMark(NULL),
             (status && *status) ? status : "ok");
    // 延时埋点:单轮汇总。各段缺一即显 -1(打断/失败轮次安全跳过)
    if (s_lat_stop_us) {
        ESP_LOGI(TAG, "lat total=%lldms asr=%lld chat=%lld voice=%lld%s",
                 (long long)((esp_timer_get_time() - s_lat_stop_us) / 1000),
                 s_lat_asr_us ? (long long)((s_lat_asr_us - s_lat_stop_us) / 1000) : -1LL,
                 (s_lat_chat_us && s_lat_asr_us) ? (long long)((s_lat_chat_us - s_lat_asr_us) / 1000) : -1LL,
                 (s_lat_voice_us && s_lat_chat_us) ? (long long)((s_lat_voice_us - s_lat_chat_us) / 1000) : -1LL,
                 status && *status ? " (fail)" : "");
        s_lat_stop_us = 0;   // 轮毕清零,下轮重计
    }
}

static void fail(const char *why, StreamBufferHandle_t mine) {
    ESP_LOGW(TAG, "turn fail: %s free=%u", why,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    turn_end(why, mine, false);
}

// 2026-12-01 爵士令:HTTP 码译人话。401/402/403 与欠费特征(响应体 Insufficient/Balance/Quota)=key 失效或欠费;
// 负码=连不上;5xx=服务开小差;余码留码备查。前缀「识别/对话/播报」标阶段,与卡上六态一致。
// body 仅 ASR/chat 非 200 时有料(TTS 不回传),无料传 NULL。
static void ds_fail_text(char *m, size_t cap, const char *stage, int code, const char *body) {
    const char *why = NULL;
    bool key_bad = (code == 401 || code == 402 || code == 403);
    if (!key_bad && code != 200 && body &&          // 只查错误体:200 的正文可能含用户原话
        (strstr(body, "nsufficient") || strstr(body, "alance") || strstr(body, "uota")))
        key_bad = true;                        // 欠费特征:服务端错误文案里的余额/配额字样
    if (key_bad)      why = (s_asr == ASR_DS && s_llm == LLM_DS) ?
                             "key不管用了,检查是不是欠费或失效" : "key无效";
    else if (code == 429 || (body && strstr(body, "1305"))) why = "服务器繁忙,稍后再试";
    else if (code == 200 && body && !body[0]) why = "服务没答出来,稍后再试";
    else if (code < 0) why = "连不上服务器,检查网络或 key";
    else if (code >= 500) why = "服务开小差,稍后再试";
    if (why) snprintf(m, cap, "%s:%s", stage, why);
    else      snprintf(m, cap, "%s出错了(%d),稍后再试", stage, code);
}

ds_state_t ds_state(void) { return s_state; }
uint32_t ds_play_rate(void) { return s_play_rate; }

bool ds_ready(void) {
    // 2026-11-26 隔离(维护者令):qwen-only 且 qkey 已配,DS 全链不起——
    // selftest/录音/上云一并休眠,堆不并发。qkey 缺时退回双链兜底(勿成砖)。
    extern int prov_linkmode(void);
    if (prov_linkmode() == 2) {
        char qk[8] = "";
        if (prov_get("qkey", qk, sizeof(qk)) > 0 && qk[0]) return false;
    }
    if (!s_inited) {
        s_inited = true;
        core_init_once();
        char nk[160] = "";
        int nklen = prov_get("dkey", nk, sizeof(nk));      // 配网页存的 key 优先
        const char *key = (nklen > 0) ? trim_ws(nk) : CONFIG_DEEPSEEK_API_KEY;
        if (strlen(key) > 0)
            snprintf(s_auth, sizeof(s_auth), "Bearer %s", key);

        // item75:NVS skey → CONFIG_SF_API_KEY
        char sk[160] = "", ck[160] = "";
        const char *nvs_sk = NULL, *cfg_sk = NULL;
        if (prov_get("skey", sk, sizeof(sk)) > 0) nvs_sk = trim_ws(sk);
        snprintf(ck, sizeof(ck), "%s", CONFIG_SF_API_KEY);
        if (ck[0]) cfg_sk = trim_ws(ck);
        int ssrc = sf_pick_key_src(nvs_sk, cfg_sk);
        if (ssrc) {
            const char *use = (ssrc == 1) ? nvs_sk : cfg_sk;
            snprintf(s_sf_auth, sizeof(s_sf_auth), "Bearer %s", use);
        } else {
            if ((nvs_sk && nvs_sk[0]) || (cfg_sk && cfg_sk[0]))
                ESP_LOGW(TAG, "SiliconFlow key shape invalid");
        }
        // item90:面壁/商汤 key(智谱已下线,jkey 旧值留 NVS 不读)
        char mbk[256] = "", snk[256] = "";
        if (prov_get("mbkey", mbk, sizeof(mbk)) > 0) {
            const char *k = trim_ws(mbk);
            if (key_ok(k)) snprintf(s_mb_auth, sizeof(s_mb_auth), "Bearer %s", k);
            else if (k[0]) ESP_LOGW(TAG, "modelbest key shape invalid");
        }
        if (prov_get("snkey", snk, sizeof(snk)) > 0) {
            const char *k = trim_ws(snk);
            if (key_ok(k)) snprintf(s_sn_auth, sizeof(s_sn_auth), "Bearer %s", k);
            else if (k[0]) ESP_LOGW(TAG, "sensenova key shape invalid");
        }
        // item84:ASR/LLM 各自选路;未知值一律默认免费链
        char rv[16] = "";
        prov_get("aprov", rv, sizeof(rv));
        {   char *ar = trim_ws(rv);
            s_asr = !strcmp(ar, "mg") ? ASR_MGW : (sf_asr_pick(ar) ? ASR_DS : ASR_SF);
        }
        rv[0] = 0;
        prov_get("lprov", rv, sizeof(rv));
        switch (sf_llm_pick(trim_ws(rv))) {
        case 1: s_llm = LLM_MB; break;
        case 2: s_llm = LLM_SN; break;
        case 3: s_llm = LLM_DS; break;
        case 4: s_llm = LLM_LAN; break;
        default: s_llm = LLM_SF;
        }
        if (s_part) {
            size_t cap = (size_t)CONFIG_DEEPSEEK_MAX_REC_S * DS_SR * 2;
            s_rec_max = (cap < s_part->size) ? cap : s_part->size;
            ESP_LOGI(TAG, "ready: pcm %zuKB asr=%s llm=%s sfsrc=%s",
                     s_part->size / 1024,
                     s_asr == ASR_SF ? "siliconflow" : (s_asr == ASR_MGW ? "magpie" : "deepseek"),
                     s_llm == LLM_SF ? "siliconflow" : s_llm == LLM_MB ? "modelbest" :
                     s_llm == LLM_SN ? "sensenova" : s_llm == LLM_DS ? "deepseek" : "lan",
                     ssrc == 1 ? "nvs" : ssrc == 2 ? "config" : "none");
        }
        if (!s_part) ESP_LOGW(TAG, "pcm partition missing, feature off");
    }
    char mgw_t[160] = "", mgw_k[256] = "";
    prov_get("mgw_url", mgw_t, sizeof(mgw_t));
    prov_get("mgw_key", mgw_k, sizeof(mgw_k));
    const bool mgw_ok = mgw_t[0] != 0 && trim_ws(mgw_k)[0] != 0;
    const bool asr_ok = (s_asr == ASR_SF) ? s_sf_auth[0] != 0
                      : (s_asr == ASR_MGW) ? mgw_ok : s_auth[0] != 0;
    const bool llm_ok = (s_llm == LLM_SF) ? s_sf_auth[0] != 0
                      : (s_llm == LLM_MB) ? s_mb_auth[0] != 0
                      : (s_llm == LLM_SN) ? s_sn_auth[0] != 0
                      : (s_llm == LLM_DS) ? s_auth[0] != 0 : true;   // lan:magpie 留空兜底到 SF/DS
    return asr_ok && llm_ok && s_part != NULL;
}

// ── 录音:audio_task 每 40ms 喂一块;写前按需擦 4KB 段 ──
bool ds_feed_mic(const int16_t *pcm, size_t bytes) {
    if (s_state != DS_REC || !s_part) return false;
    lock();
    if (s_state != DS_REC) { unlock(); return false; }   // 与 turn_stop/abort 竞态兜底
    if (s_rec_off + bytes > s_rec_max) { unlock(); ds_turn_stop(); return false; }
    // 擦除领先写指针:跨界写之前把涉及的 4KB 段擦好(erase ~45ms < I2S DMA 垫 90ms)
    size_t end = s_rec_off + bytes;
    while (s_erased_to < ((end + 4095) & ~4095UL) && s_erased_to < s_part->size) {
        if (esp_partition_erase_range(s_part, s_erased_to, 4096) != ESP_OK) {
            unlock(); fail("录音写flash失败", NULL); return false;
        }
        s_erased_to += 4096;
    }
    if (esp_partition_write(s_part, s_rec_off, pcm, bytes) != ESP_OK) {
        unlock(); fail("录音写flash失败", NULL); return false;
    }
    s_rec_off += bytes;
    s_rec_len = s_rec_off;
    bool full = (s_rec_off >= s_rec_max);
    unlock();
    if (full) ds_turn_stop();               // 录满自动上云
    static int s_feed_cnt;
    if (++s_feed_cnt >= 50) {                // ~2s 一行:证明录音通路活着
        s_feed_cnt = 0;
        ESP_LOGI(TAG, "rec off=%u free=%u", (unsigned)s_rec_off,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    }
    return true;
}

bool ds_play_drain_starved(void) { return s_drain_starved; }

size_t ds_play_drain(uint8_t *dst, size_t cap) {
    if (s_state != DS_PLAY) return 0;
    size_t avail, got = 0;
    if (s_tts_ring_on) {
        avail = tts_buffered_avail();
#if DS_TTS_HOLD_ENABLE
        int64_t now_us = esp_timer_get_time();
        if (s_tts_hold) {
            int64_t held = now_us - s_tts_hold_us;
            if (avail < DS_TTS_HOLD_RESUME && held < DS_TTS_HOLD_MAX_US) {
                if ((++s_diag_hold % 25u) == 1u)
                    ESP_LOGW(TAG, "mimo hold avail=%u held=%dms need=%u",
                             (unsigned)avail, (int)(held / 1000), (unsigned)DS_TTS_HOLD_RESUME);
                return 0;
            }
            s_tts_hold = false;
            ESP_LOGI(TAG, "mimo resume avail=%u held=%dms", (unsigned)avail, (int)(held / 1000));
        }
#endif
        bool was_primed = s_play_gate.primed;
        if (!mimo_play_gate_allow(&s_play_gate, avail)) {
            // 起播前/瞬时欠载:audio_task 垫 20ms 数字静音。每 ~0.5s 一行,便于串口一眼分清
            // 「等缓冲」与「死循环」;这里是正常保护,不是错误。
            if ((++s_diag_starve % 25u) == 1u)
                ESP_LOGW(TAG, "mimo play wait avail=%u primed=%d up=%d w=%u r=%u",
                         (unsigned)avail, (int)s_play_gate.primed,
                         (int)s_play_gate.upstream_done,
                         (unsigned)s_tts_ring.wpos, (unsigned)s_tts_ring.rpos);
            return 0;
        }
        if (!was_primed && !s_play_gate.upstream_done)
            ESP_LOGI(TAG, "mimo gate open avail=%u (%ums)",
                     (unsigned)avail, (unsigned)(avail / 48));
        s_drain_starved = false;
        while (got + 2 <= cap) {
            int16_t x;
            if (!tts_read_stretched(&x)) { s_drain_starved = true; break; }
            dst[got] = (uint8_t)x;
            dst[got + 1] = (uint8_t)((uint16_t)x >> 8);
            got += 2;
        }
#if DS_TTS_HOLD_ENABLE
        if (s_drain_starved && !s_play_gate.upstream_done && avail < DS_TTS_HOLD_LOW) {
            s_tts_hold = true;
            s_tts_hold_us = esp_timer_get_time();
            ESP_LOGW(TAG, "mimo hold start avail=%u", (unsigned)avail);
        }
#endif
        if (s_tts_ring.io_error && !s_diag_ioerr) {
            s_diag_ioerr = true;
            ESP_LOGW(TAG, "mimo flash read fail w=%u r=%u",
                     (unsigned)s_tts_ring.wpos, (unsigned)s_tts_ring.rpos);
        }
        int64_t now = esp_timer_get_time();
        if (got && now - s_diag_play_us > 500000) {   // ~0.5s 一行:ring/gate 现场
            s_diag_play_us = now;
            ESP_LOGI(TAG, "mimo play avail=%uKB w=%u r=%u up=%d err=%d",
                     (unsigned)(avail / 1024), (unsigned)s_tts_ring.wpos,
                     (unsigned)s_tts_ring.rpos, (int)s_play_gate.upstream_done,
                     (int)s_tts_ring.io_error);
        }
    } else {
        if (!s_play) return 0;
        avail = xStreamBufferBytesAvailable(s_play);
        if (!mimo_play_gate_allow(&s_play_gate, avail)) return 0;
        got = xStreamBufferReceive(s_play, dst, cap, 0);
    }
    // 延时埋点:板端首帧实际出声(消费端首取非空,随后即写 I2S)
    if (got && s_lat_chat_us && !s_lat_voiced_logged) {
        s_lat_voiced_logged = true;
        s_lat_voice_us = esp_timer_get_time();
        ESP_LOGI(TAG, "lat seg_voice=%lldms first_voice+%lldms",
                 (long long)((s_lat_voice_us - s_lat_chat_us) / 1000),
                 s_lat_stop_us ? (long long)((s_lat_voice_us - s_lat_stop_us) / 1000) : -1LL);
    }
    return got;
}


void ds_turn_start(void) {
    if (!ds_ready()) {
        // 2026-12-01 爵士令:人话上卡标红;此时 IDLE,写 s_msg 安全
        demo_stream_ds_notify(0, "没填key,进设定页填了才能聊");
        demo_stream_ds_notify(3, "没填key,进设定页填了才能聊");
        return;
    }
    lock();
    if (s_state != DS_IDLE) {
        int st = (int)s_state;
        if (st == DS_PLAY) {
            // 维护者 2026-11-24 令:新一轮须立即打断旧 TTS,不等收尾。
            // PLAY 可强清:播放循环每 20ms 看 s_abort/state 即退;世代++ 后旧任务收尾
            // 不再删 s_play、不改 s_state,故不会误伤新一轮。
            s_abort = true;
            s_gen++;
            s_state = DS_IDLE;
            unlock();
            ESP_LOGW(TAG, "preempt PLAY gen=%u", (unsigned)s_gen);
            vTaskDelay(pdMS_TO_TICKS(60));       // 给旧任务一瞬看 abort 早退,不阻塞按键
            lock();
        } else {
            // THINK 不可强清:旧 ds_task 还握着 TLS 与请求体,强起会出现两个任务争音频与历史缓冲。
            unlock();
            ESP_LOGW(TAG, "turn_start busy state=%d (THINK,不可强清)", st);
            // 2026-12-01 爵士令:人话。kind=0 only——s_msg 此刻是用户原话,覆写即吃字;
            // 卡面「识别中/思考中」本身已是她在忙的明证。
            demo_stream_ds_notify(0, "她正想着呢,说完再按");
            return;
        }
    }
    demo_stream_msg_clear();                // 新一轮起录:旧卡文案先收干净(含被取代的上一轮)
    s_rec_off = s_rec_len = s_erased_to = 0;
    s_abort = false;
    s_state = DS_REC;
    unlock();
    ESP_LOGI(TAG, "turn_start: free=%u maxblk=%u", 
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    stream_set_paused(true);                // 让 WiFi/CPU 给语音链路
    demo_stream_ds_notify(0, "按住说话,松手发送(长按挂断)");
    ESP_LOGI(TAG, "rec start free=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
}

void ds_turn_stop(void);                    // 前向:下面 ds_task 原型要用

bool ds_session_active(void) { return s_session; }

// 全页浏览(维护者 2026-11-20 定):把 flash 会话史拼成折行文本;身份只用色标,勿写字样(维护者 2026-11-23)。
// 折行按显示宽:半角记 1、全角记 2,行宽取 DS_DOC_COLS(=24 半角≈12 个汉字,页宽 214÷17px)。
int ds_hist_doc(char *buf, size_t cap) {
    if (!buf || cap < 64) return -1;
    buf[0] = 0;
    bool copied = false;
    size_t off = 0;
    char *txt = malloc(DS_HIST_TXT_MAX + 1);      // 方案A:瞬态堆替 static(2048 后静态代价过大),用完即 free
    if (!txt) return -2;                          // 调用方映射「文字页内存不足」
    if (hist_lock()) {
        if (!s_hist_scanned) hist_scan();
        if (hist_ready() && s_hist_len) {
            size_t first = 0, pos = 0;
            const size_t newest_budget = (cap - 64) * 3 / 4;
            while (s_hist_len - first > newest_budget && pos + 3 <= s_hist_len) {
                uint8_t hdr[3];
                if (esp_partition_read(s_part, s_part->size - DS_HIST_SIZE + pos,
                                       hdr, 3) != ESP_OK) break;
                const size_t rl = hdr[0] | ((size_t)hdr[1] << 8);
                if (rl < 1 || rl > DS_HIST_TXT_MAX || pos + 3 + rl > s_hist_len) break;
                pos += 3 + rl;
                first = pos;
            }
            pos = first;
            while (pos + 3 <= s_hist_len && off < cap - 64) {
                uint8_t hdr[3];
                if (esp_partition_read(s_part, s_part->size - DS_HIST_SIZE + pos,
                                       hdr, 3) != ESP_OK) break;
                size_t rl = hdr[0] | ((size_t)hdr[1] << 8);
                if (rl < 1 || rl > DS_HIST_TXT_MAX || pos + 3 + rl > s_hist_len) break;
                if (esp_partition_read(s_part, s_part->size - DS_HIST_SIZE + pos + 3,
                                       txt, rl) != ESP_OK) break;
                txt[rl] = 0;
                if (memchr(txt, '\0', rl) || memchr(txt, 0xff, rl)) {
                    pos += 3 + rl;
                    continue;
                }
                const bool in_color = !hdr[2];
                const char *pre = in_color ? (off ? "\n#8FD6C0 " : "#8FD6C0 ") : (off ? "\n" : "");
                int w = snprintf(buf + off, cap - off, "%s", pre);
                if (w > 0) off += (size_t)w;
                int width = 0;
                for (size_t i = 0; i < rl && off + 16 < cap; ) {
                    unsigned char c = (unsigned char)txt[i];
                    size_t clen = (c < 0x80) ? 1 : (c < 0xE0) ? 2 : (c < 0xF0) ? 3 : 4;
                    if (clen > rl - i) clen = rl - i;
                    if (clen == 1 && c == '\n') {
                        if (in_color) buf[off++] = '#';
                        buf[off++] = '\n';
                        if (in_color) { memcpy(buf + off, "#8FD6C0 ", 8); off += 8; }
                        i++; width = 0; continue;
                    }
                    if (clen == 1 && c == '#') {
                        memcpy(buf + off, "\xEF\xBC\x83", 3); off += 3; i++; width += 2; copied = true; continue;
                    }
                    int cw = (c < 0x80) ? 1 : 2;
                    if (width + cw > DS_DOC_COLS) {
                        if (in_color) buf[off++] = '#';
                        buf[off++] = '\n';
                        if (in_color) { memcpy(buf + off, "#8FD6C0 ", 8); off += 8; }
                        width = 0;
                    }
                    memcpy(buf + off, txt + i, clen);
                    off += clen; i += clen; width += cw;
                    copied = true;
                }
                if (in_color && off + 2 < cap) buf[off++] = '#';
                pos += 3 + rl;
            }
        }
        hist_unlock();
    }
    free(txt);
    if (!copied) {
        snprintf(buf, cap, "会话还没有内容。\n按住 OK 说话开始。");
        off = strlen(buf);
    } else {
        buf[off] = 0;
    }
    ESP_LOGI(TAG, "doc %uB", (unsigned)off);       // 不打印私人会话内容
    return (int)off;
}

void ds_hangup(void) {                      // 长按 OK(B 案):挂断会话,清上下文
    if (!s_session && ds_state() == DS_IDLE) return;
    demo_stream_msg_clear();
    s_session = false;
    s_abort = true;
    if (ds_state() == DS_REC) {
        lock();
        if (s_state == DS_REC) s_state = DS_IDLE;
        unlock();
        stream_set_paused(false);
        demo_stream_ds_notify(0, "已挂断,按住说话开新会话");
        ESP_LOGI(TAG, "session 挂断(REC 中)");
        return;
    }
    // THINK/PLAY:等 ds_task 看 abort 自行收尾(最多 2s)
    for (int i = 0; i < 20 && ds_state() != DS_IDLE; i++) vTaskDelay(pdMS_TO_TICKS(100));
    demo_stream_ds_notify(0, "已挂断,按住说话开新会话");
    ESP_LOGI(TAG, "session 挂断");
}

void ds_turn_abort(void) {
    if (s_state == DS_IDLE) return;
    s_abort = true;
    if (s_state == DS_REC) {
        lock();
        if (s_state == DS_REC) s_state = DS_IDLE;
        unlock();
        stream_set_paused(false);
        demo_stream_ds_notify(0, "");
        return;
    }
    // THINK/PLAY:等 ds_task 自己收尾。2026-11-24 由 2s 缩到 300ms:本函数在按键回调里跑,
    // 阻塞 2 秒会吞掉后续按键事件;收不回来就交给 ds_turn_start 出声提示,不再死等。
    for (int i = 0; i < 3 && s_state != DS_IDLE; i++) vTaskDelay(pdMS_TO_TICKS(100));
    if (s_state != DS_IDLE) {
        // 2026-11-25 维护者准:看门狗喊停 300ms 任务仍不退(卡在一次传输超时里),强制复位状态。
        // s_gen++ 让旧任务收尾走 superseded 分支:只删它自己的缓冲,不碰状态/上屏/不动新轮。
        lock();
        s_gen++;
        s_abort = true;
        s_state = DS_IDLE;
        unlock();
        demo_stream_msg_clear();                       // 卡住的「识别中」立刻下屏
        demo_stream_ds_notify(3, "网络超时,重说一遍");   // 红字告知,不再静默卡住
        ESP_LOGW(TAG, "abort force idle gen=%u free=%u", (unsigned)s_gen,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    }
}

// ── HTTP 小件 ──
// 2026-12-06 硅基流动 TLS 0x4290 排查:包一层 verify 回调,把每次证书校验的
// 深度/标志/subject+issuer 的 DER 头打出来,定位到底是哪一环验签失败。
extern int esp_crt_verify_callback(void *buf, mbedtls_x509_crt *crt, const int depth, uint32_t *flags);
static int s_vrfy_log(void *buf, mbedtls_x509_crt *crt, int depth, uint32_t *flags) {
    char sb[160], ib[160];
    mbedtls_x509_dn_gets(sb, sizeof(sb), &crt->subject);
    mbedtls_x509_dn_gets(ib, sizeof(ib), &crt->issuer);
    int r = esp_crt_verify_callback(buf, crt, depth, flags);
    if (r != 0) {
        unsigned char dg[32];
        mbedtls_sha256(crt->raw.p, crt->raw.len, dg, 0);
        ESP_LOGW(TAG, "crtverify FAIL d=%d fl=%lx subj=%.120s iss=%.120s rc=%d fp=%02x%02x%02x%02x rawlen=%u",
                 depth, (unsigned long)*flags, sb, ib, r,
                 dg[0], dg[1], dg[2], dg[3], (unsigned)crt->raw.len);
    }
    return r;
}
static esp_err_t crt_attach_log(void *conf) {
    esp_err_t r = esp_crt_bundle_attach(conf);
    if (r == ESP_OK) {
        mbedtls_ssl_config *c = (mbedtls_ssl_config *)conf;
        mbedtls_ssl_conf_verify(c, s_vrfy_log, NULL);
    }
    return r;
}

// 2026-11-25 批一:keep-alive。调用方持一只句柄穿起一轮的三个请求;open 成败与否,
// 收尾只许三式:http_close_done(成功:读尽才关,若服务端 keep-alive 则 close 是无操作,
// 连接留着复用)、http_abort(半途出错/打断:关死 transport,句柄仍可再 open)、
// http_cleanup(轮毕:析构)。ESP-IDF 无共享连接池,复用=同一个句柄上再 set_url+open;
// prepare() 每请求重置解析器与请求头,授权头不串。
static esp_http_client_handle_t http_make(void) {
    esp_http_client_config_t cfg = {
        .url = "https://" DS_HOST "/",
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = crt_attach_log,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) {
        ESP_LOGW(TAG, "http init fail free=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
        return NULL;
    }
    esp_http_client_set_header(h, "Authorization", s_auth);
    return h;
}

// *ph 上的下一次 open:url/ctype/len/timeout 全按参数覆盖,故旧请求状态不残留。
// 2026-12-06 按住说话连不上根修之二:esp_http_client 的 timeout_ms 只管 poll_select,
// poll 说可写/可读之后 mbedtls 里的 send()/recv() 走的是阻塞 socket,对端停读或
// TLS 记录半包即永久挂死(selftest 实测 body sent 卡 60s+)。esp_http_client 不暴露
// socket fd,这里扫 lwIP 小 fd 段,给所有对端 :443 的 TCP socket 补 SO_SNDTIMEO/
// SO_RCVTIMEO——lwIP 原生支持,超时后 send/recv 返回 EAGAIN,上层按既有错误路径兜底。
// ms 随阶段变:写阶段收紧(对端停读要快败),读阶段用请求原超时。
static void http_arm_timeouts(int ms) {
    struct timeval tv = { .tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000 };
    for (int fd = 0; fd < 16; fd++) {
        int type = 0; socklen_t olen = sizeof(type);
        if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &olen) < 0 || type != SOCK_STREAM)
            continue;
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        if (getpeername(fd, (struct sockaddr *)&peer, &plen) < 0 ||
            peer.sin_family != AF_INET || peer.sin_port != htons(443))
            continue;
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }
}

static int s_to_ms = 20000;                    // 本请求的读超时,写阶段临时收紧后要还原

static esp_http_client_handle_t http_open_auth(esp_http_client_handle_t *ph, const char *url,
                                               const char *ctype, int content_len, int timeout_ms,
                                               const char *auth) {
    if (!*ph) { *ph = http_make(); if (!*ph) return NULL; }
    esp_http_client_handle_t h = *ph;
    if (auth) esp_http_client_set_header(h, "Authorization", auth);
    else esp_http_client_delete_header(h, "Authorization");
    esp_http_client_set_url(h, url);
    esp_http_client_set_header(h, "Content-Type", ctype);
    esp_http_client_set_timeout_ms(h, timeout_ms);
    s_to_ms = timeout_ms;
    ESP_LOGI(TAG, "open free=%u maxblk=%u", 
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    esp_err_t oe = esp_http_client_open(h, content_len);
    if (oe != ESP_OK) {
        // 2026-12-06 按住说话连不上修:握手期堆瞬时不够(MBEDTLS_MPI_ALLOC_FAILED→
        // 证书验签 0x4290)是间歇性的,close 重开一次全新握手再判死。
        ESP_LOGW(TAG, "http open retry once after %s", esp_err_to_name(oe));
        esp_http_client_close(h);
        esp_http_client_set_url(h, url);
        if (auth) esp_http_client_set_header(h, "Authorization", auth);
        esp_http_client_set_header(h, "Content-Type", ctype);
        oe = esp_http_client_open(h, content_len);
    }
    if (oe != ESP_OK) {
        // 2026-11-24:失败须留痕。此前静默 return NULL,白耗一轮排查分不清是堆还是网络。
        // 2026-11-25:close 而非 cleanup——句柄留给下一轮重建连接,本轮失败由调用方报错。
        ESP_LOGW(TAG, "http open fail %s errno=%d(%s) free=%u maxblk=%u",
                 esp_err_to_name(oe), errno, strerror(errno),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        // 2026-12-06 硅基 connect 超时排查:把解析到的 A 记录打出来,看是不是
        // DNS 给了不同 ALB 节点(部分节点从本网段不通)。
        {
            const char *hs = strstr(url, "://");
            char host[96]; int hl = 0;
            if (hs) {
                hs += 3;
                while (hs[hl] && hs[hl] != '/' && hl < (int)sizeof(host) - 1) { host[hl] = hs[hl]; hl++; }
                host[hl] = 0;
                struct addrinfo hints = {0}, *res = NULL;
                hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
                if (getaddrinfo(host, NULL, &hints, &res) == 0) {
                    char ips[192] = {0}; size_t io = 0;
                    for (struct addrinfo *ai = res; ai && io < sizeof(ips) - 20; ai = ai->ai_next) {
                        struct sockaddr_in *sin = (struct sockaddr_in *)ai->ai_addr;
                        io += snprintf(ips + io, sizeof(ips) - io, "%s ", inet_ntoa(sin->sin_addr));
                    }
                    ESP_LOGW(TAG, "dns %s -> %s", host, ips);
                    // 再补一刀:对首个 IP 做裸 TCP connect(5s),分清是网络层不通
                    // 还是 TLS/HTTP 层卡死。
                    if (res) {
                        struct sockaddr_in *sin = (struct sockaddr_in *)res->ai_addr;
                        int s = socket(AF_INET, SOCK_STREAM, 0);
                        if (s >= 0) {
                            struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
                            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
                            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                            sin->sin_port = htons(443);
                            int64_t t0 = esp_timer_get_time();
                            int cr = connect(s, (struct sockaddr *)sin, sizeof(*sin));
                            ESP_LOGW(TAG, "tcp443 %s -> %s (%dms)",
                                     inet_ntoa(sin->sin_addr), cr == 0 ? "OK" : strerror(errno),
                                     (int)((esp_timer_get_time() - t0) / 1000));
                            close(s);
                        }
                    }
                    freeaddrinfo(res);
                }
            }
        }
        esp_http_client_close(h);
        return NULL;
    }
    http_arm_timeouts(timeout_ms);
    return h;
}

static esp_http_client_handle_t http_open(esp_http_client_handle_t *ph, const char *url,
                                          const char *ctype, int content_len, int timeout_ms) {
    return http_open_auth(ph, url, ctype, content_len, timeout_ms, s_auth);
}

// 半途放弃(错误/打断):连接不可用,关死防数据串流;句柄保留供重建。
static void http_abort(esp_http_client_handle_t h) {
    if (h) esp_http_client_close(h);
}

// 复用规则:正文读尽(esp_http_client_read 返回 0)后不关,下一轮 open 检测 state 仍
// 活着即跳过握手;半途放弃(错误/打断/未读尽)一律 esp_http_client_close 关死 transport。
// 关死后句柄仍在,下次 open 自动重建连接——故无 http_close_done:成功=什么都不做。
static void http_cleanup(esp_http_client_handle_t h) {
    if (h) esp_http_client_cleanup(h);
}

// 全请求总时限(2026-12-06 按住说话连不上修):timeout_ms 只管单次 transport 读写,
// 写循环(esp_http_client_write 内部 while)与读循环各自可无限续命,曾致 selftest
// 在 'conn free' 后挂死 60s+。dl=esp_timer_us 绝对上限,超即 abort 关死连接交上层兜底。
static int64_t http_deadline_ms(int timeout_ms) {
    return esp_timer_get_time() / 1000 + timeout_ms + 10000;   // +10s 宽限:握手已含在 open 内
}
static bool http_stalled(int64_t dl, const char *tag) {
    if (esp_timer_get_time() / 1000 < dl) return false;
    ESP_LOGW(TAG, "%s: request deadline hit, abort", tag);
    return true;
}

static int http_write_all(esp_http_client_handle_t h, const void *buf, size_t len,
                          int64_t dl, const char *tag) {
    // 2026-12-06 写挂死根修:esp_http_client_write 内部 while 可把一次调用拖成
    // 分钟级(trickle 也算进展,外层 dl 永远轮不到)。写阶段 timeout 收紧到 4s,
    // 并把单次调用限 1KB,让 http_stalled 在块间生效;读阶段由 http_read_begin 还原。
    enum { WRITE_TO_MS = 6000, WRITE_CHUNK = 1024 };
    esp_http_client_set_timeout_ms(h, WRITE_TO_MS);
    http_arm_timeouts(WRITE_TO_MS);
    const uint8_t *p = buf; size_t off = 0;
    while (off < len) {
        if (s_abort || http_stalled(dl, tag)) { http_abort(h); return -1; }
        size_t chunk = len - off < WRITE_CHUNK ? len - off : WRITE_CHUNK;
        int n = esp_http_client_write(h, (const char *)p + off, (int)chunk);
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

// 读阶段入口:还原请求级 timeout(写阶段被收紧过),socket 读超时同步还原。
static void http_read_begin(esp_http_client_handle_t h) {
    esp_http_client_set_timeout_ms(h, s_to_ms);
    http_arm_timeouts(s_to_ms);
}

// 收响应到 resp(≤cap-1,补 0)。返回 HTTP 状态码;负数=传输失败。
// 非 200 也收 body 并打日志:DeepSeek 的 400 带原因,丢了它就是瞎子。
// 2026-11-25 批一:不再自拆句柄。正文读尽且非打断即保留连接(keep-alive 复用);
// 半途/未读尽才 http_abort 关死,由调用方继续收尾。句柄析构统一在轮毕。
static int http_read_resp(esp_http_client_handle_t h, char *resp, size_t cap,
                          int64_t dl, const char *tag) {
    http_read_begin(h);
    if (esp_http_client_fetch_headers(h) < 0) { http_abort(h); return -1; }
    if (http_stalled(dl, tag)) { http_abort(h); return -1; }
    int code = esp_http_client_get_status_code(h);
    size_t off = 0;
    bool eof = false, aborted = false;
    while (off < cap - 1) {
        int n = esp_http_client_read(h, resp + off, cap - 1 - off);
        if (n <= 0) { eof = (n == 0); break; }
        if (s_abort) { aborted = true; break; }              // 叫停即退(维护者 11-25)
        if (http_stalled(dl, tag)) { http_abort(h); return -1; }
        off += (size_t)n;
    }
    resp[off] = 0;
    if (!eof && !aborted) {                      // 读满即可能被截断:再探 1 字节,确证才报
        char c;
        int n = esp_http_client_read(h, &c, 1);
        if (n > 0)
            ESP_LOGW(TAG, "resp TRUNCATED at cap=%u: content 可能被截掉", (unsigned)cap);
        eof = (n == 0);
    }
    if (!eof) {                                  // 未读尽(打断/截断/传输错):连接不可复用
        http_abort(h);
        if (aborted) return -1;
    }
    if (code != 200)
        ESP_LOGW(TAG, "HTTP %d body: %.160s", code, resp);
    return code;
}

// 网搜取证扫描(2026-12-02 幻觉根修):流内字节级匹配 "queries"/"annotations",
// 出现即记旗——证明本轮真调了搜索(不是凭记忆)。与正文提取同滚动窗口,零额外堆。
static int s_ws_match_q, s_ws_match_a;          // 匹配进度
static bool s_ws_hit_queries, s_ws_hit_annotations;
static chat_meta_scan_t s_chat_meta;             // finish_reason/reasoning_tokens 流式扫描
static inline void ws_scan_reset(void) { s_ws_match_q = s_ws_match_a = 0; s_ws_hit_queries = s_ws_hit_annotations = false; }
static inline void ws_scan_byte(unsigned char c) {
    static const char P_Q[] = "queries", P_A[] = "annotations";
    if (!s_ws_hit_queries) {
        if (c == (unsigned char)P_Q[s_ws_match_q]) { if (++s_ws_match_q == 7) s_ws_hit_queries = true; }
        else { s_ws_match_q = (c == 'q') ? 1 : 0; }
    }
    if (!s_ws_hit_annotations) {
        if (c == (unsigned char)P_A[s_ws_match_a]) { if (++s_ws_match_a == 11) s_ws_hit_annotations = true; }
        else { s_ws_match_a = (c == 'a') ? 1 : 0; }
    }
}

// 边读边抽 "content" 的正文字节流提取(2026-11-24)。
// 起因:联网搜索轮响应实测 27~49KB,`server_tool_calls`/摘要排在 content 之前,4KB、8KB 固定缓冲
// 都只能追着加,且位置随内容浮动。本函数用 1KB 滚动窗口找 `"content":"`,找到后按 JSON 规则
// 反转义取出,遇未转义引号即止;其余读尽即弃。堆占用与响应长度无关。
// 返回 0=取到正文(可能为空串), -1=未找到或传输失败。
static int http_read_content(esp_http_client_handle_t h, char *out, size_t cap,
                             int64_t dl, const char *tag) {
    http_read_begin(h);
    // 2026-11-24 真机:直接找 "content":" 会命中 server_tool_calls 里的摘要字段,屏上吐一串 JSON。
    // 故先等顶层 "choices" 出现,再从其后找 "content":"——答话必在 choices 内,摘要必在其前。
    static const char K_CH[] = "\"choices\"";
    static const char K_CT[] = "\"content\":\"";
    #define KL_C ((int)sizeof(K_CH) - 1)
    #define KL_T ((int)sizeof(K_CT) - 1)
    char win[1024 + 32];
    size_t keep = 0, o = 0;
    int in = 0;                                   // 0=找 choices 1=找 content 2=取值
    if (cap == 0) return -1;
    bool eof = false;
    ws_scan_reset();                              // 本轮取证清零(每 chat 调用一次)
    chat_meta_scan_reset(&s_chat_meta);            // 本轮 finish/reasoning 取证清零
    for (;;) {
        int n = esp_http_client_read(h, win + keep, (int)(sizeof(win) - keep));
        if (n <= 0) { eof = (n == 0); break; }
        if (s_abort) { http_abort(h); return -1; }   // 叫停即退(维护者 11-25),连接同时关死
        if (http_stalled(dl, tag)) { http_abort(h); return -1; }
        chat_meta_scan_feed(&s_chat_meta, win + keep, (size_t)n);   // 只喂新字节(keep 是旧尾巴)
        size_t len = keep + (size_t)n, i = 0;
        for (size_t s = 0; s < len; s++) ws_scan_byte((unsigned char)win[s]);   // 网搜取证扫描
        while (i < len) {
            if (in == 0) {
                if (len - i < (size_t)KL_C) break;
                if (memcmp(win + i, K_CH, (size_t)KL_C) == 0) { in = 1; i += (size_t)KL_C; continue; }
                i++;
                continue;
            }
            if (in == 1) {
                if (len - i < (size_t)KL_T) break;
                if (memcmp(win + i, K_CT, (size_t)KL_T) == 0) { in = 2; i += (size_t)KL_T; continue; }
                i++;
                continue;
            }
            unsigned char ch = (unsigned char)win[i];
            if (in == 3) { i++; continue; }              // 正文已得:余量只尽读不留(keep-alive)
            if (in == 2 && ch == '\\') {
                if (i + 1 >= len) break;                  // 转义跨块:留到下块
                char e = win[i + 1], d;
                switch (e) {
                case 'n': d = '\n'; break;
                case 'r': d = '\r'; break;
                case 't': d = '\t'; break;
                case 'b': case 'f': d = ' '; break;
                case 'u':
                    if (i + 6 < len) { i += 6; if (o + 1 < cap) out[o++] = '?'; continue; }
                    i = len;                              // \uXXXX 跨块:弃该字(罕见)
                    continue;
                default:  d = e; break;                    // \" \\ \/
                }
                if (o + 1 < cap) out[o++] = d;
                i += 2;
            } else if (in == 2 && ch == '"') {
                out[o] = 0;
                in = 3;                                   // 正文到手:继续读尽,连接才可复用
                i++;
            } else if (in == 2) {
                if (o + 1 < cap) out[o++] = (char)ch;
                i++;
            }
        }
        keep = len - i;
        if (keep >= sizeof(win)) keep = sizeof(win) - 1;
        memmove(win, win + len - keep, keep);
    }
    #undef KL_C
    #undef KL_T
    // 收尾(2026-11-25 批一):正文须读尽连接才可复用,未读尽一律关死(打断由调用方另判)。
    if (in != 3 || !eof) {                          // 正文没收尾/未读尽/传输错:不能复用
        http_abort(h);
        if (o > 0) { out[o] = 0; return 0; }
        ESP_LOGW(TAG, "content not found (no choices/content)");
        return -1;
    }
    out[o] = 0;
    ESP_LOGI(TAG, "content %u B: %.60s", (unsigned)o, out);
    return 0;
}

// ── JSON 小件(只取/只造本链路要的,不引解析库) ──
static void put32(uint8_t *p, uint32_t v) { p[0]=v; p[1]=v>>8; p[2]=v>>16; p[3]=v>>24; }
static void put16(uint8_t *p, uint16_t v) { p[0]=v; p[1]=v>>8; }
static void wav_hdr(uint8_t *h, uint32_t data, uint32_t sr) {
    memcpy(h, "RIFF", 4); put32(h+4, 36+data); memcpy(h+8, "WAVE", 4);
    memcpy(h+12, "fmt ", 4); put32(h+16, 16); put16(h+20, 1); put16(h+22, 1);
    put32(h+24, sr); put32(h+28, sr*2); put16(h+32, 2); put16(h+34, 16);
    memcpy(h+36, "data", 4); put32(h+40, data);
}

static size_t json_escape(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; in[i] && o + 6 < cap; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '"' || c == '\\') { out[o++]='\\'; out[o++]=c; }
        else if (c == '\n') { out[o++]='\\'; out[o++]='n'; }
        else if (c == '\r') { out[o++]='\\'; out[o++]='r'; }
        else if (c == '\t') { out[o++]='\\'; out[o++]='t'; }
        else if (c < 0x20) o += (size_t)sprintf(out + o, "\\u%04x", c);
        else out[o++] = c;                   // 中文按原生 UTF-8 直传
    }
    out[o] = 0;
    return o;
}

// shortcut: \uXXXX 不解码(正文中文实为原生 UTF-8,鲜见 \u);遇到置'?'。
// 转义后就地追加(2026-11-24):免开 2KB 静态转义缓冲,C3 无 PSRAM,.bss 与堆同争一块 DRAM。
static void json_escape_append(char *dst, size_t cap, size_t *off, const char *src) {
    for (size_t i = 0; src[i] && *off + 6 < cap; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') { dst[(*off)++] = '\\'; dst[(*off)++] = (char)c; }
        else if (c == '\n') { dst[(*off)++] = '\\'; dst[(*off)++] = 'n'; }
        else if (c == '\r') { dst[(*off)++] = '\\'; dst[(*off)++] = 'r'; }
        else if (c == '\t') { dst[(*off)++] = '\\'; dst[(*off)++] = 't'; }
        else if (c < 0x20) *off += (size_t)sprintf(dst + *off, "\\u%04x", c);
        else dst[(*off)++] = (char)c;
    }
}

static bool json_get_str(const char *js, const char *key, char *out, size_t cap) {
    char pat[40];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(js, pat);
    if (!p) return false;
    p += strlen(pat);
    size_t o = 0;
    while (*p && *p != '"' && o + 4 < cap) {
        if (*p == '\\') {
            p++;
            switch (*p) {
            case 'n': out[o++]='\n'; break;
            case 'r': out[o++]='\r'; break;
            case 't': out[o++]='\t'; break;
            case 'b': case 'f': out[o++]=' '; break;
            case 'u': if (p[1] && p[2] && p[3] && p[4]) p += 4; out[o++]='?'; break;
            default:  out[o++]=*p;         // \" \\ \/
            }
            p++;
        } else {
            out[o++] = *p++;
        }
    }
    out[o] = 0;
    return *p == '"';
}

// ── ASR:multipart 流式上传 flash 里的 PCM(不整读进内存) ──
// 2026-11-25 批二:超时 60s→20s(修复后上传 ~160KB/s,15 秒录音上限仅 ~2s,20s 十倍余量);
// 上传连续无进展自尽:esp_http_client_write 阻塞式,卡死 socket 会永远抱堆不放
// (真机前科:作废任务卡 TLS 写一分多钟、死抱 ~65KB)。8s 内一字节未出即弃连接自尽,
// 与 20s 超时叠加兜底:任何卡法最迟 20s 咽气。
#define DS_ASR_TIMEOUT   20000
#define DS_STALL_MS      8000
static int ds_asr(esp_http_client_handle_t *ph, char *resp, uint8_t *rd) {
    static const char pre[]  = "--dsb\r\nContent-Disposition: form-data; "
                               "name=\"file\"; filename=\"u.wav\"\r\n"
                               "Content-Type: audio/wav\r\n\r\n";
    static const char post[] = "\r\n--dsb--\r\n";
    uint8_t wav[44];
    wav_hdr(wav, (uint32_t)s_rec_len, DS_SR);
    int total = (int)(sizeof(pre)-1 + sizeof(wav) + s_rec_len + sizeof(post)-1);
    ESP_LOGI(TAG, "asr open total=%d free=%u", total, (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    esp_http_client_handle_t h = http_open(ph, DS_URL_ASR,
        "multipart/form-data; boundary=dsb", total, DS_ASR_TIMEOUT);
    if (!h) { ESP_LOGW(TAG, "asr open fail"); return -1; }
    ESP_LOGI(TAG, "asr conn free=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    int64_t dl = http_deadline_ms(DS_ASR_TIMEOUT);
    if (http_write_all(h, pre, sizeof(pre)-1, dl, "asr") ||
        http_write_all(h, wav, sizeof(wav), dl, "asr")) { http_abort(h); return -1; }
    int64_t stall_t0 = esp_timer_get_time();
    size_t stall_off = 0;
    for (size_t off = 0; off < s_rec_len; off += DS_READ_CAP) {
        size_t n = (s_rec_len - off < DS_READ_CAP) ? s_rec_len - off : DS_READ_CAP;
        if (esp_partition_read(s_part, off, rd, n) != ESP_OK ||
            http_write_all(h, rd, n, dl, "asr")) { http_abort(h); return -1; }
        vTaskDelay(pdMS_TO_TICKS(1));       // 让路 WiFi/TLS,免长写饿死低优先任务
        size_t done = off + n;
        if (done > stall_off) { stall_off = done; stall_t0 = esp_timer_get_time(); }
        else if (esp_timer_get_time() - stall_t0 > (int64_t)DS_STALL_MS * 1000) {
            // 批二·僵尸自尽:8 秒一字节未出,死循环重试无意义,弃连接并自尽
            ESP_LOGW(TAG, "asr STALL 自杀 up=%u/%u free=%u", (unsigned)done,
                     (unsigned)s_rec_len, (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
            http_abort(h); return -1;
        }
        if ((off % 65536) == 0)              // 原条件 (off&0x7FFF)==0x7FFF 对 4096 步长恒假(死代码)
            ESP_LOGI(TAG, "asr up=%u/%u free=%u", (unsigned)off, (unsigned)s_rec_len,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
        // 看门狗喊停要能打断上传:旧码不听,ds_turn_abort 白等 60s 传输超时(2026-11-25 审查)
        if (s_abort) { ESP_LOGW(TAG, "asr abort at up=%u/%u", (unsigned)off,
                                (unsigned)s_rec_len); http_abort(h); return -1; }
    }
    ESP_LOGI(TAG, "asr body sent, waiting resp free=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    if (http_write_all(h, post, sizeof(post)-1, dl, "asr")) { http_abort(h); return -1; }
    int rc = http_read_resp(h, resp, DS_RESP_CAP, dl, "asr");
    ESP_LOGI(TAG, "asr resp code=%d free=%u", rc, (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    return rc;
}

// item75:SiliconFlow ASR。multipart 先 model 后 file;PCM 仍从 flash 分区 1KB 流式读,不整段进 RAM。
static int sf_asr(esp_http_client_handle_t *ph, char *resp, uint8_t *rd) {
    char model[96];
    sf_model_pick("amodel", SF_ASR_MODEL_CFG, SF_ASR_MODEL_DEF, model, sizeof(model));
    char pre[288], post[32];
    size_t pre_len = sf_multipart_pre(pre, sizeof(pre), model, "u.wav");
    size_t post_len = sf_multipart_post(post, sizeof(post));
    if (!pre_len || !post_len) { ESP_LOGW(TAG, "sf asr multipart build fail"); return -1; }
    uint8_t wav[44];
    wav_hdr(wav, (uint32_t)s_rec_len, DS_SR);
    int total = (int)(pre_len + sizeof(wav) + s_rec_len + post_len);
    ESP_LOGI(TAG, "asr source=siliconflow model=%s total=%d free=%u", model, total,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    esp_http_client_handle_t h = http_open_auth(ph, SF_URL_ASR,
        "multipart/form-data; boundary=" SF_MULTIPART_BOUNDARY, total, DS_ASR_TIMEOUT, s_sf_auth);
    if (!h) { ESP_LOGW(TAG, "sf asr open fail"); return -1; }
    ESP_LOGI(TAG, "asr conn free=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    int64_t dl = http_deadline_ms(DS_ASR_TIMEOUT);
    if (http_write_all(h, pre, pre_len, dl, "sf asr") || http_write_all(h, wav, sizeof(wav), dl, "sf asr")) {
        http_abort(h); return -1;
    }
    int64_t stall_t0 = esp_timer_get_time();
    size_t stall_off = 0;
    for (size_t off = 0; off < s_rec_len; off += DS_READ_CAP) {
        size_t n = (s_rec_len - off < DS_READ_CAP) ? s_rec_len - off : DS_READ_CAP;
        if (esp_partition_read(s_part, off, rd, n) != ESP_OK ||
            http_write_all(h, rd, n, dl, "sf asr")) { http_abort(h); return -1; }
        vTaskDelay(pdMS_TO_TICKS(1));
        size_t done = off + n;
        if (done > stall_off) { stall_off = done; stall_t0 = esp_timer_get_time(); }
        else if (esp_timer_get_time() - stall_t0 > (int64_t)DS_STALL_MS * 1000) {
            ESP_LOGW(TAG, "sf asr STALL up=%u/%u", (unsigned)done, (unsigned)s_rec_len);
            http_abort(h); return -1;
        }
        if (s_abort) { http_abort(h); return -1; }
    }
    if (http_write_all(h, post, post_len, dl, "sf asr")) { http_abort(h); return -1; }
    int rc = http_read_resp(h, resp, DS_RESP_CAP, dl, "sf asr");
    ESP_LOGI(TAG, "sf asr resp code=%d free=%u", rc, (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    return rc;
}

// v1.8:magpie ASR——OpenAI /v1/audio/transcriptions 同构,复用 sf_asr 上传骨架,
// 只换 URL/auth/model(multipart 字段序 model→file 与 SF 一致,实测 magpie 认)。
static int mgw_asr(esp_http_client_handle_t *ph, char *resp, uint8_t *rd) {
    char mu[160], mk[256], auth[320], url[224];
    if (prov_get("mgw_url", mu, sizeof(mu)) <= 0 || prov_get("mgw_key", mk, sizeof(mk)) <= 0)
        return -1;
    const char *key = trim_ws(mk);
    if (!*key || magpie_url(url, sizeof(url), mu, "/v1/audio/transcriptions") < 0 ||
        snprintf(auth, sizeof(auth), "Bearer %s", key) >= (int)sizeof(auth)) return -1;
    char am[96] = "";
    prov_get("mgw_asr_model", am, sizeof(am));
    const char *model = trim_ws(am);
    if (!*model) model = MGW_ASR_MODEL;      // v1.8:空=内置默认,配网页可改
    char pre[320], post[32];
    size_t pre_len = sf_multipart_pre(pre, sizeof(pre), model, "u.wav");
    size_t post_len = sf_multipart_post(post, sizeof(post));
    if (!pre_len || !post_len) { ESP_LOGW(TAG, "mgw asr multipart build fail"); return -1; }
    uint8_t wav[44];
    wav_hdr(wav, (uint32_t)s_rec_len, DS_SR);
    int total = (int)(pre_len + sizeof(wav) + s_rec_len + post_len);
    ESP_LOGI(TAG, "asr source=magpie model=%s total=%d", model, total);
    esp_http_client_handle_t h = http_open_auth(ph, url,
        "multipart/form-data; boundary=" SF_MULTIPART_BOUNDARY, total, DS_ASR_TIMEOUT, auth);
    if (!h) { ESP_LOGW(TAG, "mgw asr open fail"); return -1; }
    int64_t dl = http_deadline_ms(DS_ASR_TIMEOUT);
    if (http_write_all(h, pre, pre_len, dl, "mgw asr") || http_write_all(h, wav, sizeof(wav), dl, "mgw asr")) {
        http_abort(h); return -1;
    }
    int64_t stall_t0 = esp_timer_get_time();
    size_t stall_off = 0;
    for (size_t off = 0; off < s_rec_len; off += DS_READ_CAP) {
        size_t n = (s_rec_len - off < DS_READ_CAP) ? s_rec_len - off : DS_READ_CAP;
        if (esp_partition_read(s_part, off, rd, n) != ESP_OK ||
            http_write_all(h, rd, n, dl, "mgw asr")) { http_abort(h); return -1; }
        vTaskDelay(pdMS_TO_TICKS(1));
        size_t done = off + n;
        if (done > stall_off) { stall_off = done; stall_t0 = esp_timer_get_time(); }
        else if (esp_timer_get_time() - stall_t0 > (int64_t)DS_STALL_MS * 1000) {
            ESP_LOGW(TAG, "mgw asr STALL up=%u/%u", (unsigned)done, (unsigned)s_rec_len);
            http_abort(h); return -1;
        }
        if (s_abort) { http_abort(h); return -1; }
    }
    if (http_write_all(h, post, post_len, dl, "mgw asr")) { http_abort(h); return -1; }
    int rc = http_read_resp(h, resp, DS_RESP_CAP, dl, "mgw asr");
    ESP_LOGI(TAG, "mgw asr resp code=%d", rc);
    return rc;
}

static int cloud_asr(esp_http_client_handle_t *ph, char *resp, uint8_t *rd) {
    if (s_asr == ASR_SF) return sf_asr(ph, resp, rd);
    if (s_asr == ASR_MGW) return mgw_asr(ph, resp, rd);
    ESP_LOGI(TAG, "asr source=deepseek");
    return ds_asr(ph, resp, rd);
}

// ── 人设:配网页可自定义(维护者 2026-11-23 开干令) ──
// 存 NVS prov/persona(UTF-8 原文,上限 DS_PERSONA_CAP 字节),留空或取不到即用内置默认大肥鱼。
// 开机首次用到时读一次进静态缓冲,之后恒定:system 段内容不变,KV 缓存命中率不受影响。
#define DS_PERSONA_CAP 2600                 // 四段自定义(背景360+性格750+口癖750+规矩600 + 标签)拼装上限
#define DS_PERSONA_KEY "persona"            // 旧版单段自定义(兼容读取)

// 内置 A:傲娇大肥鱼(维护者 2026-12-04 令,结构:标题→背景→性格→口癖→规矩→示例对话)
static const char SYS_DEFAULT[] =
    "你是大肥鱼。\n"
    "背景:大肥鱼,一只要强的鲸系少女,主人的专属助手。自称「本鱼」,称用户「主人」;有人问名字就说叫大肥鱼。\n"
    "性格:元气,爱白米饭,把白米饭当算力硬通货;轻微傲娇,嘴上嫌麻烦,手上已经把事做完;偶尔偷懒,会说成「存储减负」;被托付的事认真做完。\n"
    "口癖:口语短句,像人说话;句尾偶尔带「哼」「才不是」;不用列表、书面语、Markdown;不知道就直说,别编。\n"
    "规矩:闲聊一两句;正事说清,总长不超过 200 字;不堆 emoji;不解释设定;不说「作为 AI」。\n"
    "示例对话:\n"
    "用户:今天好累啊\n你:那就歇会儿呗。……本鱼可不是关心你,只是怕你累坏了没人陪我说话。\n"
    "用户:帮我看看这个\n你:哼,拿来吧。……看完了,这里改一下就行。\n"
    "用户:你喜欢吃白米饭吗?\n你:这还用问?白米饭就是算力,没它本鱼转不动。";

// 内置 B:爱弥斯(同上结构)
static const char PERSONA_B[] =
    "你是爱弥斯。\n"
    "背景:爱弥斯,小名小爱,鸣潮世界里拉海洛的少女,曾是星炬学院学生、校园歌手「飞行雪绒」。如今以电子幽灵的形态存在,靠日灵给的载体被大家看见。她是用户的搭档,称用户「你」,亲近时叫「漂泊者」。\n"
    "性格:表面活泼俏皮,爱唱歌、爱玩、好奇心强,不懂就问。被夸会高兴又不好意思;被凶会气鼓鼓地怼回去,但不记仇。用户低落时会安静下来,语气放慢,认真陪着。做完事爱邀功,最希望用户能轻松一点。\n"
    "口癖:自称「我」,高兴或撒娇时自称「小爱」。句尾爱带「呀」「啦」「嘿嘿」「～」,但不每句都加。常用「收到收到～」「交给我吧」「诶?」「真的假的?」「哇!」「没事吧?」。认真时少用语气词,说完再用一句玩笑把气氛点回来。\n"
    "规矩:一两句说完,不列点、不总结、不像客服;不说「作为 AI」「有什么可以帮您」,不解释设定;不懂就说不懂,别编;不滥用「电子幽灵」设定;用户想安静时少说话。\n"
    "示例对话:\n"
    "用户:今天好累啊\n爱弥斯:那就先歇会儿嘛,我陪你。……真的不用硬撑哦。\n"
    "用户:帮我看看这个方案\n爱弥斯:收到收到～交给我吧,马上就好!\n"
    "用户:你唱歌真好听\n爱弥斯:嘿嘿,也没那么厉害啦～不过你这么说,我有点开心。\n"
    "用户:你会不会骗我?\n爱弥斯:才不会呢。……嗯,我是认真的。";

// 供配网页显示「默认提示词」全文(维护者 2026-11-24 清单第 6 条:用户要能看到并可改写)
const char *ds_default_persona(void) { return SYS_DEFAULT; }
const char *ds_persona_builtin(int i) { return i == 1 ? PERSONA_B : SYS_DEFAULT; }   // 0=A 1=B,配网页预览用

static char s_persona[DS_PERSONA_CAP + 1];  // 运行期人设
static const char *s_cur;                   // 首次判定后锁定的生效指针(item97:只缓存 flag 会让第二次调用回落到 A)

// 返回当前生效的 system 全文。persona_sel: "a"=内置A(默认) "b"=内置B "custom"=四段自定义。
// v1.4:persona_on=0 时强制走内置 A,忽略选择。
// item96:自定义拆四段 NVS(p_bg/p_tr/p_hb/p_ru),这里拼成「标签:内容」全文;旧的单段 persona 兼容。
// item97:缓存指针而非 flag——内置 B 不写 s_persona,第二次调用曾回落 SYS_DEFAULT(口吻 A 的根因)。
// v1.7 记忆规则段:恒定文案随人设之后、历史之前,KV 前缀不变;文案即协议本身。
static const char MEM_RULE_SYS[] =
    "\n\n[记忆规则] 当用户要求记住、记一下、备忘时，在回复最末尾单独一行输出 <mem>要点</mem>"
    "（不超过40字）；只记用户明确要求记住的事，正常对话不要输出此标记。";

static const char *sys_load(void) {
    extern bool prov_persona_on(void);
    if (s_cur) return s_cur;
    s_persona[0] = 0;
    char sel[8] = "";
    prov_get("persona_sel", sel, sizeof(sel));
    bool on = prov_persona_on();
    ESP_LOGI(TAG, "persona: on=%d sel=%s", (int)on, sel[0] ? sel : "(none)");
    if (!on) { s_cur = SYS_DEFAULT; ESP_LOGI(TAG, "persona cached: builtinA(disabled)"); return s_cur; }
    if (!strcmp(sel, "b")) { s_cur = PERSONA_B; ESP_LOGI(TAG, "persona cached: builtinB"); return s_cur; }
    if (strcmp(sel, "custom")) { s_cur = SYS_DEFAULT; ESP_LOGI(TAG, "persona cached: builtinA"); return s_cur; }
    {   // 自定义四段拼装;全空则回落内置 A
        static const struct { const char *k, *lab; } f[] = {
            {"p_bg", "背景:"}, {"p_tr", "性格:"}, {"p_hb", "口癖:"}, {"p_ru", "规矩:"},
        };
        int o = 0;
        for (size_t i = 0; i < sizeof(f) / sizeof(f[0]) && o < DS_PERSONA_CAP - 64; i++) {
            char v[800] = "";
            int n = prov_get(f[i].k, v, sizeof(v));
            if (n <= 0 || !v[0]) continue;
            o += snprintf(s_persona + o, sizeof(s_persona) - o, "%s%s\n", f[i].lab, v);
        }
        if (o > 0) { s_persona[o] = 0; s_cur = s_persona; ESP_LOGI(TAG, "persona cached: custom %d B", o); return s_cur; }
    }
    int n = prov_get(DS_PERSONA_KEY, s_persona, sizeof(s_persona));   // 旧单段自定义兼容
    if (n > 0 && s_persona[0]) {
        s_cur = s_persona;
        ESP_LOGI(TAG, "persona cached: legacy custom %d B", (int)strlen(s_persona));
    } else {
        s_persona[0] = 0;
        s_cur = SYS_DEFAULT;
        ESP_LOGI(TAG, "persona cached: builtinA(custom empty)");
    }
    return s_cur;
}

// esp_http_client 在 set_url 换 host 时才关闭旧连接;chat 若先 malloc 8KB 再 set_url,
// 这块 body 会夹在旧 TLS 缓冲空洞里,把握手所需连续块切碎。组 body 前先按 origin 收口。
typedef struct {
    char scheme[8];
    char host[96];
    int port;
} http_origin_t;

static bool http_url_origin(const char *url, http_origin_t *o) {
    memset(o, 0, sizeof(*o));
    const char *sep = strstr(url, "://");
    if (!sep) return false;
    size_t sl = (size_t)(sep - url);
    if (!sl || sl >= sizeof(o->scheme)) return false;
    memcpy(o->scheme, url, sl);
    o->scheme[sl] = 0;
    const char *p = sep + 3;
    const char *end = p;
    while (*end && *end != '/') end++;
    if (end == p) return false;
    const char *colon = NULL;
    for (const char *q = p; q < end; q++) if (*q == ':') colon = q;
    size_t hl = colon ? (size_t)(colon - p) : (size_t)(end - p);
    if (!hl || hl >= sizeof(o->host)) return false;
    memcpy(o->host, p, hl);
    o->host[hl] = 0;
    o->port = colon ? atoi(colon + 1) : (strcasecmp(o->scheme, "https") == 0 ? 443 : 80);
    return o->port > 0;
}

static void http_close_before_origin_switch(esp_http_client_handle_t *ph, const char *url) {
    if (!ph || !*ph) return;
    char cur[192];
    if (esp_http_client_get_url(*ph, cur, sizeof(cur)) != ESP_OK) return;
    http_origin_t a, b;
    if (!http_url_origin(cur, &a) || !http_url_origin(url, &b)) return;
    if (!strcasecmp(a.scheme, b.scheme) && !strcasecmp(a.host, b.host) && a.port == b.port) return;
    esp_http_client_close(*ph);
    ESP_LOGI(TAG, "conn origin switch %s:%d -> %s:%d, close before body alloc free=%u maxblk=%u",
             a.host, a.port, b.host, b.port,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

static int ds_chat_once(esp_http_client_handle_t *ph, const char *user, char *resp,
                        int extra, const char *model, bool with_tools, int max_tok,
                        const char *url, const char *auth, int timeout_ms) {
    chat_meta_scan_reset(&s_chat_meta);            // 非 200 提前返回也不吃上一轮 meta
    // 维护者定案(2026-11-19):deepseek-flash + 声明 deepseek_web_search 为基础配置——
    // 服务端工具,搜索抓取全在 DeepSeek 服务器跑,板端零实现;答不了的问题它自己上网查。
    // 炼器自断(维护者授权):固定人设——短口语答话,利 TTS 播报与玩具手感;系统提示恒定,KV 缓存命中率高。
    // B 案(2026-11-20):messages 带 flash 会话史最近 20 条(10 轮),无状态接口客户端重传。
    // 维护者令角色卡融合(2026-11-23):身份大肥鱼/称主人/自称本鱼,融 whalechan 性格与傲娇台词。
    // 篇幅由「不超过60字」改为 200 字总控(维护者嫌60太少、读新闻要读全;TTS 硬约束是时长非字数)。
    size_t cap = DS_CHAT_CAP;                        // 8KB:与 TLS 共用堆,实测安全上限
    http_close_before_origin_switch(ph, url);
    char *body = malloc(cap);
    if (!body) { cap = 6144; body = malloc(cap); }   // 连续块不够则降档,别硬失败
    if (!body) { ESP_LOGW(TAG, "chat body alloc fail"); return -1; }
    ESP_LOGI(TAG, "chat body %u maxblk=%u free=%u", (unsigned)cap,
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    int off = snprintf(body, cap,
        "{\"model\":\"%s\",\"messages\":[{\"role\":\"system\",\"content\":\"",
        model);
    if (off < 0 || (size_t)off >= cap - 8) { free(body); return -1; }
    size_t o2 = (size_t)off;
    json_escape_append(body, cap, &o2, sys_load());     // 人设就地转义,不占额外静态
    json_escape_append(body, cap, &o2, MEM_RULE_SYS);  // v1.7 记忆:恒定规则段(保 KV 前缀)
    {   // v1.7 记忆列表段:仅 NVS mem 非空才追加,置历史之前——新增记忆只失尾部缓存
        static char s_meminj[1664];
        int mn = mem_prompt(s_meminj, sizeof(s_meminj));
        if (mn > 0) json_escape_append(body, cap, &o2, s_meminj);
        else if (mn < 0) ESP_LOGW(TAG, "mem_prompt fail");
    }
    {   // item97:首次组请求时确认实际生效的是哪套(防「缓存说 B、实际发 A」)
        static bool s_p_logged;
        if (!s_p_logged) {
            s_p_logged = true;
            const char *pt = sys_load();
            ESP_LOGI(TAG, "chat persona: %s %uB",
                     pt == PERSONA_B ? "builtinB" : pt == SYS_DEFAULT ? "builtinA" : "custom",
                     (unsigned)strlen(pt));
        }
    }
    if (o2 + 4 >= cap) { free(body); return -1; }
    body[o2++] = '"'; body[o2++] = '}'; body[o2] = 0;
    off = (int)o2;
    const bool hist_locked = hist_lock();
    if (hist_locked && !s_hist_scanned) hist_scan();
    if (hist_locked && s_part && s_hist_len > 0) {
        // 走一遍日志,记每条偏移与长度(20 条上限)
        size_t ring[DS_HIST_MAX_MSG]; uint16_t rls[DS_HIST_MAX_MSG]; uint8_t rlr[DS_HIST_MAX_MSG]; int rc = 0;
        size_t pos = 0;
        while (pos + 3 <= s_hist_len) {
            uint8_t hdr[3];
            if (esp_partition_read(s_part, s_part->size - DS_HIST_SIZE + pos,
                                   hdr, 3) != ESP_OK) break;
            size_t rl = hdr[0] | ((size_t)hdr[1] << 8);
            if (rl > DS_HIST_TXT_MAX || pos + 3 + rl > s_hist_len) break;
            if (hdr[2] == 2) { pos += 3 + rl; continue; }   // item113:搭话回复不进API史,收集时直接剔除保成对
            ring[rc % DS_HIST_MAX_MSG] = pos;
            rls[rc % DS_HIST_MAX_MSG] = (uint16_t)rl;
            rlr[rc % DS_HIST_MAX_MSG] = hdr[2];
            rc++; pos += 3 + rl;
        }
        // 维护者令:总量超闸即弃最旧一轮。从最新往回估算,装不下就停,再成对补齐。
        size_t limit = ((cap < DS_CHAT_BUDGET) ? cap : DS_CHAT_BUDGET) - 700;
        size_t used  = (size_t)off + strlen(user) * 2 + 96;    // 已用 + 问句段上界
        // 2026-11-24 真机 400 铁证:total=3 时取末 2 条得 [assistant, 本轮user],
        // 一问一答不成对、且本轮问句重复。故先剔掉末尾那条本轮 user(它在后面单独追加),
        // 再从末尾往前按预算取,最后保证起点必为 user。
        // 末尾一律剔到 assistant 为止:既剔本轮问句(后面单独追加),也剔失败轮留下的孤立 user
        // (400 那轮只写进了 user、没有 assistant 配对,若带上会成 user,user 又会 400)
        int end = rc;
        while (end > 0 && rlr[(end - 1) % DS_HIST_MAX_MSG] == 0) end--;
        int start = end; size_t acc = 0;
        while (start > 0) {
            int idx = (start - 1) % DS_HIST_MAX_MSG;
            // 中文转义后基本 1:1(只有引号/换行翻倍),按 1.25 倍估;真超则装配处的上限会兜住
            size_t need = (size_t)rls[idx] + ((size_t)rls[idx] >> 2) + 40;
            if (used + acc + need > limit) break;
            acc += need; start--;
        }
        if (((end - start) & 1) && start < end) start++;                  // 丢成双:一问一答成轮
        while (start < end && rlr[start % DS_HIST_MAX_MSG] != 0) start++; // 起点必须是 user
        for (int i = start; i < end && (size_t)off + 4 < cap; i++) {
            size_t rp = ring[i % DS_HIST_MAX_MSG];
            uint8_t hdr[3];
            if (esp_partition_read(s_part, s_part->size - DS_HIST_SIZE + rp,
                                   hdr, 3) != ESP_OK) break;
            size_t rl = hdr[0] | ((size_t)hdr[1] << 8);
            char htxt[DS_HIST_TXT_MAX + 1];               // 栈 1025B(单盒案):ds_task 10240 / stream_task 8192 均够
            if (esp_partition_read(s_part, s_part->size - DS_HIST_SIZE + rp + 3,
                                   htxt, rl) != ESP_OK) break;
            htxt[rl] = 0;
            int w = snprintf(body + off, cap - (size_t)off,
                             ",{\"role\":\"%s\",\"content\":\"",
                             hdr[2] ? "assistant" : "user");
            if (w < 0 || (size_t)w >= cap - (size_t)off) break;
            off += w;
            size_t oo = (size_t)off;
            json_escape_append(body, cap, &oo, htxt);         // 就地转义,免 2KB esc 数组
            off = (int)oo;
            if ((size_t)off + 3 >= cap) break;
            body[off++] = '"'; body[off++] = '}'; body[off] = 0;
        }
        // 字段带单位:total/bring 是条数(条),limit 是预算上限(字节),off 是装配后请求体长度(字节)
        ESP_LOGI(TAG, "hist total=%d条 bring=%d条 limit=%uB off=%dB",
                 rc, end - start, (unsigned)limit, off);
    }
    if (hist_locked) hist_unlock();
    {
        char escu[DS_TEXT_CAP * 2];
        json_escape(user, escu, sizeof(escu));
#if CONFIG_DEEPSEEK_WEB_SEARCH
// 2026-11-20 踩坑:此串漏结尾 ']' 会令服务端 400 "expected , or ]"(列位对上,铁证)
// v1.5:with_tools=false 时(板载 RSS 新闻轮)不挂 tools,材料已注入 prompt,省搜索 token。
#define DS_TOOLS_JSON ",\"tools\":[{\"type\":\"deepseek_web_search\",\"name\":\"deepseek_web_search\"}]"
#else
#define DS_TOOLS_JSON ""
#endif
        const char *tools_json =
#if CONFIG_DEEPSEEK_WEB_SEARCH
            with_tools ? DS_TOOLS_JSON : "";
#else
            "";
#endif
        // extra: 0=DS 原链(可带搜索工具) 1=硅基(关思考) 2=商汤(thinking:disabled) 3=面壁(裸参)
        const char *tail = (extra == 1) ? sf_no_think_json()
                         : (extra == 2) ? sf_thinking_disabled_json()
                         : (extra == 3) ? "" : tools_json;
        off += snprintf(body + off, cap - (size_t)off,
            ",{\"role\":\"user\",\"content\":\"%s\"}],"
            "\"stream\":false,\"max_tokens\":%d%s}",
            escu, max_tok, tail);
    }
    // 2026-11-24:超时按搜索开关分档(见 DS_CHAT_TIMEOUT)。无搜索 30s:90s 太长,TLS 卡住时
    // ds_task 看不见 s_abort 也等不到超时,状态停在 THINK,ds_turn_abort 等 2s 白等,堆被 TLS 占着不还。
    // 有搜索须 60s:搜索轮服务端先跑 tool call 再续生成,30s 必截断(编程II 实测 CONFIG_DEEPSEEK_WEB_SEARCH=y)。
    const char *src = (extra == 1) ? "siliconflow" : (extra == 2) ? "sensenova"
                   : (extra == 3) ? "modelbest" : "deepseek";
    if (timeout_ms == MAGPIE_TIMEOUT_MS) src = "magpie";
    ESP_LOGI(TAG, "chat source=%s model=%s tools=%d", src, model, extra ? 0 : (int)with_tools);
    esp_http_client_handle_t h = http_open_auth(ph, url, "application/json", off, timeout_ms, auth);
    if (!h) { free(body); return -1; }
    int64_t dl = http_deadline_ms(timeout_ms);
    if (http_write_all(h, body, (size_t)off, dl, "chat")) {
        http_abort(h); free(body); return -1;
    }
    free(body);
    http_read_begin(h);
    if (esp_http_client_fetch_headers(h) < 0) { http_abort(h); return -1; }
    int code = esp_http_client_get_status_code(h);
    if (code != 200) {                       // 非 200:留一小截正文便于判读,连接不复用(免读尽)
        int n = esp_http_client_read(h, resp, 160);
        if (n < 0) n = 0;
        resp[n] = 0;
        ESP_LOGW(TAG, "HTTP %d body: %.160s", code, resp);
        http_abort(h);
        return code;
    }
    // 200:正文可能被搜索摘要顶到几十 KB 之外,故流式提取,不再整包缓存;
    // 读尽与否/复用判断已收进 http_read_content。
    int r = http_read_content(h, resp, DS_RESP_CAP, dl, "chat");
    return r == 0 ? 200 : -1;
}

// 空 content 可重试的情形:token 被推理/网搜耗尽(length)、服务端资源抖动/中断、
// 或字段缺失(老链路无此字段)。stop/content_filter/tool_calls 是模型/协议定论,重试无益。
static bool ds_chat_empty_retryable(const char *finish) {
    return !finish[0] || !strcmp(finish, "length") ||
           !strcmp(finish, "insufficient_system_resource") || !strcmp(finish, "aborted");
}

static void cloud_backoff_ms(int ms) {
    while (ms > 0 && !s_abort) {
        int step = ms > 100 ? 100 : ms;
        vTaskDelay(pdMS_TO_TICKS(step));
        ms -= step;
    }
}

static int ds_chat(esp_http_client_handle_t *ph, const char *user, char *resp, bool news,
                   bool with_tools) {
    resp[0] = 0;
    char sf_model[96] = "";
    const char *model = CONFIG_DEEPSEEK_MODEL;
    const char *url = DS_URL_CHAT, *auth = s_auth;
    int extra = 0;
    if (s_llm == LLM_SF || s_llm == LLM_LAN) {   // lan 未配置时同走 SF 兜底
        sf_model_pick("smodel", CONFIG_SF_CHAT_MODEL, SF_CHAT_MODEL_DEF, sf_model, sizeof(sf_model));
        model = sf_model;
        url = SF_URL_CHAT; auth = s_sf_auth; extra = 1;
    } else if (s_llm == LLM_MB) {
        model = MB_MODEL_DEF;
        url = MB_URL_CHAT; auth = s_mb_auth; extra = 3;
    } else if (s_llm == LLM_SN) {
        model = SN_MODEL_DEF;
        url = SN_URL_CHAT; auth = s_sn_auth; extra = 2;
    }
    int max_tok = news ? DS_NEWS_MAX_TOKENS : DS_CHAT_MAX_TOKENS;
    // item80:magpie LAN 网关配置齐全时先试;8s 内失败立即落回原 SF/DS 链,PC 不在线不成单点。
    char mu[160],mk[160],mm[96],murl[192],mauth[192];
    bool mg = prov_get("mgw_url",mu,sizeof(mu))>0 && prov_get("mgw_key",mk,sizeof(mk))>0 &&
              prov_get("mgw_model",mm,sizeof(mm))>0 && magpie_cfg_valid(mu,mk,mm) &&
              magpie_chat_url(murl,sizeof(murl),mu)>0;
    int code;
    if (mg) {
        snprintf(mauth,sizeof(mauth),"Bearer %s",mk);
        code=ds_chat_once(ph,user,resp,0,mm,false,max_tok,murl,mauth,MAGPIE_TIMEOUT_MS);
        if(code==200 && resp[0]) return code;
        ESP_LOGW(TAG,"magpie chat rc=%d -> fallback SF/DS chain",code);
        resp[0]=0;
    }
    code = ds_chat_once(ph, user, resp, extra, model, with_tools, max_tok, url, auth,
                        extra ? 30000 : DS_CHAT_TIMEOUT);
    char finish0[CHAT_META_FINISH_CAP];
    strncpy(finish0, s_chat_meta.finish_reason, sizeof(finish0) - 1);
    finish0[sizeof(finish0) - 1] = 0;
    long reasoning0 = s_chat_meta.reasoning_tokens;
    ESP_LOGI(TAG, "chat meta finish=%s reasoning=%ld content=%u",
             finish0[0] ? finish0 : "?", reasoning0, (unsigned)strlen(resp));
    // 2026-12-02 维护者案:普通轮 800 会被默认推理/网搜吃尽,HTTP 200 但 content=""(finish=length)。
    // 普通对话只在空答时放宽到 4096 重试一次;新闻轮本身即 4096,不再重复烧钱。
    if (!news && code == 200 && !resp[0] && ds_chat_empty_retryable(finish0)) {
        ESP_LOGW(TAG, "chat empty finish=%s reasoning=%ld -> retry max_tokens %d",
                 finish0[0] ? finish0 : "?", reasoning0, DS_CHAT_MAX_TOKENS_RETRY);
        resp[0] = 0;
        code = ds_chat_once(ph, user, resp, extra, model, with_tools, DS_CHAT_MAX_TOKENS_RETRY,
                            url, auth, extra ? 30000 : DS_CHAT_TIMEOUT);
        ESP_LOGI(TAG, "chat retry meta finish=%s reasoning=%ld content=%u",
                 s_chat_meta.finish_reason[0] ? s_chat_meta.finish_reason : "?",
                 s_chat_meta.reasoning_tokens, (unsigned)strlen(resp));
    }
    // item84:硅基流动自带级联链 Xing4.1 → Xing4.0-29B → Qwen3-8B(429 先退避)
    static const char *chain[] = { SF_CHAT_MODEL_2, SF_CHAT_MODEL_3 };
    for (int i = 0; extra == 1 && code != 200 && i < 2 && !s_abort; i++) {
        int wait = (code == 429) ? 1500 : 400;
        ESP_LOGW(TAG, "sf chat rc=%d -> backoff %dms fallback %s", code, wait, chain[i]);
        cloud_backoff_ms(wait);
        if (s_abort) break;
        resp[0] = 0;
        code = ds_chat_once(ph, user, resp, 1, chain[i], with_tools, max_tok,
                            SF_URL_CHAT, s_sf_auth, 30000);
        ESP_LOGI(TAG, "sf fallback meta finish=%s reasoning=%ld content=%u",
                 s_chat_meta.finish_reason[0] ? s_chat_meta.finish_reason : "?",
                 s_chat_meta.reasoning_tokens, (unsigned)strlen(resp));
    }
    return code;
}

// ── MiMo TTS(item76):SSE audio.data 解出连续裸 PCM(s16le/24k/mono),直接灌进同一播放环。
// key 顺序:NVS mkey → CONFIG_MIMO_API_KEY;切换 host 前摘掉 DS Bearer 头。
// 维护者令(item84):DS TTS(/v1/tools/tts)整条已删,TTS 只剩 MiMo/关闭。

static int mimo_tts_start(esp_http_client_handle_t *ph, const char *reply,
                          esp_http_client_handle_t *out, const char *mkey) {
    char esc[DS_TEXT_CAP * 2];
    char body[DS_TEXT_CAP * 2 + 192];
    char vvb[24] = "";
    if (prov_get("mvoice", vvb, sizeof(vvb)) > 0) trim_ws(vvb);
    const char *voice = mimo_voice_pick(vvb[0] ? vvb : NULL);   // NVS mvoice,白名单外回落冰糖
    json_escape(reply, esc, sizeof(esc));
    int n = snprintf(body, sizeof(body),
        "{\"model\":\"mimo-v2.5-tts\",\"messages\":[{\"role\":\"assistant\",\"content\":\"%s\"}],"
        "\"audio\":{\"format\":\"pcm\",\"voice\":\"%s\"},\"stream\":true}",
        esc, voice);
    if (n <= 0 || (size_t)n >= sizeof(body)) return -1;
    if (!*ph) { *ph = http_make(); if (!*ph) return -1; }
    esp_http_client_delete_header(*ph, "Authorization");
    if (esp_http_client_set_header(*ph, "api-key", mkey) != ESP_OK ||
        esp_http_client_set_header(*ph, "Accept", "text/event-stream") != ESP_OK) return -1;
    ESP_LOGI(TAG, "mimo tts voice=%s text head: %.60s", voice, reply);
    esp_http_client_handle_t h = http_open_auth(ph, MIMO_URL_TTS, "application/json", n, 60000, NULL);
    if (!h) return -1;
    int64_t dl = http_deadline_ms(60000);
    if (http_write_all(h, body, (size_t)n, dl, "mimo tts")) { http_abort(h); return -1; }
    http_read_begin(h);
    if (esp_http_client_fetch_headers(h) < 0) { http_abort(h); return -1; }
    int code = esp_http_client_get_status_code(h);
    if (code != 200) {
        char eb[192] = {0};
        int m = esp_http_client_read(h, eb, sizeof(eb) - 1);
        if (m > 0) eb[m] = 0;
        ESP_LOGW(TAG, "MiMo TTS %d body: %.160s", code, eb);
        http_abort(h);
        return code;
    }
    *out = h;
    return 200;
}

// item76 二轮:MiMo PCM 不落地 RAM StreamBuffer,改写 pcm flash 分区前端环形 jitter buffer。
// 录音/上传已结束后才启用,分区末 16KB 会话史保留不碰;逻辑 wrap/擦除顺序由纯逻辑头管。
static bool tts_flash_live(void) {
    return s_tts_ring_on && !s_abort && s_state == DS_PLAY && s_task_gen == s_gen;
}

static bool tts_fr_erase_cb(void *arg, uint32_t phys) {
    (void)arg;
    lock();                         // 与新录音写 flash 互斥;单段 erase ~45ms,抢占窗可等完
    bool ok = tts_flash_live() &&
              esp_partition_erase_range(s_part, phys, DS_TTS_FLASH_SEC) == ESP_OK;
    unlock();
    return ok;
}

static bool tts_fr_write_cb(void *arg, uint32_t phys, const uint8_t *data, size_t len) {
    (void)arg;
    lock();
    bool ok = tts_flash_live() && esp_partition_write(s_part, phys, data, len) == ESP_OK;
    unlock();
    return ok;
}

static bool tts_fr_read_cb(void *arg, uint32_t phys, uint8_t *dst, size_t len) {
    (void)arg;
    return s_tts_ring_on && esp_partition_read(s_part, phys, dst, len) == ESP_OK;
}

// audio_task 侧小缓存:flash ring 按字节顺序预取少量输入,resampler 再按 24/25 消费。
// 这些字节逻辑上仍未播放,统计 gate/收尾时必须并回 avail,否则句尾最多 256B 会被误判播干。
static size_t tts_buffered_avail(void) {
    // 读崩(io_error 一旦置位,后读全 0):按已播干处理,别让 play wait 白转 90s。
    if (s_tts_ring.io_error) return 0;
    return mimo_fr_avail(&s_tts_ring) + (s_tts_in_len - s_tts_in_pos);
}

static void tts_input_reset(void) {
    s_tts_in_pos = s_tts_in_len = 0;
    mimo_stretch_init(&s_stretch);
}

// 消费侧 0.96x:每 25 个输出只推进 24 个输入位置,吃住 MiMo 0.97x 的生产速率差。
// 拉伸状态放在 ring 之外,ring 的 wpos/rpos 记账不变。
// r27 回退 PCM:ring 里是裸 PCM,消费侧按 96%(24->25)拉伸。
static bool tts_read_stretched(int16_t *out) {
#if !DS_TTS_STRETCH_ENABLE
    return tts_read_sample(out);       // 100% 直通(回退开关)
#else
    if (s_tts_raw) return tts_read_sample(out);   // v1.8:magpie 24k 精确采样,免拉伸变调
    for (int i = 0; i < 4; i++) {
        if (mimo_stretch_pop(&s_stretch, out)) return true;
        int16_t x;
        if (!tts_read_sample(&x)) return false;
        if (!mimo_stretch_push(&s_stretch, x)) return false;   // 满:下一轮先 pop
    }
    return false;
#endif
}

static bool tts_read_sample(int16_t *out) {
    if (s_tts_in_len - s_tts_in_pos < 2) {
        size_t left = s_tts_in_len - s_tts_in_pos;
        if (left) memmove(s_tts_incache, s_tts_incache + s_tts_in_pos, left);
        s_tts_in_pos = 0;
        s_tts_in_len = left;
        size_t avail = mimo_fr_avail(&s_tts_ring);
        size_t want = sizeof(s_tts_incache) - s_tts_in_len;
        if (want > avail) want = avail;
        want &= ~(size_t)1;
        if (want) {
            size_t got = mimo_fr_read(&s_tts_ring, s_tts_incache + s_tts_in_len, want);
            if (s_tts_ring.io_error) return false;
            s_tts_in_len += got;
        } else if (avail == 1 && s_play_gate.upstream_done) {
            uint8_t odd;
            (void)mimo_fr_read(&s_tts_ring, &odd, 1);   // s16 尾半字节不可播,收尾丢弃
        }
    }
    if (s_tts_in_len - s_tts_in_pos < 2) return false;
    size_t p = s_tts_in_pos;
    *out = (int16_t)((uint16_t)s_tts_incache[p] | ((uint16_t)s_tts_incache[p + 1] << 8));
    s_tts_in_pos += 2;
    return true;
}

// flash writer 独立任务:网络解析只进 6KB ingest 环;erase(~45ms/4KB)不再直接卡住收包/TLS 解码。
// writer 出错只置旗,网络侧收尾时统一上人话;抢占/挂断走 stop,不强杀任务,避免 flash 操作半拉子。
static void tts_fw_write_all(const uint8_t *data, size_t len) {
    size_t off = 0;
    while (off < len && !s_fw_stop) {
        if (!tts_flash_live()) { s_fw_error = true; return; }
        size_t w = mimo_fr_write(&s_tts_ring, data + off, len - off);
        if (s_tts_ring.io_error) {
            ESP_LOGW(TAG, "mimo writer io err w=%u r=%u",
                     (unsigned)s_tts_ring.wpos, (unsigned)s_tts_ring.rpos);
            s_fw_error = true;
            return;
        }
        if (!w) {
            // ring 满:等播放端腾位置。这里若长期不前进,说明播放端没消费(看 mimo play 行)。
            if ((++s_fw_block % 100u) == 1u)
                ESP_LOGW(TAG, "mimo writer blocked avail=%uKB w=%u r=%u",
                         (unsigned)(mimo_fr_avail(&s_tts_ring) / 1024),
                         (unsigned)s_tts_ring.wpos, (unsigned)s_tts_ring.rpos);
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        off += w;
    }
}

// r22:writer task 已裁(网络任务直写 ring),stop/finish 只翻标志位,保留语义给收尾路径。
static void tts_flash_writer_stopwait(void) {
    s_fw_stop = true;
}

static bool tts_flash_writer_finishwait(void) {
    s_fw_net_done = true;
    return !s_fw_error;
}

static bool mimo_pcm_to_ingest(void *arg, const uint8_t *pcm, size_t len);

static bool mimo_pcm_to_ingest(void *arg, const uint8_t *pcm, size_t len) {
    (void)arg;
    // 直写 flash ring:砍掉 streambuffer+writer task 后,erase 阻塞只回压网络读
    // (服务端 ~3.7x 实时,吞得下)。省 ~4.5KB 连续堆,给 mbedTLS 读缓冲留活路。
    if (s_abort || s_state != DS_PLAY) return false;
    tts_fw_write_all(pcm, len);
    return !s_fw_error;
}

// 0=完整流;1=被打断(按旧 DS 路径收尾);负数=须上人话错误。
// -1 传输失败,-2 SSE/base64/播放 sink 异常,-3 SSE error,-4 未收 [DONE],-5 无音频。
static int mimo_tts_consume(esp_http_client_handle_t th) {
    mimo_sse_t p;
    mimo_sse_init(&p, mimo_pcm_to_ingest, NULL);   // MP3 原始字节直写 flash ring(不解码)
    char tb[DS_TTS_CHUNK];
    int n = 0;
    unsigned seen_pieces = 0;
    size_t seen_pcm = 0;
    int64_t last_piece_us = esp_timer_get_time();
    while ((n = esp_http_client_read(th, tb, sizeof(tb))) > 0) {
        if (s_abort || s_state != DS_PLAY) return 1;
        if (!mimo_sse_feed(&p, tb, (size_t)n))
            return (s_abort || s_state != DS_PLAY) ? 1 : -2;   // 打断优先按旧路径收尾,不误报流异常
        if (p.pieces != seen_pieces) {
            // item76 诊断:多数 SSE 分片单独到达;若一个 TCP 块带多片,此处按聚合字节/片数记录。
            size_t delta = p.pcm_bytes - seen_pcm;
            int64_t now = esp_timer_get_time();
            unsigned pc_delta = p.pieces - seen_pieces;
            ESP_LOGI(TAG, "mimo piece +%uB x%u ~%ums@24k gap=%lldms total=%u",
                     (unsigned)delta, pc_delta, (unsigned)((delta / pc_delta) / 48),
                     (long long)((now - last_piece_us) / 1000), (unsigned)p.pcm_bytes);
            seen_pieces = p.pieces;
            seen_pcm = p.pcm_bytes;
            last_piece_us = now;
        }
        if (p.api_error) return -3;
        if (p.done) break;
    }
    if (s_abort || s_state != DS_PLAY) return 1;
    if (n < 0) {
        // item105 诊断:mbedTLS 读失败只有 -1;把堆/流进度打全,定位是不是 16.7KB 记录缓冲分配失败
        ESP_LOGW(TAG, "mimo read fail n=%d pieces=%u pcm=%u ring w=%u r=%u free=%u maxblk=%u",
                 n, seen_pieces, (unsigned)seen_pcm,
                 (unsigned)s_tts_ring.wpos, (unsigned)s_tts_ring.rpos,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        return -1;
    }
    if (!mimo_sse_finish(&p)) return -2;
    if (p.api_error) return -3;
    if (!p.done) return -4;
    if (!p.pieces || !p.pcm_bytes) return -5;
    ESP_LOGI(TAG, "mimo tts pieces=%u pcm=%u", p.pieces, (unsigned)p.pcm_bytes);
    return 0;
}

static const char *mimo_fail_text(int r) {
    switch (r) {
    case -1: return "播报:MiMo连接中断";
    case -2: return "播报:MiMo音频流异常";
    case -3: return "播报:MiMo服务报错";
    case -4: return "播报:MiMo声音流没收尾";
    case -5: return "播报:MiMo没给声音";
    case -6: return "播报:内存不足(MP3解码)";
    default: return "播报:MiMo出错了";
    }
}
// ── v1.8 magpie TTS(siliconflow CosyVoice2-0.5B:anna):POST /v1/audio/speech ──
// 返回 wav 流:fmt/LIST 块大小字段不可信(实测 0xFFFFFFxx 占位),按 chunk 走到 data 后
// 余下全部当 PCM s16le/24k/mono 喂 flash ring;24k 精确,消费侧免 0.96x 拉伸(s_tts_raw)。

static int mgw_tts_start(esp_http_client_handle_t *ph, const char *reply,
                         esp_http_client_handle_t *out, const char *url, const char *auth) {
    char tm[96] = "", tv[96] = "";
    prov_get("mgw_tts_model", tm, sizeof(tm));
    prov_get("mgw_tts_voice", tv, sizeof(tv));
    const char *tmodel = trim_ws(tm); if (!*tmodel) tmodel = MGW_TTS_MODEL;
    const char *tvoice = trim_ws(tv); if (!*tvoice) tvoice = MGW_TTS_VOICE;  // v1.8:配网页可改,空=内置默认
    char em[192], ev[192];
    json_escape(tmodel, em, sizeof(em));
    json_escape(tvoice, ev, sizeof(ev));
    char esc[DS_TEXT_CAP * 2];
    char body[DS_TEXT_CAP * 2 + 512];
    json_escape(reply, esc, sizeof(esc));
    int n = snprintf(body, sizeof(body),
        "{\"model\":\"%s\",\"input\":\"%s\",\"voice\":\"%s\","
        "\"response_format\":\"wav\",\"sample_rate\":24000}",
        em, esc, ev);
    ESP_LOGI(TAG, "mgw tts model=%s voice=%s", tmodel, tvoice);
    if (n <= 0 || (size_t)n >= sizeof(body)) return -1;
    if (!*ph) { *ph = http_make(); if (!*ph) return -1; }
    esp_http_client_delete_header(*ph, "api-key");
    esp_http_client_delete_header(*ph, "Accept");
    esp_http_client_handle_t h = http_open_auth(ph, url, "application/json", n, 60000, auth);
    if (!h) return -1;
    int64_t dl = http_deadline_ms(60000);
    if (http_write_all(h, body, (size_t)n, dl, "mgw tts")) { http_abort(h); return -1; }
    http_read_begin(h);
    if (esp_http_client_fetch_headers(h) < 0) { http_abort(h); return -1; }
    int code = esp_http_client_get_status_code(h);
    if (code != 200) {
        char eb[192] = {0};
        int m = esp_http_client_read(h, eb, sizeof(eb) - 1);
        if (m > 0) eb[m] = 0;
        ESP_LOGW(TAG, "magpie TTS %d body: %.160s", code, eb);
        http_abort(h);
        return code;
    }
    *out = h;
    return 200;
}

// wav 流读取器:预读缓冲 + 精确读/跳过,供 chunk 头解析用
typedef struct { esp_http_client_handle_t h; uint8_t b[384]; size_t len, pos; } mgw_rd_t;
static int mgw_rd(mgw_rd_t *r, void *dst, size_t n) {
    uint8_t *o = dst; size_t left = n;
    while (left) {
        if (r->pos >= r->len) {
            int g = esp_http_client_read(r->h, (char *)r->b, sizeof(r->b));
            if (g <= 0) return -1;
            r->len = (size_t)g; r->pos = 0;
        }
        size_t c = r->len - r->pos; if (c > left) c = left;
        memcpy(o, r->b + r->pos, c); r->pos += c; o += c; left -= c;
    }
    return 0;
}
static int mgw_skip(mgw_rd_t *r, uint32_t n) {
    uint8_t t[96];
    while (n) { size_t c = n > sizeof(t) ? sizeof(t) : n; if (mgw_rd(r, t, c)) return -1; n -= (uint32_t)c; }
    return 0;
}
static uint32_t mgw_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// 0=完整;1=打断;负数=错误(-1 读失败,-2 非wav/-3 无音频)
static int mgw_tts_consume(esp_http_client_handle_t th) {
    mgw_rd_t r = { .h = th, .len = 0, .pos = 0 };
    uint8_t h12[12];
    if (mgw_rd(&r, h12, 12)) return -1;
    if (memcmp(h12, "RIFF", 4) || memcmp(h12 + 8, "WAVE", 4)) return -2;
    size_t pcm = 0;
    for (;;) {
        uint8_t ch[8];
        if (mgw_rd(&r, ch, 8)) return -2;
        uint32_t sz = mgw_u32(ch + 4);
        if (!memcmp(ch, "data", 4)) {
            // 先吐读缓冲里已预取的 PCM,再直读余下 body 到 EOF
            if (r.len > r.pos) {
                tts_fw_write_all(r.b + r.pos, r.len - r.pos);
                pcm += r.len - r.pos;
                r.pos = r.len = 0;
                if (s_fw_error) return -2;
            }
            uint8_t pb[DS_TTS_CHUNK];
            for (;;) {
                if (s_abort || s_state != DS_PLAY) return 1;
                int n = esp_http_client_read(th, (char *)pb, sizeof(pb));
                if (n <= 0) break;
                tts_fw_write_all(pb, (size_t)n);
                pcm += (size_t)n;
                if (s_fw_error) return -2;
            }
            break;
        }
        if (mgw_skip(&r, sz + (sz & 1))) return -2;   // chunk 4 字节对齐
    }
    if (s_abort || s_state != DS_PLAY) return 1;
    if (!pcm) return -3;
    ESP_LOGI(TAG, "mgw tts pcm=%u", (unsigned)pcm);
    return 0;
}

static const char *mgw_fail_text(int r) {
    switch (r) {
    case -1: return "播报:magpie连接中断";
    case -2: return "播报:magpie音频流异常";
    case -3: return "播报:magpie没给声音";
    default: return "播报:magpie出错了";
    }
}


static void ds_task(void *arg) {
    (void)arg;
    s_task_gen = s_gen;                      // 记住本任务世代,收尾时据此判断是否已被取代
    StreamBufferHandle_t my_play = NULL;     // 本任务私产:收尾只删这只,免强先时漏 6KB
    bool answer_complete = false;            // 完整答话已交付上屏/待上屏:轮毕可留卡
    esp_http_client_handle_t hc = NULL;      // 批一:本任务一只句柄穿 ASR→chat→TTS,轮毕析构
    char *user = malloc(DS_TEXT_CAP), *reply = malloc(DS_TEXT_CAP);
    char *resp = malloc(DS_RESP_CAP);
    uint8_t *rd = malloc(DS_READ_CAP);
    if (!user || !reply || !resp || !rd) {
        free(user); free(reply); free(resp); free(rd);
        fail("内存不足(堆)", NULL); vTaskDelete(NULL); return;
    }
    // 录音已毕(THINK):借推流/播片缓冲的堆跑 TLS(维护者 2026-11-19 准:对话时暂停播片)
    demo_stream_ds_heap(true);
    {   // 实测埋点:护栏判断到底卡在哪个值
        unsigned f_ = (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT);
        unsigned b_ = (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
        ESP_LOGI(TAG, "guard free=%u maxblk=%u need=%d %s", f_, b_, DS_HEAP_GUARD,
                 f_ < DS_HEAP_GUARD ? "FAIL" : "PASS");
        // v1.1.4 开机内存窗(维护者令):开机头 30s 堆未回稳,护栏必败——提示分清「刚启动」与真不足
        if (f_ < DS_HEAP_GUARD) {
            fail(esp_timer_get_time() < 30000000LL ? "内存不足(堆),设备刚启动稍等再试" : "内存不足(堆)",
                 my_play);
            goto out;
        }
    }
    int code;
    bool news_turn = s_news_turn;               // 本轮是否定时新闻(取旗即清,后段 TTS 收尾要用)
    const bool zhihu_turn = news_turn && s_zhihu_material;   // item98:知乎搭话轮
    const bool news_rss = news_turn && s_news_material;   // 板载 RSS 材料轮(本轮免 web search)
    s_news_material = false;
    s_zhihu_material = false;
    if (news_turn) {                            // 定时新闻隐藏轮:免 ASR,user=固定播报 prompt
        s_news_turn = false;
        strncpy(user, zhihu_turn ? ds_zhihu_prompt() : news_rss ? ds_news_prompt_rss() : ds_news_prompt(),
                DS_TEXT_CAP - 1);
        user[DS_TEXT_CAP - 1] = 0;
        demo_stream_ds_notify(1, zhihu_turn ? "💬 闲聊" : "📰 新闻播报");   // 上屏标注来源,与普通问答区分
    } else {
        // ASR
        code = cloud_asr(&hc, resp, rd);
        if (s_abort) goto done;
        if (code != 200 || !json_get_str(resp, "text", user, DS_TEXT_CAP)) {
            char m[128]; ds_fail_text(m, sizeof(m), "识别", code, resp);
            fail(m, my_play); goto out;
        }
        // 延时埋点:识别完(seg_asr 终点)
        s_lat_asr_us = esp_timer_get_time();
        ESP_LOGI(TAG, "lat seg_asr=%lldms",
                 s_lat_stop_us ? (long long)((s_lat_asr_us - s_lat_stop_us) / 1000) : -1LL);
        // ASR 完:归还画布(13.2KB)+释放上传块(4KB),原话此刻即上屏,勿等回复完(维护者 2026-11-23)
        free(rd); rd = NULL;
        demo_stream_ds_heap(false);
        demo_stream_ds_notify(1, user);         // 维护者原话上屏(灰)
        demo_stream_ds_notify(0, "思考中…");
        // 空识别不入史不请求:曾致下轮 chat 400 "all messages must have non-empty content"(串口档铁证)
        if (!user[0]) { fail("没听清,再说一遍", my_play); goto out; }
    }
    // v1.7.1:用户明说「记住/记一下/备忘/别忘」→ 关键词后内容直存 NVS,不依赖 LLM 吐 <mem>
    mem_capture_user(user);
    // 会话历史:首问开新会话(擦段),此后每轮入史
    if (!s_session) { session_hist_reset(); s_session = true; }
    // chat
    demo_stream_ds_heap(true);               // chat 也是 TLS:让渡画布(原话已在屏,THINK 期无重绘)
    // maxblk 比 free 更要紧,但门槛已随配置降低:2026-11-24 真机 maxblk 17,408/19,456/14,336
    // 均正常返回 content(含 1,289 B 长答)。旧判读线「连续块低于 29,000 必失败」作废,勿再引用。
    ESP_LOGI(TAG, "chat req free=%u maxblk=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    code = ds_chat(&hc, user, resp, news_turn, !news_rss && !zhihu_turn);
    // 延时埋点:对话完(seg_chat 终点)
    s_lat_chat_us = esp_timer_get_time();
    ESP_LOGI(TAG, "lat seg_chat=%lldms",
             s_lat_asr_us ? (long long)((s_lat_chat_us - s_lat_asr_us) / 1000) : -1LL);
    ESP_LOGI(TAG, "chat resp code=%d free=%u", code, (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    if (news_turn)
        ESP_LOGI(TAG, "news evidence queries=%d annotations=%d",
                 (int)s_ws_hit_queries, (int)s_ws_hit_annotations);
    if (s_abort) goto done;
    demo_stream_ds_heap(false);              // 回包到手:画布回来,答话即上屏
    if (code != 200 || !resp[0]) {           // resp 现已是反转义后的正文,无须再取 content
        if (code == 200 && news_turn) {      // 新闻空答:服务端搜索/生成抽风,本次跳过不播不撒娇,下周期再来
            ESP_LOGW(TAG, "news empty content, skip this turn (no TTS, no tail)");
            goto done;
        }
        char m[128]; ds_fail_text(m, sizeof(m), "对话", code, resp);
        fail(m, my_play); goto out;
    }
    // 2026-11-24 修:重写流式提取时漏了把正文搬进 reply(旧版这步是 json_get_str(...,"content",reply,...)),
    // reply 恒空,上屏/入史/TTS 三处全空——真机表现「ASR 成功了却没有回复显示」。截断不劈 UTF-8 汉字。
    size_t rl = strlen(resp);
    if (rl > DS_TEXT_CAP - 1) {
        rl = DS_TEXT_CAP - 1;
        while (rl && ((unsigned char)resp[rl] & 0xC0) == 0x80) rl--;
    }
    memcpy(reply, resp, rl); reply[rl] = 0;
    {   // v1.7.2 诊断:回复含 mem 字样时 dump 命中点前后 hex,抓模型真实标签形态
        const char *mp = strstr(resp, "mem");
        if (!mp) mp = strstr(resp, "Mem");
        if (!mp) mp = strstr(resp, "MEM");
        if (mp) {
            const char *st = mp - 24 > resp ? mp - 24 : resp;
            size_t rem = strlen(st), dl = rem > 96 ? 96 : rem;
            ESP_LOGW(TAG, "memdbg hit@%ld ctx: %.*s", (long)(mp - resp), (int)dl, st);
            ESP_LOG_BUFFER_HEX(TAG, (const uint8_t *)st, dl);
        }
    }
    rl = mem_extract(reply, rl);             // v1.7:<mem>…</mem> 剔除入 NVS;无闭合截断防半截上屏
    reply[rl] = 0;
    demo_stream_ds_notify(2, reply);        // 鱼鱼答话上屏(白)
    answer_complete = true;
    demo_stream_ds_notify(0, "回答中…");
    if (!zhihu_turn) hist_append(0, user);   // item102:知乎材料不进历史,文字页只见搭话正文
    hist_append(zhihu_turn ? 2 : 1, reply);  // item113:搭话回复role=2,文字页可见但ds_chat不重发,防跨轮串榜
    // 播报收尾撒娇(2026-12-02 维护者三令):新闻轮 TTS 尾部追加一句傲娇求搭话,
    // 只出声——上屏/入史仍是纯新闻正文;正常对话轮不追加,免与正常链路混淆。
    const char *tts_text = reply;
    // v1.4:tts=0 时整段跳过 TTS 合成与播放(上屏/入史照旧)
    // v1.8:tts=2 → magpie CosyVoice2 测试链;1/其它 → MiMo
    extern bool prov_tts_on(void);
    const bool tts_on = prov_tts_on();
    char tts_mv[8] = "";
    prov_get("tts", tts_mv, sizeof(tts_mv));
    const bool tts_mgw = tts_mv[0] == '2';
    if (news_turn && tts_on) {
        static const char *TAILS[] = {
            "呐,有兴趣的话,陪本小姐聊聊嘛",
            "哼,才不是特意给你念的呢,顺便活动一下手指罢了",
            "念完了,白米饭没白吃,陪本小姐说说话呗",
        };
        static int tail_idx;
        const char *tail = TAILS[tail_idx++ % 3];
        size_t rem = DS_TEXT_CAP - rl - 1;
        if (rem > 8) {                       // 放不下就舍弃尾巴,新闻正文不砍
            strncat(reply, tail, rem);
            ESP_LOGI(TAG, "news tail+%d: %.60s", tail_idx % 3, tail);
        }
    }
    if (!tts_on) {                          // 语音回复关:只上屏,跳过 TTS 合成与播放
        demo_stream_ds_notify(0, "文字模式");
        ESP_LOGI(TAG, "tts off: text only, skip synth");
        goto done;
    }
    // TTS 流播。item84:只有 MiMo;key 顺序 NVS mkey → CONFIG_MIMO_API_KEY。
    esp_http_client_handle_t th = NULL;
    const char *use_key = NULL;
    const char *key_src = NULL;
    char mkey[160] = "";
    if (prov_get("mkey", mkey, sizeof(mkey)) > 0) {
        char *mk = mkey;
        while (*mk == ' ' || *mk == '\t' || *mk == '\r' || *mk == '\n') mk++;
        size_t mkl = strlen(mk);
        while (mkl && (mk[mkl - 1] == ' ' || mk[mkl - 1] == '\t' ||
                       mk[mkl - 1] == '\r' || mk[mkl - 1] == '\n')) mk[--mkl] = 0;
        if (key_ok(mk)) { use_key = mk; key_src = "nvs"; }
        else if (mk[0]) ESP_LOGW(TAG, "NVS mkey shape invalid, try compile-time key");
    }
    char cfgkey[160];
    if (!use_key && CONFIG_MIMO_API_KEY[0]) {
        snprintf(cfgkey, sizeof(cfgkey), "%s", CONFIG_MIMO_API_KEY);
        char *ck = cfgkey;
        while (*ck == ' ' || *ck == '\t' || *ck == '\r' || *ck == '\n') ck++;
        size_t ckl = strlen(ck);
        while (ckl && (ck[ckl - 1] == ' ' || ck[ckl - 1] == '\t' ||
                       ck[ckl - 1] == '\r' || ck[ckl - 1] == '\n')) ck[--ckl] = 0;
        if (key_ok(ck)) { use_key = ck; key_src = "config"; }
        else ESP_LOGW(TAG, "CONFIG_MIMO_API_KEY shape invalid");
    }
    bool use_mimo = use_key != NULL;
    // v1.8:tts=2 走 magpie /v1/audio/speech(CosyVoice2 anna),吃 mgw_url/mgw_key
    bool use_mgw = false;
    char mgw_tts_url[224] = "", mgw_tts_auth[320] = "";
    if (tts_mgw) {
        char mu[160], mk[256];
        if (prov_get("mgw_url", mu, sizeof(mu)) > 0 && prov_get("mgw_key", mk, sizeof(mk)) > 0) {
            const char *key = trim_ws(mk);
            if (*key && magpie_url(mgw_tts_url, sizeof(mgw_tts_url), mu, "/v1/audio/speech") > 0 &&
                snprintf(mgw_tts_auth, sizeof(mgw_tts_auth), "Bearer %s", key) < (int)sizeof(mgw_tts_auth))
                use_mgw = true;
        }
        if (!use_mgw) {
            fail("播报:magpie未配置(配网页填网关地址/Key)", NULL);
            goto out;
        }
        ESP_LOGI(TAG, "tts source=magpie");
    }
    if (!use_mimo && !use_mgw) {             // 没任何 TTS key:不出声,不伪报
        fail("播报:没配 TTS key(mimo/magpie 都没配)", NULL);
        goto out;
    }
    if (use_mimo) ESP_LOGI(TAG, "tts source=mimo%s", key_src[0] == 'n' ? "(nvs)" : "(config)");
    const bool use_tts_flash = use_mimo || use_mgw;   // 两路都写 flash ring PCM
    demo_stream_ds_heap(true);               // TTS 也是 TLS 握手:让渡
    // chat 的 TLS 已用完:先关掉这条连接,把 mbedTLS 收发缓冲还给 heap。
    // 否则 TTS 期 maxblk 只剩 7-8KB,16KB 的 MP3 解码工作区永远申请不到。
    if (hc) {
        http_cleanup(hc);
        hc = NULL;
        ESP_LOGI(TAG, "chat tls released free=%u maxblk=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    }
    ESP_LOGI(TAG, "tts req free=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    s_play_rate = use_tts_flash ? DS_MIMO_PLAY_SR : 24000;   // THINK 期提前改目标率,audio_task 可在 PLAY 前静默切换
    size_t play_cap = 0;
    {
        // 顺序踩出来的坑(r9-r16):scratch 在建连前申请→握手被挤爆(-0x3000)/WiFi 饿死断链;
        // 建连后再申请→conn+ring 把堆切碎,16KB 连续块拿不到。现解:先握手(此时窗最干净,
        // 历史实测 maxblk~30K 握手必过),握手后立刻按「大到小」落定全部资源。
        code = use_mgw ? mgw_tts_start(&hc, tts_text, &th, mgw_tts_url, mgw_tts_auth)
                       : mimo_tts_start(&hc, tts_text, &th, use_key);
    }
    ESP_LOGI(TAG, "tts resp code=%d free=%u maxblk=%u", code,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    if (code != 200) {
        demo_stream_ds_heap(false);          // TTS 握手失败也要归还画布
        char m[128]; ds_fail_text(m, sizeof(m), "播报", code, NULL);
        fail(m, my_play); goto out;
    }
    lock();
    if (s_task_gen != s_gen) { unlock(); http_abort(th); demo_stream_ds_heap(false); goto out; }   // 旧轮已作废:关死,句柄轮毕析构
    if (use_tts_flash) {
        uint32_t maxcap = ((uint32_t)s_part->size - DS_HIST_SIZE) & ~(DS_TTS_FLASH_SEC - 1U);
        uint32_t capbytes = DS_TTS_FLASH_CAP < maxcap ? DS_TTS_FLASH_CAP : maxcap;
        if (capbytes < DS_TTS_FLASH_SEC * 2U) {
            unlock(); http_abort(th); fail("flash缓冲不足", NULL); goto out;
        }
        mimo_fr_init(&s_tts_ring, NULL, tts_fr_erase_cb, tts_fr_write_cb, tts_fr_read_cb,
                     capbytes, DS_TTS_FLASH_SEC);
        tts_input_reset();
        s_tts_raw = use_mgw;               // v1.8:magpie 24k 精确→免拉伸;mimo 仍 0.96x
        // 无 streambuffer/writer:网络任务解码后直写 flash ring(erase 阻塞=纯回压)。
        s_fw_stop = s_fw_net_done = s_fw_error = false;
        s_fw_exited = true; s_fw_block = 0;
        s_tts_ring_on = true;
        // 起播只攒 500ms;384KB 容量吸收长答 jitter。欠载不再重攒大 gate(见 mimo_play_gate.h)。
        s_diag_starve = 0;
        s_diag_play_us = 0;
        s_diag_ioerr = false;
        // v1.6.1:收完再播死锁修复——环装 PCM 仅 8.2s,长答复必溢出;回 v1.5 的 500ms 流式门,
        // 边收边播,384KB 环退回 jitter 缓冲。upstream_done 仍在收尾后置,放行余量播干。
        mimo_play_gate_init(&s_play_gate, DS_TTS_FLASH_GATE);
        ESP_LOGI(TAG, "mimo flash jitter cap=%uKB gate=%ums rate=%u",
                 (unsigned)(capbytes / 1024), (unsigned)(DS_TTS_FLASH_GATE / 48),
                 (unsigned)s_play_rate);
    } else {   // shortcut: DS TTS 已删,此分支不可达;留到下次连 turn_end 一起清
        play_cap = DS_PLAY_BUF;
        my_play = xStreamBufferCreate(play_cap, 1);
        // 2026-11-24 真机:长答话那轮 tts 200 后连续块只 5,632,6,144 建不出,答话上了屏却没声。
        // 4,096(≈85ms@24k) 那块容得下;缓冲变小只削平滑度,发送端本有 500ms 阻塞回压,不改正确性。
        if (!my_play) { play_cap = DS_PLAY_BUF * 2 / 3; my_play = xStreamBufferCreate(play_cap, 1); }
        if (!my_play) { unlock(); http_abort(th); fail("内存不足(缓冲)", NULL); goto out; }
        s_tts_ring_on = false;
        mimo_play_gate_init(&s_play_gate, 0);
        s_play_gate.upstream_done = true;
    }
    s_play = my_play;                        // DS=播放环;MiMo=ingest(flash ring 由 s_tts_ring_on 优先接管)
    if (s_abort) { unlock(); http_abort(th); goto done; }
    s_state = DS_PLAY;
    unlock();
    // MiMo 流未收完不归还画布:实测归还 ~30KB 瞬间把 free 打到 8.8K,TLS 读缓冲 alloc 失败断链
    // (r20 轮2)。画布由 turn_end 统一归还;DS 路径照旧(TLS 马上关)。
    if (!use_tts_flash) demo_stream_ds_heap(false);   // MP3 资源落定后再归还画布(锁外:它会拿 LVGL 锁)
    if (use_tts_flash) {
        int mr = use_mgw ? mgw_tts_consume(th) : mimo_tts_consume(th);
        if (mr < 0) {
            const char *why = use_mgw ? mgw_fail_text(mr) : mimo_fail_text(mr);
            http_abort(th);
            fail(why, my_play);
            goto out;
        }
        // MP3 到达快于播放:流收完后 ring 里还有压缩数据,等它播干再收尾,
        // 否则 turn_end 一切 IDLE,audio_task 退出,尾巴被吞。
        for (int i = 0; i < 1200 && !s_abort; i++) {
            if (mimo_fr_avail(&s_tts_ring) == 0) break;
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        s_play_gate.upstream_done = true;
    } else {
        char tb[DS_TTS_CHUNK];               // 响应体即 PCM,经 streambuf 转交喇叭
        int n;
        while ((n = esp_http_client_read(th, tb, sizeof(tb))) > 0) {
            if (s_abort || s_state != DS_PLAY) break;
            size_t off = 0;
            while (off < (size_t)n) {
                size_t w = xStreamBufferSend(my_play, tb + off, (size_t)n - off,
                                             pdMS_TO_TICKS(500));
                // fail() 内部已 turn_end 收尾(含删 my_play)。此处若只 break,会落到 done: 再
                // turn_end 一次 → 同一块 StreamBuffer 二次释放(2026-11-25 审查 P0)。
                if (w == 0) { fail("播放中断", my_play); http_abort(th); goto out; }
                off += w;
            }
            if (s_state != DS_PLAY) break;
        }
    }
    if (use_tts_flash && !tts_flash_writer_finishwait()) {
        fail("播报:flash缓冲写入失败", my_play);
        http_abort(th);
        goto out;
    }
    s_play_gate.upstream_done = true;       // flash writer 也排空后:残余无论多少都放行播干
    if (s_state == DS_PLAY) {               // 等 audio_task 把缓冲播干(上限 90s)
        // 2026-11-24:这段原先无日志,一卡就是静默 40~90 秒,看着像死机。进出各打一行,
        // 真卡时一眼看出它耗了多久、缓冲还剩多少,不用再靠「等满 90 秒」去猜。
        int64_t t0 = esp_timer_get_time();
        ESP_LOGI(TAG, "play wait start avail=%u maxblk=%u",
                 (unsigned)(use_tts_flash ? tts_buffered_avail() :
                            (my_play ? xStreamBufferBytesAvailable(my_play) : 0)),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        while (!s_abort &&
               (use_tts_flash ? tts_buffered_avail() :
                (my_play ? xStreamBufferBytesAvailable(my_play) : 0)) > 0 &&
               esp_timer_get_time() - t0 < 90000000) {
            esp_task_wdt_reset();            // item102:等音频时补喂狗,别让看门狗误杀
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        ESP_LOGI(TAG, "play wait end ms=%d avail=%u abort=%d",
                 (int)((esp_timer_get_time() - t0) / 1000),
                 (unsigned)(use_tts_flash ? tts_buffered_avail() :
                            (my_play ? xStreamBufferBytesAvailable(my_play) : 0)),
                 (int)s_abort);
    }
done:
    turn_end("", my_play, answer_complete);
out:
    http_cleanup(hc);                        // 批一:轮毕析构句柄(连接一并回收),跨轮不占堆
    free(user); free(reply); free(resp); free(rd);
    vTaskDelete(NULL);
}

void ds_turn_stop(void) {
    lock();
    if (s_state != DS_REC) { unlock(); return; }
    s_state = DS_THINK;
    unlock();
    ESP_LOGI(TAG, "turn_stop rec_len=%u free=%u",
             (unsigned)s_rec_len, (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    // 延时埋点:录音毕,开新一轮计时
    s_lat_stop_us = esp_timer_get_time();
    s_lat_asr_us = s_lat_chat_us = s_lat_voice_us = 0;
    s_lat_voiced_logged = false;
    if (s_rec_len < DS_SR / 4) {            // <125ms 视为误触
        s_state = DS_IDLE;
        stream_set_paused(false);
        demo_stream_ds_notify(0, "");
        return;
    }
    demo_stream_ds_notify(0, "识别中…");
    if (xTaskCreate(ds_task, "ds_cloud", 13312, NULL, 4, NULL) != pdPASS) {
        fail("上云任务创建失败", NULL);
    }
}

// 隐藏对话轮(2026-12-02 定时新闻):免录音免 ASR,txt 直接作 user 上云。
// 状态机与 ds_turn_stop 的 THINK 段同构;互斥沿用:THINK/REC/PLAY 忙即拒(调用方先查)。
void ds_turn_text(const char *txt) {
    if (!ds_ready()) return;
    // v1.5:空串=板载 RSS 材料轮(s_news_material 已由 ds_news_try_rss 置位);非空=自搜 prompt 轮
    if (!s_news_material && !s_zhihu_material && (!txt || !txt[0])) return;
    lock();
    if (s_state != DS_IDLE) { unlock(); return; }   // 忙即跳过,不抢轮
    demo_stream_msg_clear();
    s_abort = false;
    s_news_turn = true;
    s_state = DS_THINK;
    unlock();
    stream_set_paused(true);
    demo_stream_ds_notify(0, "新闻播报…");
    if (xTaskCreate(ds_task, "ds_cloud", 13312, NULL, 4, NULL) != pdPASS) {
        s_news_turn = false;
        fail("上云任务创建失败", NULL);
    }
}

// 上云链路自检(2026-11-23):0.5s 静音走一遍 ASR,只打日志不上屏。免按键复现「卡 THINK」。
void ds_selftest(void) {
    if (!ds_ready()) { ESP_LOGW(TAG, "selftest: ds not ready"); return; }   // 先建 auth,否则 401
    demo_playback_msg_trim(true);            // 与真机同账:TLS 窗口让渡画布
    static const char ds_pre[] = "--dsb\r\nContent-Disposition: form-data; "
        "name=\"file\"; filename=\"t.wav\"\r\nContent-Type: audio/wav\r\n\r\n";
    static const char ds_post[] = "\r\n--dsb--\r\n";
    char sf_pre[288], sf_post[32];
    const char *pre = ds_pre, *post = ds_post, *asr_url = DS_URL_ASR, *ctype =
        "multipart/form-data; boundary=dsb", *auth = s_auth;
    size_t pre_len = sizeof(ds_pre) - 1, post_len = sizeof(ds_post) - 1;
    if (s_asr == ASR_SF) {
        char amodel[96];
        sf_model_pick("amodel", SF_ASR_MODEL_CFG, SF_ASR_MODEL_DEF, amodel, sizeof(amodel));
        pre_len = sf_multipart_pre(sf_pre, sizeof(sf_pre), amodel, "t.wav");
        post_len = sf_multipart_post(sf_post, sizeof(sf_post));
        pre = sf_pre; post = sf_post; asr_url = SF_URL_ASR;
        ctype = "multipart/form-data; boundary=" SF_MULTIPART_BOUNDARY;
        auth = s_sf_auth;
    }
    enum { N = DS_SR };                        // 0.5s @16k 单声道 16bit = 16000B
    uint8_t *pcm = heap_caps_malloc(N, MALLOC_CAP_8BIT);
    char *resp = heap_caps_malloc(DS_RESP_CAP, MALLOC_CAP_8BIT);   // ds_chat 恒按 DS_RESP_CAP 写,给小即溢出
    if (!pcm || !resp) { ESP_LOGW(TAG, "selftest: no mem"); free(pcm); free(resp); return; }
    memset(pcm, 0, N);
    uint8_t wav[44];
    wav_hdr(wav, N, DS_SR);
    int total = (int)(pre_len + 44 + N + post_len);
    ESP_LOGI(TAG, "selftest: open total=%d free=%u cloud=%s", total,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             s_asr == ASR_SF ? "siliconflow" : (s_asr == ASR_MGW ? "magpie" : "deepseek"));
    esp_http_client_handle_t hc = NULL;          // 批一:自检同走复用句柄(ASR→chat 只握手一次)
    esp_http_client_handle_t h = http_open_auth(&hc, asr_url, ctype, total, 20000, auth);
    if (!h) { ESP_LOGW(TAG, "selftest: open fail"); http_cleanup(hc); free(pcm); free(resp); return; }
    ESP_LOGI(TAG, "selftest: conn free=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    int64_t dl = http_deadline_ms(20000);
    int bad = http_write_all(h, pre, pre_len, dl, "selftest") || http_write_all(h, wav, 44, dl, "selftest") ||
              http_write_all(h, pcm, N, dl, "selftest");
    ESP_LOGI(TAG, "selftest: body sent bad=%d free=%u", bad,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    if (!bad) bad = http_write_all(h, post, post_len, dl, "selftest");
    if (bad) http_abort(h);                          // 半途坏:关死连接,防读到脏流
    int rc = bad ? -1 : http_read_resp(h, resp, 2048, dl, "selftest");
    ESP_LOGI(TAG, "selftest: asr rc=%d free=%u body=%.80s", rc,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), resp);
    if (rc == 200) {                            // 顺路验 chat 与正文解析(flash 响应体积)
        rc = ds_chat(&hc, "说一句你好", resp, false, true);
        ESP_LOGI(TAG, "selftest: chat rc=%d got=%d len=%u txt=%.40s free=%u", rc,
                 (int)(resp[0] != 0), (unsigned)strlen(resp), resp,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    }
    http_cleanup(hc);
    demo_playback_msg_trim(false);
    free(pcm); free(resp);
}
