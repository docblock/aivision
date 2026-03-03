#include <esp_http_server.h>
#include <esp_log.h>
#include <sys/param.h>
#include "webserver.h"

static const char *TAG = "webserver";

// Globale Variablen für JPEG-Daten
static uint8_t *g_jpeg_data = NULL;
static size_t g_jpeg_size = 0;
static SemaphoreHandle_t g_jpeg_mutex = NULL;

// NEU: Globale Variablen für Klassifizierung
static char g_cls_class[32] = "-";
static float g_cls_prob = 0.0f;

// HTML-Seite
static const char* html_page = 
"<!DOCTYPE html>"
"<html>"
"<head>"
"<meta charset='UTF-8'>"
"<meta name='viewport' content='width=device-width, initial-scale=1.0'>"
"<title>ESP32-P4 Kamera</title>"
"<style>"
"body{font-family:Arial;text-align:center;margin:20px;background:#f0f0f0}"
/* Haupt-Container für Bild und Buttons nebeneinander */
".container { display: flex; justify-content: center; align-items: flex-start; gap: 20px; flex-wrap: wrap; }"
/* Bereich für Bild und Ergebnis */
".image-area { display: flex; flex-direction: column; align-items: center; }"
/* Bild Style */
"#preview{max-width:800px;max-height:600px;border:2px solid #333;background:#fff}"
/* Bereich für Buttons (rechts) */
".controls { display: flex; flex-direction: column; gap: 10px; margin-top: 0; }"
/* Ergebnis Box unter dem Bild */
"#resultBox{font-size:24px;font-weight:bold;color:#333;margin-top:10px;min-height:30px;}"
"#prob{color:#666;font-size:20px;}"
/* Buttons */
"button{width:200px;height:80px;font-size:18px;cursor:pointer;border:none;border-radius:5px;color:white;vertical-align:middle}"
"#btnToggle{background:#888;white-space:pre-wrap;line-height:1.2}"
"#btnSave{background:#2196F3}"
"button:hover{opacity:0.8}"
"</style>"
"</head>"
"<body>"
"<h1>ESP32-P4 Live Kamera</h1>"

/* Flexbox Container Start */
"<div class='container'>"
  
  /* Linke Seite: Bild + Ergebnis */
  "<div class='image-area'>"
    "<div><img id='preview' src='' alt='Drücke Start für Live-Bild'></div>"
    "<div id='resultBox'>"
      "<span id='className'>Warte auf Start...</span> "
      "<span id='prob'></span>"
    "</div>"
  "</div>"

  /* Rechte Seite: Buttons untereinander */
  "<div class='controls'>"
    "<button id='btnToggle' onclick='toggle()'>Starte&#10;Aufnahme</button>"
    "<button id='btnSave' onclick='save()'>Speichern</button>"
  "</div>"

"</div>" 
/* Container Ende */

"<script>"
"let currentImage = '';"
"let streamInterval = null;"
"const btn = document.getElementById('btnToggle');"

// NEU: Funktion zum Holen des Klassifizierungsstatus
"function fetchStatus(){"
"  fetch('/status').then(r=>r.json()).then(d=>{"
"    document.getElementById('className').innerText = d.c;"
"    if(d.c !== '-') {"
"       document.getElementById('prob').innerText = '(' + d.p + '%)';"
"    } else {"
"       document.getElementById('prob').innerText = '';"
"    }"
"  }).catch(e=>{});"
"}"

"function capture(){"
"  fetch('/capture').then(r=>r.blob()).then(blob=>{"
"    if(currentImage) URL.revokeObjectURL(currentImage);"
"    currentImage = URL.createObjectURL(blob);"
"    document.getElementById('preview').src = currentImage;"
"  }).catch(e=>console.log('Fehler: '+e));"
"}"

"function loop(){"
"  capture();"
"  fetchStatus();"
"}"

"function toggle(){"
"  if(streamInterval){"
    // STOP
"    clearInterval(streamInterval);"
"    streamInterval = null;"
"    btn.innerText = 'Starte\\nAufnahme';" 
"    btn.style.background = '#888';"     
"  } else {"
    // START
"    loop();" // Sofort einmal ausführen
"    streamInterval = setInterval(loop, 250);" 
"    btn.innerText = 'Stoppe\\nAufnahme';"
"    btn.style.background = '#4CAF50';"  
"  }"
"}"

