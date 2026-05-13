/*
 * ESP32-S3 Internet Radio Stream Reader with HLS/AAC support
 * Main: system and WiFi initialization
 */

#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "driver/gpio.h"

// Audio Decoders
#include "esp_audio_dec.h"
#include "esp_aac_dec.h"
#include "esp_mp3_dec.h"

// Task modules
#include "icecast_task.h"
#include "decoder_task.h"
#include "process_audio.h"
#include "led_control.h"
#include "stream_config.h"

static const char *TAG = "RADIO_STREAM";

// WiFi configuration
#include "credentials.h"
#define MAX_RETRY 5

// WiFi credentials array (8 pairs)
typedef struct {
    const char* ssid;
    const char* password;
} wifi_credentials_t;

static const wifi_credentials_t wifi_credentials[8] = {
    {WIFI_SSID_0, WIFI_PASS_0},
    {WIFI_SSID_1, WIFI_PASS_1},
    {WIFI_SSID_2, WIFI_PASS_2},
    {WIFI_SSID_3, WIFI_PASS_3},
    {WIFI_SSID_4, WIFI_PASS_4},
    {WIFI_SSID_5, WIFI_PASS_5},
    {WIFI_SSID_6, WIFI_PASS_6},
    {WIFI_SSID_7, WIFI_PASS_7}
};

// 8 radio stations (validated with tools/fetch_stream.py)
const stream_config_t stream_config[8] = {
    /* 0 */ { "http://icestreaming.rai.it/1.mp3",                       FMT_MP3, "Rai Radio 1" },  // 256 kbps, 44.1 kHz, redirect to msvdn CDN
    /* 1 */ { "http://icestreaming.rai.it/2.mp3",                       FMT_MP3, "Rai Radio 2" },  // 256 kbps, 44.1 kHz, redirect to msvdn CDN
    /* 2 */ { "https://icecast.unitedradio.it/Radio105.mp3",            FMT_MP3, "Radio 105"   },  // 128 kbps, 48 kHz
    /* 3 */ { "https://streamingv2.shoutcast.com/rtl-1025",             FMT_MP3, "RTL 102.5"   },  // 320 kbps, 44.1 kHz (highest bitrate)
//    /* 3 */ { "http://shoutcast.rtl.it:3010/stream/1/",             FMT_MP3, "RTL 102.5"   },  // 320 kbps, 44.1 kHz (highest bitrate)
    /* 4 */ { "https://rfimonde64k.ice.infomaniak.ch/rfimonde-64.mp3",  FMT_MP3, "RFI Monde"   },  // 64 kbps, 22.05 kHz, MPEG-2 Layer III
    /* 5 */ { "https://dispatcher.rndfnk.com/br/br2/live/mp3/mid",      FMT_MP3, "BR Bayern 2" },  // 128 kbps, 48 kHz, redirect with token
    /* 6 */ { "https://topfm-live.cast.addradio.de/topfm/live/aac/low", FMT_AAC, "Radio Top FM"},  // 63 kbps, 22.05 kHz, AAC-LC
    /* 7 */ { "https://icecast.vrtcdn.be/radio1-high.mp3",              FMT_MP3, "VRT Radio 1" },  // 128 kbps, 44.1 kHz
};

// GPIO for rotary switch (3 bits = 8 positions), BOOT button and optional jumper
#define GPIO_SWITCH_BIT0  40
#define GPIO_SWITCH_BIT1  41
#define GPIO_SWITCH_BIT2  42
#define GPIO_BOOT_BUTTON  0
#define GPIO_OPT_JUMPER   3

// NVS namespace and key for saving credentials selection
#define NVS_NAMESPACE "stream2AM"
#define NVS_KEY_WIFI_SEL "wifi_sel"

// Rotary switch selection (0-7) - used by icecast_task to index stream_config[]
volatile uint8_t switch_sel = 0;

// Optional jumper (GPIO3) - 1=closed, 0=open
volatile uint8_t opt_jumper_on = 0;

// WiFi
static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT BIT1
static int s_retry_num = 0;

// Global variables accessible by tasks (declared extern in headers)
esp_audio_dec_handle_t aac_decoder = NULL;
esp_audio_dec_handle_t mp3_decoder = NULL;
RingbufHandle_t pcm_ringbuf;
RingbufHandle_t frame_ringbuf;
esp_audio_dec_info_t dec_info = {0};

// Codec the decoder task should use right now. Written by icecast_task on
// each new connection from stream_config[switch_sel].format. Default
// FMT_AAC matches station 0 worst-case but is overwritten before any data flows.
volatile stream_format_t current_format = FMT_AAC;

// Shared LED usage
SemaphoreHandle_t led_mutex = NULL;

