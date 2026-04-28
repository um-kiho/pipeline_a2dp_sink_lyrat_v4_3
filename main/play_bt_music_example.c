/* ESP32-LyraT V4.3: phone -> A2DP -> I2S -> ES8388 (pins: components/audio_board/lyrat_v4_3)
   Based on pipeline_a2dp_sink_stream (Public Domain / CC0). */
#include "esp_log.h"
#include "esp_bt.h"
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"
#include "esp_peripherals.h"

#include "nvs_flash.h"
#include "audio_element.h"
#include "audio_pipeline.h"
#include "audio_event_iface.h"
#include "i2s_stream.h"
#include "input_key_service.h"
#include "filter_resample.h"
#include "periph_touch.h"
#include "board.h"
#include "audio_hal.h"
#include "a2dp_stream.h"

#if CONFIG_A1S_DAC_TONE_SELFTEST
#include "tone_stream.h"
#include "mp3_decoder.h"
#if __has_include("audio_tone_uri.h")
#include "audio_tone_uri.h"
#else
#error "A1S_DAC_TONE_SELFTEST needs audio_tone_uri.h (audio_flash_tone component path in project CMakeLists.txt)"
#endif
#endif

static const char *TAG = "LYRAT_BT_SINK";
/** Classic BT friendly name (phone: Settings / Bluetooth / pair new device). */
#define BT_A2DP_DEVICE_NAME "ESP32-LyraT-BT"
/* Custom jack detect wiring: GPIO39 is shared with MODE key by default on LyraT V4.3. */
#define A1S_HP_DETECT_GPIO GPIO_NUM_39
#define A1S_HP_INSERT_LEVEL 0

static esp_periph_handle_t bt_periph = NULL;
static audio_hal_handle_t s_a1s_codec_hal;
/** Last negotiated A2DP rate (used after pipeline recover so I2S is not stuck at default). */
static int s_bt_music_sr = 44100;
static int s_bt_music_bits = 16;
static int s_bt_music_ch = 2;
static bool s_a1s_hp_inserted;

static void a1s_codec_boost_volume(void)
{
    if (s_a1s_codec_hal) {
        (void)audio_hal_set_volume(s_a1s_codec_hal, AUDIO_HAL_VOL_DEFAULT);
    }
}

static void a1s_set_pa_from_hp_state(bool inserted)
{
    if (!s_a1s_codec_hal) {
        return;
    }
    esp_err_t e = audio_hal_enable_pa(s_a1s_codec_hal, !inserted);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "audio_hal_enable_pa(%d) failed: %s", (int)!inserted, esp_err_to_name(e));
        return;
    }
    ESP_LOGI(TAG, "Headphone %s -> AMP_PA %s",
             inserted ? "inserted" : "removed",
             inserted ? "OFF" : "ON");
}

static void a1s_hp_detect_task(void *arg)
{
    (void)arg;
    int last = gpio_get_level(A1S_HP_DETECT_GPIO);
    s_a1s_hp_inserted = (last == A1S_HP_INSERT_LEVEL);
    a1s_set_pa_from_hp_state(s_a1s_hp_inserted);

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(30));
        int lv = gpio_get_level(A1S_HP_DETECT_GPIO);
        if (lv == last) {
            continue;
        }
        /* Small debounce for jack mechanical bounce. */
        vTaskDelay(pdMS_TO_TICKS(40));
        int stable = gpio_get_level(A1S_HP_DETECT_GPIO);
        if (stable != lv) {
            continue;
        }
        last = stable;
        bool inserted = (stable == A1S_HP_INSERT_LEVEL);
        if (inserted != s_a1s_hp_inserted) {
            s_a1s_hp_inserted = inserted;
            a1s_set_pa_from_hp_state(inserted);
        }
    }
}

