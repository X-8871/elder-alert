/**
 * @file main.c
 * @brief 系统入口 —— app_main() 负责初始化与实时核心调度，并通过 FreeRTOS 多任务解耦网络与音频阻塞操作。
 *
 * 架构分层："main → Middlewares → BSP"
 *   1. 实时控制任务（app_main）：2s 周期传感器采样/风险评估/状态机/显示刷新 + 100ms 周期按键与声光服务，永不被网络或音频阻塞。
 *   2. 后台网络上报任务（net_report_task）：通过队列异步消费状态快照并执行 HTTP 与 RainMaker 云端上报。
 *   3. 后台音频交互任务（audio_service_task）：独占半双工 I2S 总线，串行处理 3s 录音上传与 TTS/本地语音播报。
 */

#include <inttypes.h>
#include <stdbool.h>
#include <string.h>

#include "freertos/FreeRTOS.h"   /* FreeRTOS 内核（任务调度、tick、延时） */
#include "freertos/queue.h"      /* FreeRTOS 消息队列 */
#include "freertos/task.h"       /* vTaskDelay / xTaskCreate / xTaskGetTickCount */
#include "esp_err.h"             /* ESP-IDF 统一错误码 */
#include "esp_event.h"           /* 事件驱动框架 */
#include "esp_log.h"             /* 日志宏 ESP_LOGI/ESP_LOGW/ESP_LOGE */
#include "esp_netif.h"           /* 网络接口框架（Wi-Fi 联网需要） */
#include "driver/gpio.h"         /* GPIO 驱动 */
#include "sdkconfig.h"           /* menuconfig 配置宏 */

/* ---- 本项目 BSP 层（硬件驱动）---- */
#include "BSP_INMP441.h"         /* I2S 麦克风 */
#include "BSP_LD2410B.h"         /* 毫米波人体存在雷达 */
#include "BSP_MAX98357A.h"       /* I2S 功放+喇叭 */

/* ---- 本项目中间件层（业务编排）---- */
#include "AppController.h"       /* 应用状态机 NORMAL/REMIND/ALARM/SOS */
#include "AlertController.h"     /* 声光提醒控制 */
#include "DisplayController.h"   /* LVGL TFT 显示 */
#include "EventLog.h"            /* 异常事件日志 */
#include "HttpAlertReporter.h"   /* HTTP 云端上报 */
#include "InputController.h"     /* 按键事件封装 */
#include "RainMakerReporter.h"   /* RainMaker 备选上报 */
#include "RiskEngine.h"          /* 风险评估引擎 */
#include "SensorHub.h"           /* 传感器统一采集中枢 */
#include "SpeechReplyPlayer.h"   /* 云端 TTS 音频下载播放 */
#include "SpeechUploader.h"      /* 语音录制+上传 ASR */
#include "VoicePrompt.h"         /* 本地固定人声提示 */
#include "WiFiManager.h"         /* Wi-Fi STA + BLE 配网 + SNTP */

#define TAG "SENSOR_DEMO"  /* 串口日志标签 */

/* ================================================================
 * 测试开关：由 main/Kconfig.projbuild（idf.py menuconfig）统一管理
 * ================================================================ */

#ifdef CONFIG_ELDER_ALERT_LD2410B_UART_TEST
#define ENABLE_LD2410B_UART_TEST 1
#else
#define ENABLE_LD2410B_UART_TEST 0
#endif

#define LD2410B_TEST_UART_NUM    UART_NUM_1
#define LD2410B_TEST_TX_GPIO     GPIO_NUM_18
#define LD2410B_TEST_RX_GPIO     GPIO_NUM_16
#define LD2410B_TEST_BAUD_RATE   BSP_LD2410B_DEFAULT_BAUD_RATE

#ifdef CONFIG_ELDER_ALERT_INMP441_LEVEL_TEST
#define ENABLE_INMP441_LEVEL_TEST 1
#else
#define ENABLE_INMP441_LEVEL_TEST 0
#endif

#ifdef CONFIG_ELDER_ALERT_INMP441_UPLOAD_TEST
#define ENABLE_INMP441_UPLOAD_TEST 1
#else
#define ENABLE_INMP441_UPLOAD_TEST 0
#endif