/* Read WiFi selection saved in NVS (returns 0-7, default 0) */
static uint8_t nvs_read_wifi_selection(void)
{
    nvs_handle_t nvs_handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs_handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS open failed, using default WiFi 0");
        return 0;
    }

    uint8_t wifi_sel = 0;
    err = nvs_get_u8(nvs_handle, NVS_KEY_WIFI_SEL, &wifi_sel);
    nvs_close(nvs_handle);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS read failed, using default WiFi 0");
        return 0;
    }

    wifi_sel &= 0x07;  // Mask 3 bits (0-7)
    ESP_LOGI(TAG, "NVS: WiFi selection = %d", wifi_sel);
    return wifi_sel;
}

/* Save WiFi selection in NVS */
static void nvs_save_wifi_selection(uint8_t selection)
{
    selection &= 0x07;  // Mask 3 bits (0-7)

    nvs_handle_t nvs_handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS open failed: %s", esp_err_to_name(err));
        return;
    }

    err = nvs_set_u8(nvs_handle, NVS_KEY_WIFI_SEL, selection);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS write failed: %s", esp_err_to_name(err));
        nvs_close(nvs_handle);
        return;
    }

    err = nvs_commit(nvs_handle);
    nvs_close(nvs_handle);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "NVS: WiFi selection %d saved", selection);
    } else {
        ESP_LOGE(TAG, "NVS commit failed: %s", esp_err_to_name(err));
    }
}