/** Runs before internal A2DP handler; refresh DAC volume when stream starts (AVRCP can set 0). */
static void a1s_a2dp_user_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param)
{
    if (event == ESP_A2D_AUDIO_STATE_EVT && param->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED) {
        a1s_codec_boost_volume();
        ESP_LOGI(TAG, "A2DP media started: check phone is playing music and volume is up");
    }
}

static void a1s_bt_set_scan_connectable_discoverable(void)
{
#if (ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(4, 0, 0))
    esp_err_t e = esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
#else
    esp_err_t e = esp_bt_gap_set_scan_mode(ESP_BT_SCAN_MODE_CONNECTABLE_DISCOVERABLE);
#endif
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "esp_bt_gap_set_scan_mode failed: %s", esp_err_to_name(e));
    } else {
        ESP_LOGI(TAG, "BT scan: connectable + general discoverable (OS Settings / Bluetooth)");
    }
}

static void a1s_bt_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_BT_GAP_CONFIG_EIR_DATA_EVT:
        ESP_LOGI(TAG, "EIR config done status=%d type_count=%u",
                 (int)param->config_eir_data.stat, (unsigned)param->config_eir_data.eir_type_num);
        if (param->config_eir_data.stat == ESP_BT_STATUS_SUCCESS) {
            /* Some stacks clear inquiry visibility until scan mode is set again after EIR. */
            a1s_bt_set_scan_connectable_discoverable();
        }
        break;
    default:
        break;
    }
}

/** After device name is set: push name (+ UUIDs) into inquiry EIR for phones that hide unnamed BR/EDR devices. */
static void a1s_bt_config_eir(void)
{
    esp_bt_eir_data_t eir = {0};
    eir.fec_required = true;
    eir.include_name = true;
    eir.include_uuid = true;
    eir.include_txpower = false;
    eir.flag = ESP_BT_EIR_FLAG_GEN_DISC;

    esp_err_t e = esp_bt_gap_config_eir_data(&eir);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "esp_bt_gap_config_eir_data failed: %s", esp_err_to_name(e));
    } else {
        ESP_LOGI(TAG, "EIR update queued (name + service UUIDs + GenDisc flag)");
    }
}

static void a1s_bt_log_br_addr(void)
{
    const uint8_t *m = esp_bt_dev_get_address();
    if (m) {
        ESP_LOGI(TAG, "BR addr %02x:%02x:%02x:%02x:%02x:%02x (match if scan shows no name)",
                 m[0], m[1], m[2], m[3], m[4], m[5]);
    }
}

static void a1s_bt_set_visible_name(void)
{
    esp_err_t e = esp_bt_gap_set_device_name(BT_A2DP_DEVICE_NAME);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "esp_bt_gap_set_device_name failed: %s", esp_err_to_name(e));
    } else {
        ESP_LOGI(TAG, "BT name: %s", BT_A2DP_DEVICE_NAME);
    }
    a1s_bt_set_scan_connectable_discoverable();
}

static void a1s_bt_delayed_visibility_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1500));
    ESP_LOGI(TAG, "Re-applying BT name + discoverable (helps some Android/iOS caches)");
    a1s_bt_set_visible_name();
    a1s_bt_config_eir();
    vTaskDelete(NULL);
}

/** After A2DP (and related GAP) init: advertise as A/V loudspeaker so phones list it as an audio device. */
static void a1s_bt_set_speaker_cod(void)
{
    esp_bt_cod_t cod = {0};
    cod.major = ESP_BT_COD_MAJOR_DEV_AV;
    cod.minor = 4; /* Baseband minor: Loudspeaker (Audio/Video major) */
    cod.service = (uint32_t)(ESP_BT_COD_SRVC_RENDERING | ESP_BT_COD_SRVC_AUDIO);

    esp_err_t e = esp_bt_gap_set_cod(cod, ESP_BT_INIT_COD);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "esp_bt_gap_set_cod failed: %s", esp_err_to_name(e));
    } else {
        ESP_LOGI(TAG, "Classic BT Class of Device: A/V + Loudspeaker (helps phone BT scan)");
    }
}