#define INMP441_TEST_BCLK_GPIO     GPIO_NUM_12
#define INMP441_TEST_WS_GPIO       GPIO_NUM_13
#define INMP441_TEST_DIN_GPIO      GPIO_NUM_14
#ifdef CONFIG_ELDER_ALERT_INMP441_UPLOAD_RECORD_MS
#define INMP441_UPLOAD_RECORD_MS   ((uint32_t)CONFIG_ELDER_ALERT_INMP441_UPLOAD_RECORD_MS)
#else
#define INMP441_UPLOAD_RECORD_MS   3000U
#endif

#ifdef CONFIG_ELDER_ALERT_MAX98357A_OUTPUT_TEST
#define ENABLE_MAX98357A_OUTPUT_TEST 1
#else
#define ENABLE_MAX98357A_OUTPUT_TEST 0
#endif

#ifdef CONFIG_ELDER_ALERT_MAX98357A_UPLOAD_OK_PROMPT
#define ENABLE_MAX98357A_UPLOAD_OK_PROMPT 1
#else
#define ENABLE_MAX98357A_UPLOAD_OK_PROMPT 0
#endif

/* MAX98357A 功放引脚 */
#define MAX98357A_TEST_BCLK_GPIO     GPIO_NUM_12
#define MAX98357A_TEST_WS_GPIO       GPIO_NUM_13
#define MAX98357A_TEST_DOUT_GPIO     GPIO_NUM_15
#define MAX98357A_TEST_SD_GPIO       GPIO_NUM_21  /* SD=Shutdown 关断引脚，注意不能和 I2C_SDA(GPIO4) 共用 */

/* 后台任务队列与资源配置 */
#define NET_REPORT_QUEUE_LEN         8U
#define NET_REPORT_TASK_STACK_BYTES  6144U
#define NET_REPORT_TASK_PRIO         (tskIDLE_PRIORITY + 2)

#define AUDIO_CMD_QUEUE_LEN          8U
#define AUDIO_TASK_STACK_BYTES       8192U
#define AUDIO_TASK_PRIO              (tskIDLE_PRIORITY + 3)
#define AUDIO_EVENT_KEY_MAX_LEN      48U

typedef struct {
    app_state_t state;
    sensor_hub_data_t sensor_data;
    risk_result_t risk_result;
} net_report_msg_t;

typedef enum {
    AUDIO_CMD_STATE_PROMPT = 0,
    AUDIO_CMD_RECORD_AND_UPLOAD,
} audio_cmd_type_t;

typedef struct {
    audio_cmd_type_t type;
    char event_key[AUDIO_EVENT_KEY_MAX_LEN];
} audio_cmd_msg_t;

static QueueHandle_t s_net_report_queue = NULL;
static QueueHandle_t s_audio_cmd_queue = NULL;

/* ================================================================
 * 独立测试模式函数（仅当对应 Kconfig 选项开启时编译）
 * ================================================================ */

#if ENABLE_LD2410B_UART_TEST
/* LD2410B 雷达 UART 独立测试：直接读取模块原始数据并打印到串口 */
static const char *ld2410b_target_state_name(bsp_ld2410b_target_state_t state)
{
    switch (state) {
    case BSP_LD2410B_TARGET_NONE:                    return "none";
    case BSP_LD2410B_TARGET_MOVING:                  return "moving";
    case BSP_LD2410B_TARGET_STATIONARY:              return "stationary";
    case BSP_LD2410B_TARGET_MOVING_AND_STATIONARY:   return "moving+stationary";
    default:                                          return "unknown";
    }
}

