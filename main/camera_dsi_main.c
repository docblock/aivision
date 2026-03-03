/*
 * SPDX-FileCopyrightText: 2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sdkconfig.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_cache.h"  // Falls noch nicht vorhanden
#include "driver/i2c_master.h"
#include "driver/isp.h"
#include "driver/jpeg_encode.h"
#include "driver/ppa.h"
#include "esp_cam_ctlr_csi.h"
#include "esp_cam_ctlr.h"
#include "example_sensor_init.h"
#include "example_config.h"
#include "esp_ldo_regulator.h"

#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "esp_task_wdt.h"  // <-- NEU HINZUFÜGEN

#include "lwip/err.h"
#include "lwip/sys.h"
#include "webserver.h" 

// TFLite Stuff
#include "image_classifier.h"
#include "image_preprocessing.h"
#include "image_scaler.h"  // NEU: Header einbinden

//MQTT
#include "mqtt_client.h"
esp_mqtt_client_handle_t mqtt_client = NULL;

#define MQTT_BROKER_URI "mqtt://192.168.178.49:1883" // <-- IP Ihres MQTT Brokers (Mosquitto etc.)
#define MQTT_TOPIC      "camvx/classification"
#define MQTT_TOPIC_SUB  "camvx/command"  // Befehle empfangen


static const char *TAG = "cam_csi";

#define EXAMPLE_MIPI_CSI_VRES      CONFIG_EXAMPLE_MIPI_CSI_VRES
#define EXAMPLE_MIPI_CSI_HRES      CONFIG_EXAMPLE_MIPI_CSI_HRES

#define EXAMPLE_ESP_WIFI_SSID      CONFIG_ESP_WIFI_SSID
#define EXAMPLE_ESP_WIFI_PASS      CONFIG_ESP_WIFI_PASSWORD
#define EXAMPLE_ESP_MAXIMUM_RETRY  CONFIG_ESP_MAXIMUM_RETRY

#if CONFIG_ESP_STATION_EXAMPLE_WPA3_SAE_PWE_HUNT_AND_PECK
#define ESP_WIFI_SAE_MODE WPA3_SAE_PWE_HUNT_AND_PECK
#define EXAMPLE_H2E_IDENTIFIER ""
#elif CONFIG_ESP_STATION_EXAMPLE_WPA3_SAE_PWE_HASH_TO_ELEMENT
#define ESP_WIFI_SAE_MODE WPA3_SAE_PWE_HASH_TO_ELEMENT
#define EXAMPLE_H2E_IDENTIFIER CONFIG_ESP_WIFI_PW_ID
#elif CONFIG_ESP_STATION_EXAMPLE_WPA3_SAE_PWE_BOTH
#define ESP_WIFI_SAE_MODE WPA3_SAE_PWE_BOTH
#define EXAMPLE_H2E_IDENTIFIER CONFIG_ESP_WIFI_PW_ID
#endif

#if CONFIG_ESP_WIFI_AUTH_OPEN
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_OPEN
#elif CONFIG_ESP_WIFI_AUTH_WEP
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WEP
#elif CONFIG_ESP_WIFI_AUTH_WPA_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA2_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA2_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA_WPA2_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA_WPA2_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA3_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA3_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA2_WPA3_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA2_WPA3_PSK
#elif CONFIG_ESP_WIFI_AUTH_WAPI_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WAPI_PSK
#endif

static EventGroupHandle_t s_wifi_event_group;

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

static int s_retry_num = 0;

static void event_handler(void* arg, esp_event_base_t event_base,
                                int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_retry_num < EXAMPLE_ESP_MAXIMUM_RETRY) {
            esp_wifi_connect();
            s_retry_num++;
            ESP_LOGI(TAG, "retry to connect to the AP");
        } else {
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        }
        ESP_LOGI(TAG,"connect to the AP fail");
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(TAG, "got ip:" IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_num = 0;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

void wifi_init_sta(void)
{
    s_wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());

    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &event_handler,
                                                        NULL,
                                                        &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &event_handler,
                                                        NULL,
                                                        &instance_got_ip));

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = EXAMPLE_ESP_WIFI_SSID,
            .password = EXAMPLE_ESP_WIFI_PASS,
            .threshold.authmode = ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD,
            .sae_pwe_h2e = ESP_WIFI_SAE_MODE,
            .sae_h2e_identifier = EXAMPLE_H2E_IDENTIFIER,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA) );
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config) );
    ESP_ERROR_CHECK(esp_wifi_start() );

    ESP_LOGI(TAG, "wifi_init_sta finished.");

    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
            WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
            pdFALSE,
            pdFALSE,
            portMAX_DELAY);

    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "connected to ap SSID:%s password:%s",
                 EXAMPLE_ESP_WIFI_SSID, EXAMPLE_ESP_WIFI_PASS);
    } else if (bits & WIFI_FAIL_BIT) {
        ESP_LOGI(TAG, "Failed to connect to SSID:%s, password:%s",
                 EXAMPLE_ESP_WIFI_SSID, EXAMPLE_ESP_WIFI_PASS);
    } else {
        ESP_LOGE(TAG, "UNEXPECTED EVENT");
    }
}

#define NUM_FRAME_BUFFERS 2

#include "soc/soc_caps.h"

// ESP32-P4 Cache Line Size: Fest auf 128 Byte setzen (entspricht 0x80 aus Fehlermeldung)
#define CACHE_ALIGNMENT 128

#define ALIGN_UP(size, align) (((size) + (align) - 1) & ~((align) - 1))

// GEÄNDERT: Buffer größer machen für 160x160
#define JPEG_BUFFER_SIZE (FINAL_WIDTH * FINAL_HEIGHT * 3 * 2)

typedef struct {
    void *frame_buffers[NUM_FRAME_BUFFERS];
    size_t buffer_size;
    int current_buffer_idx;
} camera_context_t;

static camera_context_t cam_ctx = {0};
static QueueHandle_t xFrameQueue = NULL;
// LÖSCHEN: static QueueHandle_t xClassifierQueue = NULL; 

// NEU: Synchronisationsobjekte
static SemaphoreHandle_t xMutexLatestImage = NULL;      // Schützt den Zugriff auf den Shared Buffer
static SemaphoreHandle_t xSemNewImageAvailable = NULL;  // Signalisiert dem Classifier: "Es gibt was Neues"

// NEU: Globaler Puffer für das aktuellste Bild
static uint8_t *shared_latest_image_buffer = NULL;

static jpeg_encoder_handle_t jpeg_handle = NULL;
static ppa_client_handle_t ppa_srm_handle = NULL;
static volatile bool ready_to_process = true;
static volatile bool need_new_buffer = false;

typedef struct {
    void *buffer;
    size_t len;
    int buffer_idx;
} frame_event_t;

// NEU: Struktur für Classifier-Daten
typedef struct {
    uint8_t *image_data;
    size_t image_size;
} classifier_event_t;

/*  Ablauf der Frame Verarbeitung:
Hardware: Bild fertig!
    ↓
[ISR auf Core X] ← Nur 1 Core führt den Interrupt aus
    ├─ 1. s_camera_get_finished_trans()  (Frame verarbeiten)
    └─ 2. s_camera_get_new_vb()          (Nächster Buffer)
    ↓
ISR Ende
*/