static esp_err_t input_key_service_cb(periph_service_handle_t handle, periph_service_event_t *evt, void *ctx)
{
    if (evt->type == INPUT_KEY_SERVICE_ACTION_CLICK_RELEASE) {
        ESP_LOGI(TAG, "[ * ] input key id is %d", (int)evt->data);
        switch ((int)evt->data) {
            case INPUT_KEY_USER_ID_PLAY:
                ESP_LOGI(TAG, "[ * ] [Play] play");
                periph_bt_play(bt_periph);
                break;
            case INPUT_KEY_USER_ID_SET:
                ESP_LOGI(TAG, "[ * ] [Set] pause");
                periph_bt_pause(bt_periph);
                break;
#if (ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(4, 0, 0))
            case INPUT_KEY_USER_ID_VOLUP:
                ESP_LOGI(TAG, "[ * ] [Vol+] volume up");
                periph_bt_volume_up(bt_periph);
                break;
            case INPUT_KEY_USER_ID_VOLDOWN:
                ESP_LOGI(TAG, "[ * ] [Vol-] volume down");
                periph_bt_volume_down(bt_periph);
                break;
#endif
        }
    } else if (evt->type == INPUT_KEY_SERVICE_ACTION_PRESS) {
        ESP_LOGI(TAG, "[ * ] input key id is %d", (int)evt->data);
        switch ((int)evt->data) {
            case INPUT_KEY_USER_ID_VOLUP:
                ESP_LOGI(TAG, "[ * ] [Vol+] long press: next");
                periph_bt_avrc_next(bt_periph);
                break;
            case INPUT_KEY_USER_ID_VOLDOWN:
                ESP_LOGI(TAG, "[ * ] [Vol-] long press: previous");
                periph_bt_avrc_prev(bt_periph);
                break;
        }

    }
    return ESP_OK;
}

/** After A2DP disconnect the BT element reports INPUT_DONE and the pipeline can stop; without this the app tears down BT and reconnect fails. */
static TickType_t s_a1s_last_pipeline_recover_tick;

static void a1s_element_stop_if_busy(audio_element_handle_t el)
{
    if (el == NULL) {
        return;
    }
    audio_element_state_t st = audio_element_get_state(el);
    if (st == AEL_STATE_RUNNING || st == AEL_STATE_PAUSED) {
        (void)audio_element_stop(el);
        if (audio_element_wait_for_stop_ms(el, 4000) != ESP_OK) {
            ESP_LOGW(TAG, "element stop wait timeout tag=%s",
                     audio_element_get_tag(el) ? audio_element_get_tag(el) : "?");
        }
    }
}

static void a1s_sink_recover_pipeline_after_bt_drop(audio_pipeline_handle_t pipeline,
                                                   audio_element_handle_t bt_el,
                                                   audio_element_handle_t i2s_el,
                                                   audio_element_handle_t filter_el)
{
    TickType_t now = xTaskGetTickCount();
    if ((now - s_a1s_last_pipeline_recover_tick) < pdMS_TO_TICKS(500)) {
        return;
    }
    s_a1s_last_pipeline_recover_tick = now;

    ESP_LOGI(TAG, "BT audio path dropped: restart pipeline for reconnect");

    if (audio_pipeline_stop(pipeline) != ESP_OK) {
        a1s_element_stop_if_busy(filter_el);
        a1s_element_stop_if_busy(bt_el);
        a1s_element_stop_if_busy(i2s_el);
        (void)audio_pipeline_change_state(pipeline, AEL_STATE_INIT);
    } else {
        (void)audio_pipeline_wait_for_stop(pipeline);
    }

    (void)audio_pipeline_reset_ringbuffer(pipeline);
    (void)audio_pipeline_reset_elements(pipeline);

    esp_err_t pr = audio_pipeline_run(pipeline);
    if (pr != ESP_OK) {
        ESP_LOGE(TAG, "audio_pipeline_run after BT drop failed: %s", esp_err_to_name(pr));
    }
    a1s_codec_boost_volume();
#if !(CONFIG_ESP_LYRATD_MSC_V2_1_BOARD || CONFIG_ESP_LYRATD_MSC_V2_2_BOARD)
    if (s_bt_music_sr > 0 && i2s_el) {
        audio_element_set_music_info(i2s_el, s_bt_music_sr, s_bt_music_ch, s_bt_music_bits);
        (void)i2s_stream_set_clk(i2s_el, s_bt_music_sr, s_bt_music_bits, s_bt_music_ch);
    }
#endif
    a1s_bt_set_visible_name();
}