static void run_ld2410b_uart_test(void)
{
    esp_log_level_set("*", ESP_LOG_NONE);           /* 关闭所有日志 */
    esp_log_level_set(TAG, ESP_LOG_INFO);            /* 只开本文件的日志 */
    esp_log_level_set("BSP_LD2410B", ESP_LOG_INFO);  /* 只开 LD2410B 驱动的日志 */

    const bsp_ld2410b_config_t config = {
        .uart_num = LD2410B_TEST_UART_NUM,
        .tx_gpio = LD2410B_TEST_TX_GPIO,
        .rx_gpio = LD2410B_TEST_RX_GPIO,
        .baud_rate = LD2410B_TEST_BAUD_RATE,
    };

    esp_err_t ret = BSP_LD2410B_Init(&config);
    if (ret != ESP_OK) { ESP_LOGE(TAG, "LD2410B init failed: %s", esp_err_to_name(ret)); return; }

    ESP_LOGI(TAG, "LD2410B UART test only: module TX->GPIO16, module RX->GPIO18");
    ESP_LOGI(TAG, "Move, sit still, then leave the detection area and compare with the phone app");

    TickType_t last_print_tick = 0;
    bsp_ld2410b_status_t latest = {0};
    bool has_status = false;

    while (1) {
        bsp_ld2410b_status_t status = {0};
        ret = BSP_LD2410B_ReadStatus(&status, 250);
        if (ret == ESP_OK)       { latest = status; has_status = true; }
        else if (ret != ESP_ERR_TIMEOUT) { ESP_LOGW(TAG, "LD2410B frame parse failed: %s", esp_err_to_name(ret)); }

        TickType_t now = xTaskGetTickCount();
        if (has_status && now - last_print_tick >= pdMS_TO_TICKS(500)) {
            ESP_LOGI(TAG, "LD2410B presence=%d state=%s moving=%d moving_cm=%u moving_energy=%u"
                     " stationary=%d stationary_cm=%u stationary_energy=%u detect_cm=%u",
                     latest.presence, ld2410b_target_state_name(latest.target_state),
                     latest.moving_target, (unsigned)latest.moving_distance_cm, (unsigned)latest.moving_energy,
                     latest.stationary_target, (unsigned)latest.stationary_distance_cm, (unsigned)latest.stationary_energy,
                     (unsigned)latest.detection_distance_cm);
            last_print_tick = now;
        }
    }
}
#endif

#if ENABLE_INMP441_LEVEL_TEST
/* INMP441 麦克风音量串口测试：不断读取音量并打印 */
static void run_inmp441_level_test(void)
{
    const bsp_inmp441_config_t mic_config = {
        .bclk_gpio = INMP441_TEST_BCLK_GPIO, .ws_gpio = INMP441_TEST_WS_GPIO,
        .data_in_gpio = INMP441_TEST_DIN_GPIO, .sample_rate_hz = BSP_INMP441_DEFAULT_SAMPLE_RATE_HZ,
    };
    esp_err_t ret = BSP_INMP441_Init(&mic_config);
    if (ret != ESP_OK) { ESP_LOGE(TAG, "INMP441 init failed: %s", esp_err_to_name(ret)); return; }

    ESP_LOGI(TAG, "INMP441 level test started, speak or clap near the microphone");
    while (1) {
        bsp_inmp441_level_t level = {0};
        ret = BSP_INMP441_ReadLevel(&level, 1000);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "INMP441 level: mean_abs=%" PRId32 " peak_abs=%" PRId32 " samples=%u",
                     level.mean_abs, level.peak_abs, (unsigned)level.sample_count);
        } else {
            ESP_LOGW(TAG, "INMP441 read failed: %s", esp_err_to_name(ret));
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}
#endif

/* ---- 功放静音 ---- */