// Callback-Funktion, die aufgerufen wird, wenn ein Frame fertig aufgenommen wurde
// frame_processing_task wartet auf neue Frames in der Queue
static bool s_camera_get_finished_trans(esp_cam_ctlr_handle_t handle, esp_cam_ctlr_trans_t *trans, void *user_data)
{
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    frame_event_t evt;
    evt.buffer = trans->buffer;
    evt.len = trans->buflen;
    
    //ready_to_process wird am Ende von frame_processing_task auf true gesetzt
    //Wenn wir einen neuen Frame verarbeiten können, dann wird der Framebuffer gewechselt
    if (ready_to_process){
        need_new_buffer = true;
        ready_to_process = false;
        xQueueSendFromISR(xFrameQueue, &evt, &xHigherPriorityTaskWoken);
        return xHigherPriorityTaskWoken == pdTRUE;
    }
    // Wenn der Frame noch in Bearbeitung ist, behalten wir denselben Buffer
    need_new_buffer = false;
    return false;
}

static bool s_camera_get_new_vb(esp_cam_ctlr_handle_t handle, esp_cam_ctlr_trans_t *trans, void *user_data)
{
    camera_context_t *ctx = (camera_context_t *)user_data;
    if(need_new_buffer)
        ctx->current_buffer_idx = (ctx->current_buffer_idx + 1) % NUM_FRAME_BUFFERS;
    trans->buffer = ctx->frame_buffers[ctx->current_buffer_idx];
    trans->buflen = ctx->buffer_size;
    return false;
}

// GEÄNDERT: PPA macht nun Spiegelung, RGB Konvertierung UND Skalierung (mit Crop)
#define PPA_OUTPUT_WIDTH   FINAL_WIDTH
#define PPA_OUTPUT_HEIGHT  FINAL_HEIGHT

// Finale Zielauflösung für TFLite
#define FINAL_WIDTH   224
#define FINAL_HEIGHT  224

#define PPA_OUTPUT_SIZE        (PPA_OUTPUT_WIDTH * PPA_OUTPUT_HEIGHT * 3)
#define PPA_OUTPUT_SIZE_ALIGNED ALIGN_UP(PPA_OUTPUT_SIZE, CACHE_ALIGNMENT)