#if CONFIG_A1S_DAC_TONE_SELFTEST
/** Short MP3 from flash -> I2S -> ES8388 (same stack as pipeline_flash_tone). */
static void a1s_dac_tone_selftest(void)
{
    static const char *st = "A1S_TONE";
    ESP_LOGI(st, "DAC path test: flash tone -> MP3 -> I2S -> ES8388 (listen ~3s)");

    audio_pipeline_cfg_t pcfg = DEFAULT_AUDIO_PIPELINE_CONFIG();
    audio_pipeline_handle_t tp = audio_pipeline_init(&pcfg);
    if (tp == NULL) {
        ESP_LOGE(st, "pipeline init failed");
        return;
    }

    tone_stream_cfg_t tc = TONE_STREAM_CFG_DEFAULT();
    tc.type = AUDIO_STREAM_READER;
    audio_element_handle_t tone = tone_stream_init(&tc);

    i2s_stream_cfg_t ic = I2S_STREAM_CFG_DEFAULT();
    ic.type = AUDIO_STREAM_WRITER;
    audio_element_handle_t i2s_t = i2s_stream_init(&ic);

    mp3_decoder_cfg_t mc = DEFAULT_MP3_DECODER_CONFIG();
    audio_element_handle_t mp3 = mp3_decoder_init(&mc);

    if (!tone || !i2s_t || !mp3) {
        ESP_LOGE(st, "element init failed");
        if (tone) {
            audio_element_deinit(tone);
        }
        if (mp3) {
            audio_element_deinit(mp3);
        }
        if (i2s_t) {
            audio_element_deinit(i2s_t);
        }
        audio_pipeline_deinit(tp);
        return;
    }

    audio_pipeline_register(tp, tone, "tone");
    audio_pipeline_register(tp, mp3, "mp3");
    audio_pipeline_register(tp, i2s_t, "i2s");
    const char *tags[3] = {"tone", "mp3", "i2s"};
    audio_pipeline_link(tp, &tags[0], 3);
    audio_element_set_uri(tone, tone_uri[TONE_TYPE_WECHAT]);

#if !(CONFIG_ESP_LYRATD_MSC_V2_1_BOARD || CONFIG_ESP_LYRATD_MSC_V2_2_BOARD)
    (void)i2s_stream_set_clk(i2s_t, 44100, 16, 2);
#else
    (void)i2s_stream_set_clk(i2s_t, 48000, 16, 2);
#endif

    audio_event_iface_cfg_t ecf = AUDIO_EVENT_IFACE_DEFAULT_CFG();
    audio_event_iface_handle_t ev = audio_event_iface_init(&ecf);
    audio_pipeline_set_listener(tp, ev);
    (void)audio_pipeline_run(tp);

    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(8000);
    while (xTaskGetTickCount() < deadline) {
        audio_event_iface_msg_t msg;
        esp_err_t r = audio_event_iface_listen(ev, &msg, pdMS_TO_TICKS(400));
        if (r != ESP_OK) {
            continue;
        }
        if (msg.source_type == AUDIO_ELEMENT_TYPE_ELEMENT && msg.source == (void *)mp3
            && msg.cmd == AEL_MSG_CMD_REPORT_MUSIC_INFO) {
            audio_element_info_t mi = {0};
            audio_element_getinfo(mp3, &mi);
            (void)i2s_stream_set_clk(i2s_t, mi.sample_rates, mi.bits, mi.channels);
            continue;
        }
        if (msg.source_type == AUDIO_ELEMENT_TYPE_ELEMENT && msg.source == (void *)i2s_t
            && msg.cmd == AEL_MSG_CMD_REPORT_STATUS
            && (((int)msg.data == AEL_STATUS_STATE_STOPPED) || ((int)msg.data == AEL_STATUS_STATE_FINISHED))) {
            break;
        }
    }

    (void)audio_pipeline_stop(tp);
    (void)audio_pipeline_wait_for_stop(tp);
    (void)audio_pipeline_terminate(tp);
    audio_pipeline_unregister(tp, tone);
    audio_pipeline_unregister(tp, mp3);
    audio_pipeline_unregister(tp, i2s_t);
    audio_pipeline_remove_listener(tp);
    audio_event_iface_destroy(ev);
    audio_pipeline_deinit(tp);
    audio_element_deinit(tone);
    audio_element_deinit(mp3);
    audio_element_deinit(i2s_t);
    ESP_LOGI(st, "DAC path test finished");
}
#endif