/* WiFi event handler */
static void event_handler(void* arg, esp_event_base_t event_base,
                         int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_retry_num < MAX_RETRY) {
            esp_wifi_connect();
            s_retry_num++;
            ESP_LOGI(TAG, "Retrying WiFi connection");
        } else {
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(TAG, "Got IP:" IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_num = 0;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

/* WiFi init with credentials selection from NVS */
void wifi_init_sta(uint8_t wifi_sel)
{
    wifi_sel &= 0x07;  // Mask 3 bits (0-7)
    const wifi_credentials_t *cred = &wifi_credentials[wifi_sel];

    ESP_LOGI(TAG, "WiFi initialization with credentials %d: SSID=%s", wifi_sel, cred->ssid);

    s_wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL, &instance_got_ip));

    wifi_config_t wifi_config = {
        .sta = {
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };

    // Copy SSID and password from selected credentials
    strncpy((char*)wifi_config.sta.ssid, cred->ssid, sizeof(wifi_config.sta.ssid) - 1);
    strncpy((char*)wifi_config.sta.password, cred->password, sizeof(wifi_config.sta.password) - 1);
    wifi_config.sta.ssid[sizeof(wifi_config.sta.ssid) - 1] = '\0';
    wifi_config.sta.password[sizeof(wifi_config.sta.password) - 1] = '\0';

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT, pdFALSE, pdFALSE, portMAX_DELAY);
    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "Connected to SSID:%s (WiFi sel %d)", cred->ssid, wifi_sel);
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "=== Internet Radio Stream - ESP32-S3 ===");

    // Initialize NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // GPIO configuration for rotary switch, BOOT button and optional jumper (internal pull-up, inverted reading)
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << GPIO_SWITCH_BIT0) | (1ULL << GPIO_SWITCH_BIT1) | (1ULL << GPIO_SWITCH_BIT2) |
                        (1ULL << GPIO_BOOT_BUTTON) | (1ULL << GPIO_OPT_JUMPER),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&io_conf);
    ESP_LOGI(TAG, "GPIO configured: switch (40,41,42) + BOOT (0) + jumper (3)");

    // Initialize RGB LED
    led_init();

    // Read WiFi selection from NVS (default 0)
    uint8_t wifi_sel = nvs_read_wifi_selection();

    // Read current switch and initialize switch_sel
    uint8_t bit0 = !gpio_get_level(GPIO_SWITCH_BIT0);  // Inverted (pull-up)
    uint8_t bit1 = !gpio_get_level(GPIO_SWITCH_BIT1);
    uint8_t bit2 = !gpio_get_level(GPIO_SWITCH_BIT2);
    switch_sel = (bit2 << 2) | (bit1 << 1) | bit0;

    // Read optional jumper
    opt_jumper_on = !gpio_get_level(GPIO_OPT_JUMPER);  // Inverted: 0=open, 1=closed

    ESP_LOGI(TAG, "Initial switch: %d (WiFi sel from NVS: %d), Jumper: %d", switch_sel, wifi_sel, opt_jumper_on);

    // Initialize AAC decoder with ADTS configuration. aac_plus_enable=true so
    // we can also handle HE-AAC streams if encountered.
    esp_aac_dec_cfg_t aac_cfg = {
        .sample_rate     = 0,     // auto-detect from ADTS header
        .channel         = 0,     // auto-detect from ADTS header
        .bits_per_sample = 0,     // auto-detect from ADTS header
        .no_adts_header  = false, // stream has ADTS header
        .aac_plus_enable = true,  // also accept HE-AAC
    };

    esp_audio_err_t err = esp_aac_dec_open(&aac_cfg, sizeof(aac_cfg), (void **)&aac_decoder);
    if (err != ESP_AUDIO_ERR_OK || !aac_decoder) {
        ESP_LOGE(TAG, "AAC decoder initialization error: %d", err);
        return;
    }
    ESP_LOGI(TAG, "AAC decoder initialized (ADTS mode, HE-AAC enabled)");

    // Initialize MP3 decoder (config can be NULL/0 per espressif docs).
    err = esp_mp3_dec_open(NULL, 0, (void **)&mp3_decoder);
    if (err != ESP_AUDIO_ERR_OK || !mp3_decoder) {
        ESP_LOGE(TAG, "MP3 decoder initialization error: %d", err);
        return;
    }
    ESP_LOGI(TAG, "MP3 decoder initialized");

    // Silence both decoders' per-frame error logs (we get partial frames at
    // stream open and on switch; the decoders are noisy about it).
    esp_log_level_set("ESP_AAC_DEC", ESP_LOG_NONE);
    esp_log_level_set("ESP_MP3_DEC", ESP_LOG_NONE);

    // Create PCM ringbuffer (to smooth decode irregularities)
    pcm_ringbuf = xRingbufferCreate(PCM_RINGBUF_SIZE, RINGBUF_TYPE_BYTEBUF);
    if (!pcm_ringbuf) {
        ESP_LOGE(TAG, "PCM ring buffer error");
        esp_aac_dec_close(aac_decoder);
        esp_mp3_dec_close(mp3_decoder);
        return;
    }
    ESP_LOGI(TAG, "PCM ringbuffer: %d KB", PCM_RINGBUF_SIZE / 1024);

    // Audio frame ringbuffer (NOSPLIT, 32 KB). Carries complete AAC ADTS or
    // MP3 frames. e.g. 32 KB matches ~1 s of audio at 256 kbps and ~4 s at 64 kbps,
    // small enough to keep the burst-drain latency benefit.
    frame_ringbuf = xRingbufferCreate(FRAME_RINGBUF_SIZE, RINGBUF_TYPE_NOSPLIT);
    if (!frame_ringbuf) {
        ESP_LOGE(TAG, "AAC ring buffer error");
        esp_aac_dec_close(aac_decoder);
        esp_mp3_dec_close(mp3_decoder);
        return;
    }
    ESP_LOGI(TAG, "AAC framebuffer: %d KB", FRAME_RINGBUF_SIZE / 1024);

    // Create mutex for LED control
    led_mutex = xSemaphoreCreateMutex();
    if (!led_mutex) {
        ESP_LOGE(TAG, "LED mutex creation error");
        esp_aac_dec_close(aac_decoder);
        esp_mp3_dec_close(mp3_decoder);
        return;
    }

    // Initialize WiFi with credentials from NVS
    ESP_LOGI(TAG, "WiFi initialization...");
    wifi_init_sta(wifi_sel);
    vTaskDelay(pdMS_TO_TICKS(3000));

    // Create tasks: audio on Core 1, decoder + icecast on Core 0.
    xTaskCreatePinnedToCore(audio_process_task, "audio",   4096, (void *)pcm_ringbuf, 6, NULL, 1);
    xTaskCreatePinnedToCore(decoder_task,       "decoder", 8192, NULL,                4, NULL, 0);
    xTaskCreatePinnedToCore(icecast_task,       "icecast", 8192, NULL,                5, NULL, 0);

    ESP_LOGI(TAG, "System ready - streaming internet radio");

    // Main loop - read switch every 1s, monitor heap every 60s
    uint32_t loop_count = 0;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        loop_count++;

        // Read rotary switch (GPIO 40, 41, 42 with pull-up, inverted reading)
        uint8_t bit0 = !gpio_get_level(GPIO_SWITCH_BIT0);
        uint8_t bit1 = !gpio_get_level(GPIO_SWITCH_BIT1);
        uint8_t bit2 = !gpio_get_level(GPIO_SWITCH_BIT2);
        uint8_t new_switch = (bit2 << 2) | (bit1 << 1) | bit0;

        // Update switch_sel if changed; flash green to confirm to the user.
        if (new_switch != switch_sel) {
            ESP_LOGI(TAG, "Switch: %d -> %d (%s)", switch_sel, new_switch,
                     stream_config[new_switch].name);
            switch_sel = new_switch;
            led_flash(0, 255, 0, 100);
        }

        // Read optional jumper (GPIO 3 with pull-up, inverted reading)
        opt_jumper_on = !gpio_get_level(GPIO_OPT_JUMPER);

        // Check BOOT button (GPIO 0, pull-up, active low)
        if (gpio_get_level(GPIO_BOOT_BUTTON) == 0) {
            // BOOT pressed: save current selection in NVS
            ESP_LOGI(TAG, "BOOT pressed: saving WiFi sel %d in NVS", switch_sel);
            nvs_save_wifi_selection(switch_sel);

            // Flash blue LED for 100ms (before release)
            led_flash(0, 0, 255, 100);

            // Wait for button release (debounce)
            while (gpio_get_level(GPIO_BOOT_BUTTON) == 0) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            ESP_LOGI(TAG, "BOOT released");
        }

        // Monitor heap every 60s
        if (loop_count % 60 == 0) {
            ESP_LOGI(TAG, "Heap: %lu bytes", esp_get_free_heap_size());
        }
    }
}