#define FINAL_BUFFER_SIZE         (FINAL_WIDTH * FINAL_HEIGHT * 3)
#define FINAL_BUFFER_SIZE_ALIGNED ALIGN_UP(FINAL_BUFFER_SIZE, CACHE_ALIGNMENT)

// GEÄNDERT: PPA macht Spiegelung, RGB565->RGB888 Konvertierung UND Skalierung mit Crop
static esp_err_t transform_image_with_ppa(const uint8_t *src, uint8_t *dst)
{
    float scale_factor = 1.0f;
    uint16_t crop_w = FINAL_WIDTH;
    uint16_t crop_h = FINAL_HEIGHT;

    // Automatischer Algorithmus für maximalen Bildausschnitt im 1/16 Hardware-Raster.
    for (int n = 1; n <= 16; n++) {
        // Integer-Aufrunden (Ceil-Logik): (Wert * 16 + (n - 1)) / n
        // Das garantiert, dass crop * scale(n/16) MINDESTENS FINAL_WIDTH ergibt!
        uint16_t test_crop_w = (FINAL_WIDTH * 16 + (n - 1)) / n;
        uint16_t test_crop_h = (FINAL_HEIGHT * 16 + (n - 1)) / n;
        
        // Passt das in den Sensor (800x800)?
        // Da n bei 1 beginnt, ist das erste gefundene Ergebnis das größtmögliche!
        if (test_crop_w <= EXAMPLE_MIPI_CSI_HRES && test_crop_h <= EXAMPLE_MIPI_CSI_VRES) {
            scale_factor = (float)n / 16.0f;
            crop_w = test_crop_w;
            crop_h = test_crop_h;
            break;
        }
    }
    
    // Zentrierter Offset
    uint16_t offset_x = (EXAMPLE_MIPI_CSI_HRES - crop_w) / 2;
    uint16_t offset_y = (EXAMPLE_MIPI_CSI_VRES - crop_h) / 2;

    ESP_LOGI(TAG, "PPA Auto-Config: Crop %dx%d -> %dx%d | Scale %f (Offset %d,%d)", 
             crop_w, crop_h, FINAL_WIDTH, FINAL_HEIGHT, scale_factor, offset_x, offset_y);

    ppa_srm_oper_config_t srm_config = {
        .in = {
            .buffer = src,
            .pic_w = EXAMPLE_MIPI_CSI_HRES,
            .pic_h = EXAMPLE_MIPI_CSI_VRES,
            .block_w = crop_w,          
            .block_h = crop_h,          
            .block_offset_x = offset_x, 
            .block_offset_y = offset_y, 
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = dst,
            .buffer_size = FINAL_BUFFER_SIZE_ALIGNED,
            .pic_w = FINAL_WIDTH,       
            .pic_h = FINAL_HEIGHT,      
            .block_offset_x = 0,
            .block_offset_y = 0,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB888,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
        .scale_x = scale_factor,  
        .scale_y = scale_factor,
        .rgb_swap = 0,
        .byte_swap = 0,
        .mode = PPA_TRANS_MODE_BLOCKING,
        .mirror_x = true,
        .mirror_y = false,
    };

    esp_err_t ret = ppa_do_scale_rotate_mirror(ppa_srm_handle, &srm_config);
    
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "PPA transform failed: %s", esp_err_to_name(ret));
    }
    
    return ret;
}

void crop_center_224(const uint8_t *src, int src_w, int src_h, uint8_t *dst) {
    int dst_w = 224;
    int dst_h = 224;
    
    int start_x = (src_w - dst_w) / 2;
    int start_y = (src_h - dst_h) / 2;

    for (int y = 0; y < dst_h; y++) {
        const uint8_t *src_ptr = src + ((start_y + y) * src_w + start_x) * 3;
        uint8_t *dst_ptr = dst + (y * dst_w) * 3;
        memcpy(dst_ptr, src_ptr, dst_w * 3);
    }
}

// In-Place Cropping: Verändert den Buffer direkt!
// Voraussetzung: src_w und src_h müssen >= 224 sein.
void crop_center_inplace(uint8_t *buffer, int src_w, int src_h) {
    const int dst_w = TM_INPUT_WIDTH;
    const int dst_h = TM_INPUT_HEIGHT;
    const int channels = TM_INPUT_CHANNELS; // RGB888

    int start_x = (src_w - dst_w) / 2;
    int start_y = (src_h - dst_h) / 2;

    // Wir iterieren Zeile für Zeile und schieben die Daten nach vorne
    // Da wir von einem größeren Bild auf ein kleineres croppen und am Anfang (Index 0)
    // zu schreiben beginnen, ist der Lese-Zeiger (src_ptr) immer VOR dem Schreib-Zeiger (dst_ptr).
    // Daher ist das sicher.
    for (int y = 0; y < dst_h; y++) {
        // Lese-Position: Start-Offset + aktuelle Zeile
        uint8_t *src_ptr = buffer + ((start_y + y) * src_w + start_x) * channels;
        
        // Schreib-Position: Einfach linear ab 0
        uint8_t *dst_ptr = buffer + (y * dst_w * channels);
        
        // memmove ist sicherer bei überlappenden Bereichen als memcpy
        memmove(dst_ptr, src_ptr, dst_w * channels);
    }
}