/** 在系统启动早期拉低 MAX98357A 的 SD 引脚，防止上电瞬间喇叭发出 POP 声或嗡嗡声 */
static void mute_max98357a_early(void)
{
    gpio_reset_pin(MAX98357A_TEST_SD_GPIO);
    gpio_set_direction(MAX98357A_TEST_SD_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(MAX98357A_TEST_SD_GPIO, 0);  /* SD=低电平=关断功放 */
    ESP_LOGI(TAG, "MAX98357A SD muted on GPIO%d", MAX98357A_TEST_SD_GPIO);
}

#if ENABLE_MAX98357A_OUTPUT_TEST
/* MAX98357A 功放开机测试音：播放 3 声短滴滴（1kHz 方波） */
static void run_max98357a_output_test(void)
{
    const bsp_max98357a_config_t amp_config = {
        .bclk_gpio = MAX98357A_TEST_BCLK_GPIO, .ws_gpio = MAX98357A_TEST_WS_GPIO,
        .data_out_gpio = MAX98357A_TEST_DOUT_GPIO, .sd_gpio = MAX98357A_TEST_SD_GPIO,
        .sample_rate_hz = BSP_MAX98357A_DEFAULT_SAMPLE_RATE_HZ,
    };

    esp_err_t ret = BSP_MAX98357A_Init(&amp_config);
    if (ret != ESP_OK) { ESP_LOGE(TAG, "MAX98357A init failed: %s", esp_err_to_name(ret)); return; }

    ESP_LOGI(TAG, "MAX98357A output test started: GPIO12=BCLK GPIO13=WS GPIO15=DIN");
    for (int i = 0; i < 3; ++i) {
        ret = BSP_MAX98357A_PlayTone(1000U, 250U, BSP_MAX98357A_DEFAULT_VOLUME);
        if (ret != ESP_OK) { ESP_LOGE(TAG, "MAX98357A tone failed: %s", esp_err_to_name(ret)); break; }
        ret = BSP_MAX98357A_PlaySilence(150U);
        if (ret != ESP_OK) { ESP_LOGE(TAG, "MAX98357A silence failed: %s", esp_err_to_name(ret)); break; }
    }
    if (ret == ESP_OK) { ESP_LOGI(TAG, "MAX98357A output test finished"); }

    ret = BSP_MAX98357A_Deinit();
    if (ret != ESP_OK) { ESP_LOGW(TAG, "MAX98357A deinit failed: %s", esp_err_to_name(ret)); }
}
#endif

/* ================================================================
 * 后台任务 1：云端上报任务（HTTP + RainMaker）
 * 通过队列接收快照，防止网络超时阻塞核心 SOS/声光/显示循环
 * ================================================================ */

static void net_report_task(void *arg)
{
    (void)arg;
    net_report_msg_t msg = {0};

    while (1) {
        if (xQueueReceive(s_net_report_queue, &msg, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        esp_err_t ret = HttpAlertReporter_Process(msg.state, &msg.sensor_data, &msg.risk_result);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "HttpAlertReporter process failed: %s", esp_err_to_name(ret));
        }

        ret = RainMakerReporter_Process(msg.state, &msg.sensor_data, &msg.risk_result);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "RainMakerReporter process failed: %s", esp_err_to_name(ret));
        }
    }
}

static void enqueue_net_report(app_state_t state,
                               const sensor_hub_data_t *sensor_data,
                               const risk_result_t *risk_result)
{
    if (s_net_report_queue == NULL || sensor_data == NULL || risk_result == NULL) {
        return;
    }

    net_report_msg_t msg = {
        .state = state,
        .sensor_data = *sensor_data,
        .risk_result = *risk_result,
    };

    /* 非阻塞入队，保证实时核心循环永不卡顿 */
    if (xQueueSend(s_net_report_queue, &msg, 0) != pdTRUE) {
        ESP_LOGW(TAG, "net report queue full, drop stale snapshot");
    }
}

/* ================================================================
 * 后台任务 2：音频交互任务（独占半双工 I2S 总线）
 * 统一串行管理 INMP441 录音上传与 MAX98357A 播报，避免 I2S 资源竞争
 * ================================================================ */

static bool s_speech_upload_ready = false;

static const bsp_max98357a_config_t s_amp_config = {
    .bclk_gpio = MAX98357A_TEST_BCLK_GPIO,
    .ws_gpio = MAX98357A_TEST_WS_GPIO,
    .data_out_gpio = MAX98357A_TEST_DOUT_GPIO,
    .sd_gpio = MAX98357A_TEST_SD_GPIO,
    .sample_rate_hz = BSP_MAX98357A_DEFAULT_SAMPLE_RATE_HZ,
};

#if ENABLE_INMP441_UPLOAD_TEST
static const speech_uploader_config_t s_speech_config = {
    .bclk_gpio = INMP441_TEST_BCLK_GPIO,
    .ws_gpio = INMP441_TEST_WS_GPIO,
    .data_in_gpio = INMP441_TEST_DIN_GPIO,
    .sample_rate_hz = BSP_INMP441_DEFAULT_SAMPLE_RATE_HZ,
};