void app_main(void)
{
    audio_pipeline_handle_t pipeline;
    audio_element_handle_t bt_stream_reader, i2s_stream_writer;
    audio_element_handle_t filter = NULL;

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }

    esp_log_level_set("*", ESP_LOG_INFO);
    esp_log_level_set(TAG, ESP_LOG_DEBUG);

    ESP_LOGI(TAG, "Audio path: phone --A2DP--> LyraT V4.3 --I2S--> ES8388 --> SP");

    ESP_LOGI(TAG, "[ 1 ] Init Bluetooth");
    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));
    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));
    ESP_ERROR_CHECK(esp_bluedroid_init());
    ESP_ERROR_CHECK(esp_bluedroid_enable());

    ESP_ERROR_CHECK(esp_bt_gap_register_callback(a1s_bt_gap_cb));
    a1s_bt_log_br_addr();
    a1s_bt_set_visible_name();

    ESP_LOGI(TAG, "[ 2 ] Start codec (LyraT V4.3 / ES8388, lyrat_v4_3/board_pins_config.c)");
    audio_board_handle_t board_handle = audio_board_init();
    s_a1s_codec_hal = board_handle->audio_hal;
    audio_hal_ctrl_codec(board_handle->audio_hal, AUDIO_HAL_CODEC_MODE_DECODE, AUDIO_HAL_CTRL_START);
    a1s_codec_boost_volume();

    gpio_config_t hp_cfg = {
        .pin_bit_mask = (1ULL << A1S_HP_DETECT_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&hp_cfg));
    if (xTaskCreate(a1s_hp_detect_task, "a1s_hp_det", 2048, NULL, 4, NULL) != pdPASS) {
        ESP_LOGW(TAG, "a1s_hp_det task create failed; PA auto-switch disabled");
    }

#if CONFIG_A1S_DAC_TONE_SELFTEST
    a1s_dac_tone_selftest();
#endif

    ESP_LOGI(TAG, "[ 3 ] Create audio pipeline for playback");
    audio_pipeline_cfg_t pipeline_cfg = DEFAULT_AUDIO_PIPELINE_CONFIG();
    pipeline = audio_pipeline_init(&pipeline_cfg);

    ESP_LOGI(TAG, "[4] Create i2s stream to write data to codec chip");
    i2s_stream_cfg_t i2s_cfg = I2S_STREAM_CFG_DEFAULT();
    i2s_cfg.type = AUDIO_STREAM_WRITER;
    i2s_stream_writer = i2s_stream_init(&i2s_cfg);