// ============================================================
// NEU: Separater Task für TFLite Klassifikation (läuft auf Core 1)
// ============================================================
void classifier_task(void *arg) {
    classification_result_t result;
    
    // Lokaler Arbeits-Puffer für diesen Task (damit wir den Shared Buffer nicht blockieren)
    size_t img_size_bytes = TM_INPUT_WIDTH * TM_INPUT_HEIGHT * TM_INPUT_CHANNELS;
    uint8_t *local_working_buffer = heap_caps_aligned_alloc(CACHE_ALIGNMENT, img_size_bytes, MALLOC_CAP_SPIRAM);

    ESP_LOGI(TAG, "Classifier task started on Core %d", xPortGetCoreID());
    
    while (1) {
        // Warten auf Signal (blockiert, wenn nichts zu tun ist)
        if (xSemaphoreTake(xSemNewImageAvailable, portMAX_DELAY) == pdTRUE) {
            
            // 1. Daten sicher abholen (kurze Blockierzeit für den Mutex)
            if (xSemaphoreTake(xMutexLatestImage, portMAX_DELAY) == pdTRUE) {
                esp_cache_msync(shared_latest_image_buffer, img_size_bytes, ESP_CACHE_MSYNC_FLAG_INVALIDATE);
                memcpy(local_working_buffer, shared_latest_image_buffer, img_size_bytes);
                xSemaphoreGive(xMutexLatestImage);
            }

            // 2. Inferenz auf der lokalen Kopie durchführen (dauert lange, z.B. 300ms)
            // Währenddessen kann der Frame-Task den shared_buffer schon wieder mit neuen Bildern überschreiben.
            if (classifier_run(local_working_buffer, &result)) {
                
                // --- Ergebnis verarbeiten (MQTT/Webserver) ---
                ESP_LOGI(TAG, "Class: %s (%.1f%%)", result.class_name, result.confidence);
                webserver_update_classification(result.class_name, result.confidence);

                char mqtt_payload[128];
                snprintf(mqtt_payload, sizeof(mqtt_payload), 
                         "{\"class\": \"%s\", \"confidence\": %.1f}", 
                         result.class_name, result.confidence);
                         

                if(strcmp(result.class_name, "Pfeil Links") == 0)
                     esp_mqtt_client_publish(mqtt_client, "SPS", "rech", 0, 0, 0);
                else
                     esp_mqtt_client_publish(mqtt_client, "SPS", "link", 0, 0, 0);
            }
            
            // LOOP ENDE:
            // Der Task springt sofort wieder nach oben zu xSemaphoreTake.
            // Wenn während des Rechnens "xSemaphoreGive" vom Frame Task aufgerufen wurde,
            // ist das Semaphor jetzt "Voll" und xSemaphoreTake rauscht sofort durch -> Nächstes Bild!
            // Wenn nichts passiert ist, schläft er hier.
        }
    }
}