static void init_inmp441_upload_channel(void)
{
    esp_err_t ret = SpeechUploader_Init(&s_speech_config);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "SpeechUploader init failed: %s", esp_err_to_name(ret));
        s_speech_upload_ready = false;
        return;
    }
    s_speech_upload_ready = true;
}

static void release_inmp441_if_active(void)
{
    if (!s_speech_upload_ready) {
        return;
    }
    s_speech_upload_ready = false;
    esp_err_t ret = SpeechUploader_Deinit();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "SpeechUploader deinit failed: %s", esp_err_to_name(ret));
    }
}

#if ENABLE_MAX98357A_UPLOAD_OK_PROMPT
static esp_err_t play_upload_ok_prompt(void)
{
    esp_err_t ret = SpeechReplyPlayer_PlayLatest(&s_amp_config);
    if (ret == ESP_OK) {
        return ESP_OK;  /* 云端 TTS 播放成功 */
    }

    ESP_LOGW(TAG, "dynamic reply playback failed, fallback to local prompt: %s", esp_err_to_name(ret));
    return VoicePrompt_PlayUploadOk(&s_amp_config);  /* 回退到本地"我听到了" */
}
#endif
#endif

static void audio_service_task(void *arg)
{
    (void)arg;
    audio_cmd_msg_t cmd = {0};

#if ENABLE_INMP441_UPLOAD_TEST
    init_inmp441_upload_channel();
    if (s_speech_upload_ready) {
        ESP_LOGI(TAG, "speech upload task ready, press GPIO17 record key to upload a short WAV");
    }
#endif

    while (1) {
        if (xQueueReceive(s_audio_cmd_queue, &cmd, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        if (cmd.type == AUDIO_CMD_STATE_PROMPT) {
            if (cmd.event_key[0] == '\0') {
                continue;
            }
#if ENABLE_INMP441_UPLOAD_TEST
            release_inmp441_if_active();  /* 释放 I2S RX 后再切换为 I2S TX 播报 */
#endif
            ESP_LOGI(TAG, "play state voice prompt event_key=%s", cmd.event_key);
            esp_err_t ret = SpeechReplyPlayer_PlayEventKey(&s_amp_config, cmd.event_key);
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "state voice prompt failed event_key=%s err=%s",
                         cmd.event_key, esp_err_to_name(ret));
            }
#if ENABLE_INMP441_UPLOAD_TEST
            init_inmp441_upload_channel();
#endif
        } else if (cmd.type == AUDIO_CMD_RECORD_AND_UPLOAD) {
#if ENABLE_INMP441_UPLOAD_TEST
            if (!s_speech_upload_ready) {
                init_inmp441_upload_channel();
            }
            if (!s_speech_upload_ready) {
                continue;
            }

            ESP_LOGI(TAG, "record key pressed, record and upload speech");
            esp_err_t ret = SpeechUploader_RecordWavAndUpload(INMP441_UPLOAD_RECORD_MS);
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "speech upload failed: %s", esp_err_to_name(ret));
                continue;
            }

#if ENABLE_MAX98357A_UPLOAD_OK_PROMPT
            ESP_LOGI(TAG, "speech upload success, switch I2S to speaker prompt");
            release_inmp441_if_active();
            ret = play_upload_ok_prompt();
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "upload ok prompt failed: %s", esp_err_to_name(ret));
            }
            init_inmp441_upload_channel();
#endif
#endif
        }
    }
}

static void enqueue_pending_state_voice_prompt(void)
{
    if (s_audio_cmd_queue == NULL) {
        return;
    }

    const char *event_key = AppController_TakePendingVoicePromptKey();
    if (event_key == NULL || event_key[0] == '\0') {
        return;
    }

    audio_cmd_msg_t cmd = {
        .type = AUDIO_CMD_STATE_PROMPT,
    };
    strncpy(cmd.event_key, event_key, sizeof(cmd.event_key) - 1U);
    cmd.event_key[sizeof(cmd.event_key) - 1U] = '\0';

    if (xQueueSend(s_audio_cmd_queue, &cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "audio cmd queue full, drop state prompt=%s", cmd.event_key);
    }
}

