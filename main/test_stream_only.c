// 临时测试固件(TEST_STREAM_ONLY):纯推流、不启 LVGL,用来验证「双条带异步 DMA」。
// 只编进测试版 build-test;正式版 app_main 在 main.c,被宏排除。
#ifdef TEST_STREAM_ONLY
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "bsp_display.h"
int prov_get(const char *key, char *buf, size_t cap);   // provision.c
#include "stream_video.h"

static const char *TAG = "teststream";

static void on_ip(void *a, esp_event_base_t b, int32_t id, void *d) {
    (void)a; (void)b; (void)id; (void)d;
    stream_video_wifi_up(true);
    ESP_LOGI(TAG, "wifi up");
}
static void on_disc(void *a, esp_event_base_t b, int32_t id, void *d) {
    (void)a; (void)b; (void)id; (void)d;
    stream_video_wifi_up(false);
    esp_wifi_connect();
}

void app_main(void) {
    ESP_LOGI(TAG, "TEST_STREAM_ONLY 测试版:纯推流,无 LVGL");
    nvs_flash_init();
    if (bsp_display_init() != ESP_OK) { ESP_LOGE(TAG, "display init fail"); return; }
    bsp_display_backlight(100);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&ic));
    esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, on_disc, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip, NULL, NULL);
    wifi_config_t c = {0};
    strlcpy((char *)c.sta.ssid, CONFIG_DEMO_WIFI_SSID, sizeof(c.sta.ssid));
    strlcpy((char *)c.sta.password, CONFIG_DEMO_WIFI_PASSWORD, sizeof(c.sta.password));
    char v[64];
    if (prov_get("ssid", v, sizeof(v)) > 0) strlcpy((char *)c.sta.ssid, v, sizeof(c.sta.ssid));
    if (prov_get("pass", v, sizeof(v)) > 0) strlcpy((char *)c.sta.password, v, sizeof(c.sta.password));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &c));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_wifi_connect();
    if (!stream_video_enter()) ESP_LOGE(TAG, "stream_video_enter fail");
    while (1) vTaskDelay(pdMS_TO_TICKS(1000));
}
#endif