// ============================================================
// Frame Processing Task - MIT CACHE-SYNCHRONISATION
// ============================================================
void frame_processing_task(void *arg) {
    frame_event_t evt;

    ESP_LOGI(TAG, "Frame processing task started on Core %d", xPortGetCoreID());

    // Buffer für JPEG Encoding
    // MALLOC_CAP_DMA sorgt dafür, dass der Buffer in nicht-cachebarem Speicher liegt.
    // Damit liest memcpy() im Webserver garantiert die frischen JPEG-Encoder-DMA-Daten,
    // ohne dass ein manueller Cache-Sync nötig ist.
    uint8_t *jpeg_buffer = heap_caps_aligned_calloc(CACHE_ALIGNMENT, 1, JPEG_BUFFER_SIZE, 
                                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);

    // Buffer für Classifier Input
    size_t classifier_input_size = TM_INPUT_WIDTH * TM_INPUT_HEIGHT * TM_INPUT_CHANNELS;
    uint8_t *classifier_input = heap_caps_malloc(classifier_input_size, MALLOC_CAP_SPIRAM);

    // NEU: Buffer für skaliertes Bild (224x224, RGB888) - für JPEG und TFLite
    uint8_t *scaled_buffer = heap_caps_aligned_calloc(CACHE_ALIGNMENT, 1, FINAL_BUFFER_SIZE_ALIGNED, MALLOC_CAP_SPIRAM);

    if (!jpeg_buffer || !classifier_input || !scaled_buffer) {
        ESP_LOGE(TAG, "Failed to allocate buffers!");
        ESP_LOGE(TAG, "  jpeg_buffer: %p", jpeg_buffer);
        ESP_LOGE(TAG, "  classifier_input: %p", classifier_input);
        ESP_LOGE(TAG, "  scaled_buffer: %p", scaled_buffer);
        vTaskDelete(NULL);
        return;
    }
    
    // NEU: Einmalig den genullten Buffer ins RAM flushen.
    // calloc nullt den Speicher im CPU-Cache. Da PPA und JPEG-Encoder (DMA) direkt aufs RAM zugreifen,
    // müssen wir sicherstellen, dass das RAM auch wirklich genullt ist.
    // Falls PPA durch Rundungsfehler am Rand Pixel auslässt, sind diese dann schwarz und nicht bunt.
    esp_cache_msync(scaled_buffer, FINAL_BUFFER_SIZE_ALIGNED, ESP_CACHE_MSYNC_FLAG_DIR_C2M);

    ESP_LOGI(TAG, "Buffers allocated:");
    ESP_LOGI(TAG, "  JPEG buffer: %d bytes", JPEG_BUFFER_SIZE);
    ESP_LOGI(TAG, "  Scaled: %d bytes (%dx%d)", FINAL_BUFFER_SIZE_ALIGNED, FINAL_WIDTH, FINAL_HEIGHT);

    while (1) {
        if (xQueueReceive(xFrameQueue, &evt, portMAX_DELAY) == pdTRUE) {
            
            // ============================================================
            // Schritt 1: Cache INVALIDIEREN wäre nur notwendig, wenn die CPU
            // direkt auf den Framebuffer zugreifen würde. Da wir aber PPA verwenden,
            // das per DMA liest, können wir diesen Schritt überspringen. 
            // PPA wird die Daten direkt aus dem RAM lesen,
            // ============================================================
            //esp_cache_msync((void *)evt.buffer, cam_ctx.buffer_size, 
            //               ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
            
            // PPA für Spiegelung, RGB565->RGB888 UND Skalierung (Hardware)
            // Da PPA_TRANS_MODE_BLOCKING gesetzt ist, wartet der Task hier, bis die Hardware fertig ist.
            esp_err_t ppa_ret = transform_image_with_ppa((const uint8_t *)evt.buffer, scaled_buffer);
            
            // Sobald die Hardware fertig ist, läuft der Code hier weiter!
            if (ppa_ret != ESP_OK) {
                ESP_LOGE(TAG, "PPA transform failed, skipping frame");
                ready_to_process = true;
                continue;
            }

            // ============================================================
            // KEIN Cache-Invalidate hier!
            // Der JPEG-Encoder-Treiber kümmert sich intern um die 
            // Cache-Kohärenz für seinen Input (scaled_buffer).
            // ============================================================

            // ============================================================
            // JPEG Encoding
            // ============================================================
            jpeg_encode_cfg_t enc_config = {
                .src_type = JPEG_ENCODE_IN_FORMAT_RGB888,
                .sub_sample = JPEG_DOWN_SAMPLING_YUV422, // NEU: YUV420 komprimiert stärker als YUV422 (kleinere Datei)
                .image_quality = 80,                     // NEU: Qualität auf 40 senken (reduziert WLAN-Delay massiv)
                .width = FINAL_WIDTH,
                .height = FINAL_HEIGHT,
            };

            uint32_t jpeg_size = 0;
            
            esp_err_t ret = jpeg_encoder_process(jpeg_handle, &enc_config, 
                                                 scaled_buffer, FINAL_BUFFER_SIZE_ALIGNED,
                                                 jpeg_buffer, JPEG_BUFFER_SIZE, 
                                                 &jpeg_size);

            if (ret == ESP_OK) {
                webserver_update_jpeg(jpeg_buffer, jpeg_size);
            } else {
                ESP_LOGE(TAG, "JPEG Encode failed: %s (size would be %lu)", esp_err_to_name(ret), jpeg_size);
            }

            // ============================================================
            // DANACH: Classifier mit dem NEUESTEN Bild füttern
            // ============================================================
            
            
            // Wir aktualisieren IMMER den "Latest Image" Buffer, egal was der Classifier gerade tut.
            // Mutex nehmen, um "Tearing" (halb geschriebene Bilder) zu verhindern.
            if (shared_latest_image_buffer && xSemaphoreTake(xMutexLatestImage, portMAX_DELAY) == pdTRUE) {
                // JETZT ist der richtige Zeitpunkt für Cache-Invalidate!
                // Der JPEG-Encoder ist fertig, jetzt braucht die CPU die PPA-Daten
                // aus dem RAM für den memcpy zum Classifier.
                esp_cache_msync(scaled_buffer, FINAL_BUFFER_SIZE_ALIGNED, 
                           ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_INVALIDATE);

                // Kopieren des skalierten Bildes in den Shared Bereich
                memcpy(shared_latest_image_buffer, scaled_buffer, classifier_input_size);
                
                xSemaphoreGive(xMutexLatestImage);
                
                // Signal setzen: "Neues Bild ist da!"
                // Wenn das Signal schon gesetzt war (Classifier rechnet noch), passiert nichts (overwrite).
                // Das ist genau das gewünschte Verhalten: Immer nur das Neueste zählt.
                xSemaphoreGive(xSemNewImageAvailable);
            }
        }
        ready_to_process = true;
    }
}