#if !(CONFIG_ESP_LYRATD_MSC_V2_1_BOARD || CONFIG_ESP_LYRATD_MSC_V2_2_BOARD)
    (void)i2s_stream_set_clk(i2s_stream_writer, s_bt_music_sr, s_bt_music_bits, s_bt_music_ch);
#endif

    ESP_LOGI(TAG, "[4.1] Get Bluetooth stream");
    a2dp_stream_config_t a2dp_config = {
        .type = AUDIO_STREAM_READER,
        .user_callback = {
            .user_a2d_cb = a1s_a2dp_user_cb,
        },
#if (ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(4, 0, 0))
        .audio_hal = board_handle->audio_hal,
#endif
    };
    bt_stream_reader = a2dp_stream_init(&a2dp_config);

    ESP_LOGI(TAG, "[4.2] Register all elements to audio pipeline");
    audio_pipeline_register(pipeline, bt_stream_reader, "bt");
    audio_pipeline_register(pipeline, i2s_stream_writer, "i2s");

    ESP_LOGI(TAG, "[4.3] Link: [BT]-->a2dp-->i2s_writer-->[LyraT V4.3 ES8388]");
#if (CONFIG_ESP_LYRATD_MSC_V2_1_BOARD || CONFIG_ESP_LYRATD_MSC_V2_2_BOARD)
    rsp_filter_cfg_t rsp_cfg = DEFAULT_RESAMPLE_FILTER_CONFIG();
    rsp_cfg.src_rate = 44100;
    rsp_cfg.src_ch = 2;
    rsp_cfg.dest_rate = 48000;
    rsp_cfg.dest_ch = 2;
    rsp_cfg.task_prio = 19;
    filter = rsp_filter_init(&rsp_cfg);
    audio_pipeline_register(pipeline, filter, "filter");
    i2s_stream_set_clk(i2s_stream_writer, 48000, 16, 2);
    const char *link_tag[3] = {"bt", "filter", "i2s"};
    audio_pipeline_link(pipeline, &link_tag[0], 3);
#else
    const char *link_tag[2] = {"bt", "i2s"};
    audio_pipeline_link(pipeline, &link_tag[0], 2);