"function save(){"
"  if(!currentImage){alert('Kein Bild zum Speichern vorhanden!');return;}"
"  const a = document.createElement('a');"
"  a.href = currentImage;"
"  const now = new Date();"
"  const timestamp = now.getFullYear()+'-'+(now.getMonth()+1).toString().padStart(2,'0')+'-'+now.getDate().toString().padStart(2,'0')+'_'+now.getHours().toString().padStart(2,'0')+'-'+now.getMinutes().toString().padStart(2,'0')+'-'+now.getSeconds().toString().padStart(2,'0');"
"  a.download = 'CamBild_'+timestamp+'.jpg';"
"  a.click();"
"}"
"</script>"
"</body>"
"</html>";

// Handler: Haupt-Webseite
static esp_err_t root_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, html_page, HTTPD_RESP_USE_STRLEN);
}

// NEU: Handler für Status (JSON)
static esp_err_t status_handler(httpd_req_t *req)
{
    char json_response[128];
    
    // Mutex nutzen um String-Konsistenz zu wahren
    if (xSemaphoreTake(g_jpeg_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        snprintf(json_response, sizeof(json_response), 
                 "{\"c\": \"%s\", \"p\": \"%.1f\"}", 
                 g_cls_class, g_cls_prob);
        xSemaphoreGive(g_jpeg_mutex);
    } else {
        // Fallback falls Mutex blockiert
        sprintf(json_response, "{\"c\": \"-\", \"p\": \"0.0\"}");
    }

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json_response, HTTPD_RESP_USE_STRLEN);
}

// Handler: JPEG Capture
static esp_err_t capture_handler(httpd_req_t *req)
{
    if (xSemaphoreTake(g_jpeg_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    if (g_jpeg_data == NULL || g_jpeg_size == 0) {
        xSemaphoreGive(g_jpeg_mutex);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No image available");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=capture.jpg");
    
    esp_err_t res = httpd_resp_send(req, (const char *)g_jpeg_data, g_jpeg_size);
    
    xSemaphoreGive(g_jpeg_mutex);
    return res;
}

static const httpd_uri_t uri_root = {
    .uri       = "/",
    .method    = HTTP_GET,
    .handler   = root_handler,
    .user_ctx  = NULL
};

// NEU: Status Endpoint registrieren
static const httpd_uri_t uri_status = {
    .uri       = "/status",
    .method    = HTTP_GET,
    .handler   = status_handler,
    .user_ctx  = NULL
};

static const httpd_uri_t uri_capture = {
    .uri       = "/capture",
    .method    = HTTP_GET,
    .handler   = capture_handler,
    .user_ctx  = NULL
};

httpd_handle_t start_webserver(void)
{
    g_jpeg_mutex = xSemaphoreCreateMutex();
    
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 8;
    config.stack_size = 8192;

    httpd_handle_t server = NULL;
    
    ESP_LOGI(TAG, "Starting HTTP Server on port %d", config.server_port);
    
    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_register_uri_handler(server, &uri_root);
        httpd_register_uri_handler(server, &uri_capture);
        httpd_register_uri_handler(server, &uri_status); // NEU
        ESP_LOGI(TAG, "Webserver started successfully");
        return server;
    }

    ESP_LOGE(TAG, "Failed to start webserver");
    return NULL;
}

void webserver_update_jpeg(const uint8_t *jpeg_data, size_t jpeg_size)
{
    if (g_jpeg_mutex == NULL) return;
    
    if (xSemaphoreTake(g_jpeg_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        static uint8_t *stored_jpeg = NULL;
        static size_t stored_size = 0;
        
        if (jpeg_size > stored_size) {
            if (stored_jpeg) free(stored_jpeg);
            stored_jpeg = malloc(jpeg_size);
            stored_size = jpeg_size;
        }
        
        if (stored_jpeg) {
            memcpy(stored_jpeg, jpeg_data, jpeg_size);
            g_jpeg_data = stored_jpeg;
            g_jpeg_size = jpeg_size;
        }
        
        xSemaphoreGive(g_jpeg_mutex);
    }
}

// NEU: Funktion um Klassifizierungsdaten zu aktualisieren
void webserver_update_classification(const char *class_name, float prob)
{
    if (g_jpeg_mutex == NULL) return;

    if (xSemaphoreTake(g_jpeg_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        // Sicherheitskopie des Strings
        strncpy(g_cls_class, class_name, sizeof(g_cls_class) - 1);
        g_cls_class[sizeof(g_cls_class) - 1] = '\0'; // Null-Terminierung garantieren
        g_cls_prob = prob * 100.0f; // Prozentwert speichern
        xSemaphoreGive(g_jpeg_mutex);
    }
}