// Event Handler für MQTT Statusänderungen
static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data) {
    esp_mqtt_event_handle_t event = event_data;
    esp_mqtt_client_handle_t client = event->client;
    int msg_id;

    switch ((esp_mqtt_event_id_t)event_id) {
        
        // 1. Wenn verbunden: Abonnement abschicken
        case MQTT_EVENT_CONNECTED:
            ESP_LOGI("MQTT", "✅ Connected to Broker!");
            
            // Subscribe auf Topic "camvx/command" mit QoS 0
            msg_id = esp_mqtt_client_subscribe(client, MQTT_TOPIC_SUB, 0);
            ESP_LOGI("MQTT", "Subscribing to %s, msg_id=%d", MQTT_TOPIC_SUB, msg_id);
            break;

        case MQTT_EVENT_DISCONNECTED:
            ESP_LOGW("MQTT", "⚠️ Disconnected");
            break;

        // 2. Wenn Daten ankommen: Lesen und reagieren
        case MQTT_EVENT_DATA:
            ESP_LOGI("MQTT", "📩 Message received!");
            
            // WICHTIG: event->topic und event->data sind NICHT null-terminiert!
            // Man muss die Länge (topic_len / data_len) beachten.
            printf("TOPIC: %.*s\r\n", event->topic_len, event->topic);
            printf("DATA:  %.*s\r\n", event->data_len, event->data);

            // Beispiel: Einfache Befehlssteuerung
            // Vergleichen, ob das Topic stimmt
            if (strncmp(event->topic, MQTT_TOPIC_SUB, event->topic_len) == 0) {
                
                // Befehl "reboot" auswerten
                if (strncmp(event->data, "reboot", event->data_len) == 0) {
                    ESP_LOGW("MQTT", "Reboot command received!");
                    esp_restart();
                }
                
                // Befehl "light_on" (Beispiel)
                else if (strncmp(event->data, "light_on", event->data_len) == 0) {
                     ESP_LOGI("MQTT", "Turning Light ON (Placeholder)");
                     // Hier Code einfügen, um GPIO zu schalten
                }
            }
            break;

        case MQTT_EVENT_ERROR:
            ESP_LOGE("MQTT", "Connection Error");
            break;
            
        default:
            break;
    }
}