static void poll_and_enqueue_record_event(void)
{
#if ENABLE_INMP441_UPLOAD_TEST
    if (s_audio_cmd_queue == NULL) {
        return;
    }

    bool record_requested = false;
    esp_err_t ret = InputController_GetRecordEvent(&record_requested);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "record key check failed: %s", esp_err_to_name(ret));
        return;
    }
    if (!record_requested) {
        return;
    }

    audio_cmd_msg_t cmd = {
        .type = AUDIO_CMD_RECORD_AND_UPLOAD,
    };
    if (xQueueSend(s_audio_cmd_queue, &cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "audio cmd queue busy, ignore duplicate record press");
    }
#endif
}

/* ---- 联网基础环境准备 ---- */
static esp_err_t prepare_connectivity_primitives(void)
{
    esp_err_t ret = esp_netif_init();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) { return ret; }

    ret = esp_event_loop_create_default();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) { return ret; }

    return ESP_OK;
}

void app_main(void)
{
    /* 独立测试模式：如果编译时打开了测试宏，直接进入测试入口不跑主业务 */
#if ENABLE_LD2410B_UART_TEST
    run_ld2410b_uart_test();
    return;
#endif
#if ENABLE_INMP441_LEVEL_TEST
    run_inmp441_level_test();
    return;
#endif

    /* 最早做的事：拉低功放 SD 引脚，防止上电瞬间杂音 */
    mute_max98357a_early();

#if ENABLE_MAX98357A_OUTPUT_TEST
    run_max98357a_output_test();
#endif

    /* ====== 初始化阶段（按依赖顺序）====== */

    /* 第 1 步：传感器中枢——初始化所有数据采集链路（I2C/AHT20/BH1750/MQ2/LD2410B） */
    esp_err_t ret = SensorHub_Init();
    if (ret != ESP_OK) { ESP_LOGE(TAG, "SensorHub init failed: %s", esp_err_to_name(ret)); return; }

    /* 第 2 步：声光提醒——初始化 LED + 蜂鸣器 */
    ret = AlertController_Init();
    if (ret != ESP_OK) { ESP_LOGE(TAG, "AlertController init failed: %s", esp_err_to_name(ret)); return; }

    /* 第 3 步：用户输入——初始化确认键/SOS键/录音键 */
    ret = InputController_Init();
    if (ret != ESP_OK) { ESP_LOGE(TAG, "InputController init failed: %s", esp_err_to_name(ret)); return; }

    /* 第 4 步：TFT 显示（失败不阻塞主流程，只是没有屏幕输出） */
    ret = DisplayController_Init();
    if (ret != ESP_OK) { ESP_LOGW(TAG, "DisplayController init skipped: %s", esp_err_to_name(ret)); }

    /* 第 5 步：联网基础 + Wi-Fi + RainMaker（失败不阻塞本地闭环） */
    ret = prepare_connectivity_primitives();
    if (ret != ESP_OK) { ESP_LOGE(TAG, "Connectivity primitives init failed: %s", esp_err_to_name(ret)); return; }

    ret = RainMakerReporter_Init();
    if (ret != ESP_OK) { ESP_LOGW(TAG, "RainMakerReporter init failed: %s", esp_err_to_name(ret)); }

    ret = WiFiManager_Init();
    if (ret != ESP_OK) { ESP_LOGW(TAG, "WiFiManager init failed: %s", esp_err_to_name(ret)); }

    /* 第 6 步：应用状态机——系统从 NORMAL 状态起步 */
    ret = AppController_Init();
    if (ret != ESP_OK) { ESP_LOGE(TAG, "AppController init failed: %s", esp_err_to_name(ret)); return; }

    /* 第 7 步：事件日志——准备记录异常事件 */
    ret = EventLog_Init();
    if (ret != ESP_OK) { ESP_LOGE(TAG, "EventLog init failed: %s", esp_err_to_name(ret)); return; }

    /* 第 8 步：HTTP 上报——初始化设备 ID 和上报状态 */
    ret = HttpAlertReporter_Init();
    if (ret != ESP_OK) { ESP_LOGW(TAG, "HttpAlertReporter init failed: %s", esp_err_to_name(ret)); }

    /* 第 9 步：创建后台云端上报任务与音频交互任务，解除主循环网络/音频阻塞 */
    s_net_report_queue = xQueueCreate(NET_REPORT_QUEUE_LEN, sizeof(net_report_msg_t));
    if (s_net_report_queue == NULL ||
        xTaskCreate(net_report_task, "net_report_task", NET_REPORT_TASK_STACK_BYTES,
                    NULL, NET_REPORT_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGW(TAG, "net_report_task create failed, cloud reporting disabled");
    }

    s_audio_cmd_queue = xQueueCreate(AUDIO_CMD_QUEUE_LEN, sizeof(audio_cmd_msg_t));
    if (s_audio_cmd_queue == NULL ||
        xTaskCreate(audio_service_task, "audio_svc_task", AUDIO_TASK_STACK_BYTES,
                    NULL, AUDIO_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGW(TAG, "audio_service_task create failed, voice interaction disabled");
    }

    /* ====== 实时核心调度主循环（永不被网络/音频阻塞） ====== */
    while (1) {
        sensor_hub_data_t sensor_data = {0};
        risk_result_t risk_result = {0};
        risk_context_t risk_context = {0};

        /* ---- 外层：2 秒一个完整采样周期 ---- */
        ret = SensorHub_Read(&sensor_data);
        if (ret == ESP_OK) {
            ret = AppController_UpdateContext(&sensor_data);
            if (ret != ESP_OK) { ESP_LOGE(TAG, "AppController context update failed: %s", esp_err_to_name(ret)); }

            risk_context.now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
            risk_context.inactive_ms = AppController_GetInactiveTimeMs();
            risk_context.manual_sos_active = AppController_IsSosLatched();
            risk_context.remind_timeout_active = AppController_IsRemindTimeoutLatched();
            risk_context.rest_context_active = AppController_IsRestContextActive();

            RiskEngine_Evaluate(&sensor_data, &risk_context, &risk_result);

            ret = AppController_Process(&sensor_data, &risk_result);
            if (ret != ESP_OK) { ESP_LOGE(TAG, "AppController process failed: %s", esp_err_to_name(ret)); }

            ret = EventLog_Update(AppController_GetState(), &sensor_data, &risk_result);
            if (ret != ESP_OK) { ESP_LOGE(TAG, "EventLog update failed: %s", esp_err_to_name(ret)); }

            /* 通过队列投递至后台网络任务，不阻塞本地安全闭环 */
            enqueue_net_report(AppController_GetState(), &sensor_data, &risk_result);

            ret = DisplayController_Update(AppController_GetState(), &sensor_data, &risk_result);
            if (ret != ESP_OK) { ESP_LOGW(TAG, "DisplayController update failed: %s", esp_err_to_name(ret)); }

            enqueue_pending_state_voice_prompt();
        } else {
            ESP_LOGE(TAG, "SensorHub read failed: %s", esp_err_to_name(ret));
        }

        /* ---- 内层：20 × 100ms ≈ 2s 高频服务循环 ---- */
        for (int i = 0; i < 20; ++i) {
            bool reset_wifi_requested = false;
            ret = InputController_GetConfirmLongPressEvent(&reset_wifi_requested);
            if (ret == ESP_OK && reset_wifi_requested) {
                ESP_LOGW(TAG, "confirm key held for 8s, reset Wi-Fi provisioning");
                ret = WiFiManager_ResetProvisioningAndRestart();
                if (ret != ESP_OK) { ESP_LOGE(TAG, "Wi-Fi provisioning reset failed: %s", esp_err_to_name(ret)); }
            } else if (ret != ESP_OK) {
                ESP_LOGE(TAG, "Confirm long press check failed: %s", esp_err_to_name(ret));
            }

            ret = AppController_Service();
            if (ret != ESP_OK) { ESP_LOGE(TAG, "AppController service failed: %s", esp_err_to_name(ret)); }

            enqueue_pending_state_voice_prompt();

            ret = DisplayController_Service(100);
            if (ret != ESP_OK) { ESP_LOGW(TAG, "DisplayController service failed: %s", esp_err_to_name(ret)); }

            poll_and_enqueue_record_event();

            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
}