#endif

    ESP_LOGI(TAG, "[ 5 ] Initialize peripherals");
    esp_periph_config_t periph_cfg = DEFAULT_ESP_PERIPH_SET_CONFIG();
    esp_periph_set_handle_t set = esp_periph_set_init(&periph_cfg);
    audio_board_key_init(set);

    ESP_LOGI(TAG, "[ 5.1 ] Create and start input key service");
    /* Exclude MODE key because GPIO39 is repurposed for headphone detect. */
    input_key_service_info_t input_key_info[] = {
        {
            .type = PERIPH_ID_BUTTON,
            .user_id = INPUT_KEY_USER_ID_REC,
            .act_id = BUTTON_REC_ID,
        },
        {
            .type = PERIPH_ID_TOUCH,
            .user_id = INPUT_KEY_USER_ID_SET,
            .act_id = BUTTON_SET_ID,
        },
        {
            .type = PERIPH_ID_TOUCH,
            .user_id = INPUT_KEY_USER_ID_PLAY,
            .act_id = BUTTON_PLAY_ID,
        },
        {
            .type = PERIPH_ID_TOUCH,
            .user_id = INPUT_KEY_USER_ID_VOLUP,
            .act_id = BUTTON_VOLUP_ID,
        },
        {
            .type = PERIPH_ID_TOUCH,
            .user_id = INPUT_KEY_USER_ID_VOLDOWN,
            .act_id = BUTTON_VOLDOWN_ID,
        },
    };
    input_key_service_cfg_t input_cfg = INPUT_KEY_SERVICE_DEFAULT_CONFIG();
    input_cfg.handle = set;
    periph_service_handle_t input_ser = input_key_service_create(&input_cfg);
    input_key_service_add_key(input_ser, input_key_info, (int)(sizeof(input_key_info) / sizeof(input_key_info[0])));
    periph_service_set_callback(input_ser, input_key_service_cb, NULL);

    ESP_LOGI(TAG, "[5.2] Create Bluetooth peripheral");
    bt_periph = bt_create_periph();

    ESP_LOGI(TAG, "[5.3] Start all peripherals");
    esp_periph_start(set, bt_periph);
    /* Re-apply name + discoverable after BT/A2DP registration (IDF 5.x). */
    a1s_bt_set_visible_name();
    a1s_bt_set_speaker_cod();
    a1s_bt_config_eir();

    if (xTaskCreate(a1s_bt_delayed_visibility_task, "a1s_bt_vis", 3072, NULL, 3, NULL) != pdPASS) {
        ESP_LOGW(TAG, "a1s_bt_vis task create failed; BT may still be OK");
    }

    ESP_LOGI(TAG, "[ 6 ] Set up  event listener");
    audio_event_iface_cfg_t evt_cfg = AUDIO_EVENT_IFACE_DEFAULT_CFG();
    audio_event_iface_handle_t evt = audio_event_iface_init(&evt_cfg);

    ESP_LOGI(TAG, "[6.1] Listening event from all elements of pipeline");
    audio_pipeline_set_listener(pipeline, evt);

    ESP_LOGI(TAG, "[ 7 ] Start audio_pipeline");
    audio_pipeline_run(pipeline);

    ESP_LOGI(TAG, "[ 8 ] Listen for all pipeline events");
    while (1) {
        audio_event_iface_msg_t msg;
        esp_err_t ret = audio_event_iface_listen(evt, &msg, portMAX_DELAY);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "[ * ] Event interface error : %d", ret);
            continue;
        }

        if (msg.source_type == AUDIO_ELEMENT_TYPE_ELEMENT && msg.source == (void *) bt_stream_reader
            && msg.cmd == AEL_MSG_CMD_REPORT_MUSIC_INFO) {
            audio_element_info_t music_info = {0};
            audio_element_getinfo(bt_stream_reader, &music_info);

            ESP_LOGI(TAG, "[ * ] Receive music info from Bluetooth, sample_rates=%d, bits=%d, ch=%d",
                     music_info.sample_rates, music_info.bits, music_info.channels);

            s_bt_music_sr = music_info.sample_rates;
            s_bt_music_bits = music_info.bits;
            s_bt_music_ch = music_info.channels;
            audio_element_set_music_info(i2s_stream_writer, music_info.sample_rates, music_info.channels, music_info.bits);
#if (CONFIG_ESP_LYRATD_MSC_V2_1_BOARD || CONFIG_ESP_LYRATD_MSC_V2_2_BOARD)
#else
            i2s_stream_set_clk(i2s_stream_writer, music_info.sample_rates, music_info.bits, music_info.channels);
#endif
            continue;
        }

        if (msg.source_type == AUDIO_ELEMENT_TYPE_ELEMENT && msg.source == (void *)bt_stream_reader
            && msg.cmd == AEL_MSG_CMD_REPORT_STATUS && (int)msg.data == AEL_STATUS_INPUT_DONE) {
            a1s_sink_recover_pipeline_after_bt_drop(pipeline, bt_stream_reader, i2s_stream_writer, filter);
            continue;
        }

        if (msg.source_type == AUDIO_ELEMENT_TYPE_ELEMENT && msg.source == (void *) i2s_stream_writer
            && msg.cmd == AEL_MSG_CMD_REPORT_STATUS
            && (((int)msg.data == AEL_STATUS_STATE_STOPPED) || ((int)msg.data == AEL_STATUS_STATE_FINISHED))) {
            ESP_LOGW(TAG, "I2S stopped (often after BT disconnect); restarting pipeline, not exiting");
            a1s_sink_recover_pipeline_after_bt_drop(pipeline, bt_stream_reader, i2s_stream_writer, filter);
            continue;
        }
    }
}