// Initialisierung von MQTT(in app_main aufrufen)
static void mqtt_app_start(void) {
    const esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = MQTT_BROKER_URI,
        // Optional: User/Passwort
        // .credentials.username = "user",
        // .credentials.authentication.password = "pass",
    };

    mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    esp_mqtt_client_register_event(mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(mqtt_client);
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
      ESP_ERROR_CHECK(nvs_flash_erase());
      ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Klassifikator initialisieren (VOR dem Task-Start!)
    if (!classifier_init()) {
        ESP_LOGE(TAG, "Classifier init failed!");
    }

    if (CONFIG_LOG_MAXIMUM_LEVEL > CONFIG_LOG_DEFAULT_LEVEL) {
        esp_log_level_set("wifi", CONFIG_LOG_MAXIMUM_LEVEL);
    }

    ESP_LOGI(TAG, "ESP_WIFI_MODE_STA");
    wifi_init_sta();

    start_webserver();

    //MQTT Client starten
    ESP_LOGI(TAG, "Starting MQTT Client...");
    mqtt_app_start(); 
    
    
    ret = ESP_FAIL;

    //Im Folgenden wird die Kamera in 7 Schritten initialisiert
    //1. esp_ldo_acquire_channel()     ← Stromversorgung für MIPI PHY (Kamera)
    //2. example_sensor_init()         ← Sensor per I2C konfigurieren ✓
    //3. esp_cam_new_csi_ctlr()        ← CSI-Controller initialisieren
    //4. esp_cam_ctlr_register_event_callbacks() ← Callbacks für Frame-Ereignisse registrieren
    //5. esp_cam_ctlr_enable()         ← Controller aktivieren
    //6. esp_isp_new_processor()       ← ISP für RAW→RGB565 Umwandlung
    //7. esp_cam_ctlr_start()          ← Kamera startet Bildaufnahme

    //Stromversorgung für die Kamera einschalten
    esp_ldo_channel_handle_t ldo_mipi_phy = NULL;
    esp_ldo_channel_config_t ldo_mipi_phy_config = {
        .chan_id = CONFIG_EXAMPLE_USED_LDO_CHAN_ID,
        .voltage_mv = CONFIG_EXAMPLE_USED_LDO_VOLTAGE_MV,
    };
    ESP_ERROR_CHECK(esp_ldo_acquire_channel(&ldo_mipi_phy_config, &ldo_mipi_phy));

    //Hier werden zwei Framebuffer im PSRAM alloziert, in die die Kamera abwechselnd
    //ihre Bilddaten ablegt.
    cam_ctx.buffer_size = EXAMPLE_MIPI_CSI_HRES * EXAMPLE_MIPI_CSI_VRES * EXAMPLE_RGB565_BITS_PER_PIXEL / 8;
    cam_ctx.current_buffer_idx = 0;

    for (int i = 0; i < NUM_FRAME_BUFFERS; i++) {
        cam_ctx.frame_buffers[i] = heap_caps_aligned_calloc(CACHE_ALIGNMENT, 1, cam_ctx.buffer_size, MALLOC_CAP_SPIRAM);
        if (cam_ctx.frame_buffers[i] == NULL) {
            ESP_LOGE(TAG, "Failed to allocate frame buffer %d", i);
            return;
        }
        
        ESP_LOGD(TAG, "Allocated buffer[%d]: %p", i, cam_ctx.frame_buffers[i]);
    }

    //Kamerasensor initialisieren (über I2C)
    i2c_master_bus_handle_t i2c_bus_handle = NULL;
    example_sensor_init(I2C_NUM_0, &i2c_bus_handle);

    //Hier wird sozusagen der Gerätetreiber für die Kamera initialisiert
    //Normalerweise würde die Kamera RAW8 Daten liefern, hierduch bekommen wir
    //aber schon RGB565 Daten von der Kamera.
    esp_cam_ctlr_csi_config_t csi_config = {
        .ctlr_id = 0,
        .h_res = EXAMPLE_MIPI_CSI_HRES,
        .v_res = EXAMPLE_MIPI_CSI_VRES,
        .lane_bit_rate_mbps = EXAMPLE_MIPI_CSI_LANE_BITRATE_MBPS,
        .input_data_color_type = CAM_CTLR_COLOR_RAW8,
        .output_data_color_type = CAM_CTLR_COLOR_RGB565,
        .data_lane_num = 2,
        .byte_swap_en = false,
        .queue_items = 2,
    };
    esp_cam_ctlr_handle_t cam_handle = NULL;
    ret = esp_cam_new_csi_ctlr(&csi_config, &cam_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "csi init fail[%d]", ret);
        return;
    }

    //Hier werden die Callback-Funktionen registriert, die aufgerufen werden,
    //wenn ein neues Bild aufgenommen wurde bzw. wenn ein neuer Framebuffer
    //für die Kamera benötigt wird.
    esp_cam_ctlr_evt_cbs_t cbs = {
        .on_get_new_trans = s_camera_get_new_vb,
        .on_trans_finished = s_camera_get_finished_trans,
    };
    
    if (esp_cam_ctlr_register_event_callbacks(cam_handle, &cbs, &cam_ctx) != ESP_OK) {
        ESP_LOGE(TAG, "ops register fail");
        return;
    }

    ESP_ERROR_CHECK(esp_cam_ctlr_enable(cam_handle));

    isp_proc_handle_t isp_proc = NULL;
    esp_isp_processor_cfg_t isp_config = {
        .clk_hz = 80 * 1000 * 1000,
        .input_data_source = ISP_INPUT_DATA_SOURCE_CSI,
        .input_data_color_type = ISP_COLOR_RAW8,
        .output_data_color_type = ISP_COLOR_RGB565,
        .has_line_start_packet = false,
        .has_line_end_packet = false,
        .h_res = EXAMPLE_MIPI_CSI_HRES,
        .v_res = EXAMPLE_MIPI_CSI_VRES,
    };
    ESP_ERROR_CHECK(esp_isp_new_processor(&isp_config, &isp_proc));
    ESP_ERROR_CHECK(esp_isp_enable(isp_proc));

    //Der ESP32-P4 hat eine Hardware JPEG Kodierungseinheit, die hier initialisiert wird
    jpeg_encode_engine_cfg_t jpeg_eng_cfg = {
        .intr_priority = 0,
        .timeout_ms = 40,
    };
    ESP_ERROR_CHECK(jpeg_new_encoder_engine(&jpeg_eng_cfg, &jpeg_handle));

    // ============================================================
    // NEU: Watchdog so konfigurieren, dass Core 1 IDLE nicht überwacht wird
    // ============================================================
    esp_task_wdt_config_t wdt_config = {
        .timeout_ms = 30000,           // 30 Sekunden Timeout
        .idle_core_mask = (1 << 0),    // Nur Core 0 IDLE überwachen (Bit 0 = Core 0)
        .trigger_panic = true,
    };
    esp_err_t wdt_err = esp_task_wdt_reconfigure(&wdt_config);
    if (wdt_err == ESP_OK) {
        ESP_LOGI(TAG, "Watchdog reconfigured: Core 1 IDLE excluded");
    } else {
        ESP_LOGW(TAG, "Watchdog reconfigure failed: %s", esp_err_to_name(wdt_err));
    }
    // ============================================================

    vTaskDelay(pdMS_TO_TICKS(10000));

    // Queues erstellen
    xFrameQueue = xQueueCreate(5, sizeof(frame_event_t));
    
    // ANSTATT: xClassifierQueue = xQueueCreate(...);
    // MACHEN WIR DAS:
    xMutexLatestImage = xSemaphoreCreateMutex();
    xSemNewImageAvailable = xSemaphoreCreateBinary();
    
    // Puffer im PSRAM für den Austausch anlegen
    size_t img_size = TM_INPUT_WIDTH * TM_INPUT_HEIGHT * TM_INPUT_CHANNELS;
    shared_latest_image_buffer = heap_caps_aligned_alloc(CACHE_ALIGNMENT, img_size, MALLOC_CAP_SPIRAM);
    
    if (!shared_latest_image_buffer) {
        ESP_LOGE(TAG, "Failed to alloc shared image buffer");
        return;
    }

    // ============================================================
    // WICHTIG: Tasks auf verschiedene Kerne verteilen
    // ============================================================
    
    // Frame Processing (Kamera, Skalierung, JPEG) -> Core 0
    xTaskCreatePinnedToCore(
        frame_processing_task, 
        "frame_proc", 
        8192, 
        NULL, 
        4,      // Priorität RUNTER auf 4
        NULL, 
        0       // Core 0 - Kamera/JPEG
    );
    
    // Classifier Task (TFLite Inferenz) -> Core 1
    xTaskCreatePinnedToCore(
        classifier_task, 
        "classifier", 
        16384,  // Größerer Stack für TFLite
        NULL, 
        6,      // Priorität HOCH auf 6 (höher als frame_proc)
        NULL, 
        1       // Core 1 - TFLite reserviert
    );
    
    // ============================================================

    
    //Initialisierung der ESP CAM controller transaction - Struktur für die erste Übertragung
    esp_cam_ctlr_trans_t trans_init = {
        .buffer = cam_ctx.frame_buffers[0],
        .buflen = cam_ctx.buffer_size,
    };

    //registriert einen Buffer bei der Kamera, in den das erste aufgenommene Bild geschrieben werden soll
    ESP_ERROR_CHECK(esp_cam_ctlr_receive(cam_handle, &trans_init, 0)); 
    

    //Bevor die Kamera gestartet wird, muss noch der PPA SRM Client initialisiert werden
    //Dieser wird für die Skalierung der Bilder von der Kamera auf die gewünschte Auflösung
    ppa_client_config_t ppa_client_config = {
        .oper_type = PPA_OPERATION_SRM,
    };
    ESP_ERROR_CHECK(ppa_register_client(&ppa_client_config, &ppa_srm_handle));
    ESP_LOGI(TAG, "PPA Engine initialized");

    //Hier wird die Kamera gestartet/eingeschaltet. Die Callback-Funktionen werden nun 
    //aufgerufen, sobald ein Bild aufgenommen wurde.
    ESP_LOGI(TAG, "Starting camera...");
    ESP_ERROR_CHECK(esp_cam_ctlr_start(cam_handle));

    while (1) {
        //In der Main-Schleife passiert nichts mehr, sie gibt nur jede Sekunde eine Log-Meldung aus
        vTaskDelay(pdMS_TO_TICKS(1000));
        ESP_LOGI(TAG, "Main loop on Core %d", xPortGetCoreID());

        // 1. Freier INTERNER Speicher (SRAM) - Schnell, aber klein
        size_t free_sram = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        // Optional: Größter zusammenhängender Block (wichtig für große Allokationen)
        size_t max_sram_block = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);

        // 2. Freier EXTERNER Speicher (PSRAM) - Groß, aber langsamer
        size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

        ESP_LOGI("MEMORY", "Free SRAM: %d KB (Max Block: %d KB) | Free PSRAM: %d KB", 
         free_sram / 1024, 
         max_sram_block / 1024, 
         free_psram / 1024);
    }
}


