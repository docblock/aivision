#include "image_classifier.h"
#include "model.h"
#include "image_links.h"
#include "image_rechts.h"

#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/system_setup.h"
#include "tensorflow/lite/schema/schema_generated.h"
#include "tensorflow/lite/micro/kernels/micro_ops.h"

// ESP-IDF Headers
extern "C" {
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
} 

#include "sdkconfig.h" // WICHTIG: Sicherstellen, dass dies inkludiert ist

#include <cstring>
#include <cmath>

static const char* TAG = "classifier";

// Klassennamen - NUR ZWEI KLASSEN
static const char* class_names[] = {
    "Pfeil Links",   // Index 0
    "Kein Pfeil",   // Index 1
    "Pfeil Rechts"  // Index 2
};
static const int num_classes = sizeof(class_names) / sizeof(class_names[0]);

// TFLite Globals
namespace {
    const tflite::Model* model = nullptr;
    tflite::MicroInterpreter* interpreter = nullptr;
    TfLiteTensor* input_tensor = nullptr;
    TfLiteTensor* output_tensor = nullptr;
    
    // 455KB ist ein Versuch wert. Wenn das Modell größer ist, landest du im Fallback (PSRAM).
    constexpr int kTensorArenaSize = 4*1024*1024;; 
    
    uint8_t* tensor_arena = nullptr;
    
    // Input Quantisierungsparameter
    float input_scale = 1.0f;
    int32_t input_zero_point = 0;
    
    // NEU: Output Quantisierungsparameter
    float output_scale = 1.0f;
    int32_t output_zero_point = 0;
    
    // NEU: Lookup-Tabelle für schnelle Quantisierung
    int8_t quantization_lut[256];
}

bool classifier_init(void) {
    ESP_LOGI(TAG, "Initializing TFLite classifier...");

    // --- DIAGNOSE START ---
    ESP_LOGI(TAG, "--- Acceleration Check ---");

    #if defined(CONFIG_ESP_TFLITE_MICRO_ESP_NN) || defined(CONFIG_TFLITE_MICRO_ESP_NN)
        ESP_LOGI(TAG, "✅ ESP-NN Optimizations: ENABLED (Compiled in)");
    #else
        ESP_LOGW(TAG, "❌ ESP-NN Optimizations: DISABLED (Using Reference Kernels!)");
        ESP_LOGW(TAG, "   -> Check menuconfig: Component config -> TFLite Micro -> Use ESP-NN");
    #endif

    // Spezifischer Check auf Vektorerweiterungen (falls P4 spezifische Flags existieren)
    #ifdef CONFIG_COMPILER_OPTIMIZATION_PERF
        ESP_LOGI(TAG, "⚡ Compiler Optimization: -O2 (Performance)");
    #else
        ESP_LOGW(TAG, "⚠️ Compiler Optimization: Debug/Default (Slow!)");
    #endif

    #if CONFIG_ESP32P4_DATA_CACHE_16KB
        ESP_LOGI(TAG, "💾 P4 Cache Config seems standard");
    #endif
    // --- DIAGNOSE ENDE ---

    // === START ÄNDERUNG: Kaskadierte Speicher-Allokation ===
    
    // VERSUCH 1: TCM (Tightly Coupled Memory) - Der schnellste Speicher
    ESP_LOGI(TAG, "Versuche Allokation im TCM...");
    tensor_arena = (uint8_t*)heap_caps_aligned_alloc(16, kTensorArenaSize, MALLOC_CAP_TCM);

    if (!tensor_arena) {
        ESP_LOGI(TAG, "TCM voll oder nicht verfügbar. Versuche normalen internen RAM...");
        // VERSUCH 2: Normaler Interner RAM 
        tensor_arena = (uint8_t*)heap_caps_aligned_alloc(16, kTensorArenaSize, MALLOC_CAP_INTERNAL);
    }

    if (!tensor_arena) {
        ESP_LOGW(TAG, "Interner RAM reicht nicht. Nutze PSRAM (SPIRAM).");
        // VERSUCH 3: PSRAM (Fallback) - Hier brauchen wir 128-Byte Alignment für Cache
        tensor_arena = (uint8_t*)heap_caps_aligned_alloc(128, kTensorArenaSize, MALLOC_CAP_SPIRAM);
    }
    
    // === ENDE ÄNDERUNG ===

    if (!tensor_arena) {
        ESP_LOGE(TAG, "Failed to allocate tensor arena (Out of memory everywhere!)");
        return false;
    }

    // Alignment-Info ausgeben
    int alignment = 16;
    if ((uintptr_t)tensor_arena % 64 == 0) alignment = 64;
    ESP_LOGI(TAG, "Tensor arena at %p (%d-byte aligned)", tensor_arena, alignment);
    
    model = tflite::GetModel(g_model);
    if (model->version() != TFLITE_SCHEMA_VERSION) {
        ESP_LOGE(TAG, "Model schema mismatch");
        return false;
    }

    static tflite::MicroMutableOpResolver<15> resolver;
    /*resolver.AddConv2D();
    resolver.AddDepthwiseConv2D();
    resolver.AddReshape();
    resolver.AddSoftmax();
    resolver.AddFullyConnected();
    resolver.AddMaxPool2D();
    resolver.AddAveragePool2D();
    resolver.AddQuantize();
    resolver.AddDequantize();
    resolver.AddMean();
    resolver.AddPad();
    resolver.AddAdd();
    resolver.AddMul();
    resolver.AddSub();
    resolver.AddLogistic();
    resolver.AddTanh();
    resolver.AddConcatenation();
    resolver.AddPack();
    resolver.AddUnpack();
    resolver.AddSplit();
    resolver.AddTranspose();
    resolver.AddShape();
    */

    resolver.AddDepthwiseConv2D();
    resolver.AddConv2D();
    resolver.AddMaxPool2D();
    resolver.AddAveragePool2D();
    resolver.AddFullyConnected();
    resolver.AddRelu();
    resolver.AddSoftmax();
    resolver.AddReshape();
    resolver.AddMean();
    resolver.AddMul();
    resolver.AddAdd();
    resolver.AddHardSwish();

    static tflite::MicroInterpreter static_interpreter(
        model, resolver, tensor_arena, kTensorArenaSize);
    interpreter = &static_interpreter;

    if (interpreter->AllocateTensors() != kTfLiteOk) {
        ESP_LOGE(TAG, "AllocateTensors failed!");
        return false;
    }

    size_t used_bytes = interpreter->arena_used_bytes();
    ESP_LOGI(TAG, "Tatsächlich verbrachter Speicher: %d Bytes\n", used_bytes);

    input_tensor = interpreter->input(0);
    output_tensor = interpreter->output(0);

    // Input Parameter
    input_scale = input_tensor->params.scale;
    input_zero_point = input_tensor->params.zero_point;
    
    // NEU: Output Parameter auslesen
    output_scale = output_tensor->params.scale;
    output_zero_point = output_tensor->params.zero_point;
    
    ESP_LOGI(TAG, "Init done. Input type: %d, Output type: %d", 
             input_tensor->type, output_tensor->type);
    ESP_LOGI(TAG, "Input:  scale=%.6f, zero_point=%ld", input_scale, input_zero_point);
    ESP_LOGI(TAG, "Output: scale=%.6f, zero_point=%ld", output_scale, output_zero_point);
    ESP_LOGI(TAG, "Output classes: %d", output_tensor->dims->data[1]);

    // NEU: Lookup-Tabelle vorberechnen
    // Das spart Rechenzeit pro Pixel während der Inferenz
    for (int i = 0; i < 256; i++) {
        // Berechnung durchführen: (value / scale) + zero_point
        int val = (int)round((float)i / input_scale + input_zero_point);
        // Clamping (-128 bis 127) direkt hier erledigen
        quantization_lut[i] = (int8_t)std::max(-128, std::min(127, val));
    }
    ESP_LOGI(TAG, "Quantization LUT calculated.");
    
    return true;
}

// Test-Modus: 0 = Kamera, 1 = Testbild 1, 2 = Testbild 2
#define TEST_MODE 0

bool classifier_run(const uint8_t* input_rgb888, classification_result_t* result) {
    if (!interpreter || !input_tensor || !output_tensor || !input_rgb888 || !result) {
        return false;
    }

    // NEU: Initialisieren
    result->confidence = -1.0f;
    result->class_index = -1;

    size_t input_size = TM_INPUT_WIDTH * TM_INPUT_HEIGHT * TM_INPUT_CHANNELS;

    if (TEST_MODE == 1) {
        // Testbild statt Kamera-Input verwenden
        ESP_LOGI(TAG, "TEST-MODUS: Verwende eingebettetes Testbild");
        input_rgb888 = test_links_rgb888;
    }
    else if (TEST_MODE == 2) {
        ESP_LOGI(TAG, "TEST-MODUS: Verwende eingebettetes Testbild");
        input_rgb888 = test_rechts_rgb888;
    }

    TickType_t t_start = xTaskGetTickCount();

    // ============================================================
    // Input-Verarbeitung basierend auf Tensor-Typ
    // ============================================================
    if (input_tensor->type == kTfLiteFloat32) {
        // Float (Type 1) - Code bleibt wie bisher
        float* output_ptr = input_tensor->data.f;
        
        if (TEST_MODE == 0) {
            for (size_t i = 0; i < input_size; i += 3) {
                output_ptr[i]     = (input_rgb888[i + 2] / 127.5f) - 1.0f;
                output_ptr[i + 1] = (input_rgb888[i + 1] / 127.5f) - 1.0f;
                output_ptr[i + 2] = (input_rgb888[i]     / 127.5f) - 1.0f;
            }
        }
    }
    else if (input_tensor->type == kTfLiteUInt8) {
        // UINT8 (Type 3)
        uint8_t* output_ptr = input_tensor->data.uint8;
        
        if (TEST_MODE == 0) {
            for (size_t i = 0; i < input_size; i += 3) {
                output_ptr[i]     = input_rgb888[i + 2]; // R
                output_ptr[i + 1] = input_rgb888[i + 1]; // G
                output_ptr[i + 2] = input_rgb888[i];     // B
            }
        }
    }
    else if (input_tensor->type == kTfLiteInt8) {
        int8_t* output_ptr = input_tensor->data.int8;
        
        // DEBUG: Parameter und erste Pixel
        ESP_LOGI(TAG, "=== DEBUG START ===");
        ESP_LOGI(TAG, "input_scale=%.6f, input_zero_point=%ld", input_scale, input_zero_point);
        ESP_LOGI(TAG, "Erste 9 Rohbytes: [%d, %d, %d] [%d, %d, %d] [%d, %d, %d]",
            input_rgb888[0], input_rgb888[1], input_rgb888[2],
            input_rgb888[3], input_rgb888[4], input_rgb888[5],
            input_rgb888[6], input_rgb888[7], input_rgb888[8]);
        
        for (size_t i = 0; i < input_size; i += 3) {
            uint8_t r_raw, g_raw, b_raw;
            
            // KEIN Rescaling! Das Modell hat Rescaling eingebettet.
            // Direkte Quantisierung über Lookup-Table (extrem schnell)
            
            // VORHER (langsam):
            // int r_q = (int)round((float)r_raw / input_scale + input_zero_point);
            // ...
            // output_ptr[i]     = (int8_t)std::max(-128, std::min(127, r_q));
            
            // NACHHER (sehr schnell):
            output_ptr[i]     = quantization_lut[input_rgb888[i + 2]];
            output_ptr[i + 1] = quantization_lut[input_rgb888[i + 1]];
            output_ptr[i + 2] = quantization_lut[input_rgb888[i]];
            
            // DEBUG: Erste 2 Pixel der Zeilen 0, 99 und 191 (letzte)
            size_t pixel_index = i / 3;
            size_t row = pixel_index / TM_INPUT_WIDTH;
            size_t col = pixel_index % TM_INPUT_WIDTH;
            
            if ((row == 0 || row == 99 || row == TM_INPUT_HEIGHT - 1) && col < 2) {
                ESP_LOGI(TAG, "Row %d, Pixel %d: raw=[%d,%d,%d] → quant=[%d,%d,%d]",
                    (int)row, (int)col, input_rgb888[i + 2], input_rgb888[i + 1], input_rgb888[i],
                    output_ptr[i], output_ptr[i+1], output_ptr[i+2]);
            }
        }
        
    }
    else {
        ESP_LOGE(TAG, "Unsupported input tensor type: %d", input_tensor->type);
        return false;
    }

    TickType_t t_input = xTaskGetTickCount();

    // Invoke
    TfLiteStatus invoke_status = interpreter->Invoke();
    
    TickType_t t_invoke = xTaskGetTickCount();
    
    if (invoke_status != kTfLiteOk) {
        ESP_LOGE(TAG, "Invoke failed");
        return false;
    }

    // Output verarbeiten mit korrekter Dequantisierung
    int output_size = output_tensor->dims->data[1];
    
    TickType_t t_output_start = xTaskGetTickCount();
    
    for (int i = 0; i < output_size; i++) {
        float confidence = 0;
        
        if (output_tensor->type == kTfLiteFloat32) {
            confidence = output_tensor->data.f[i];
        } 
        else if (output_tensor->type == kTfLiteUInt8) {
            // UINT8: Korrekte Dequantisierung
            confidence = (output_tensor->data.uint8[i] - output_zero_point) * output_scale;
        }
        else if (output_tensor->type == kTfLiteInt8) {
            // INT8: Korrekte Dequantisierung
            confidence = (output_tensor->data.int8[i] - output_zero_point) * output_scale;
        }

        // Clamp auf [0, 1] für Sicherheit
        if (confidence < 0.0f) confidence = 0.0f;
        if (confidence > 1.0f) confidence = 1.0f;

        ESP_LOGI(TAG, "Class %d (%s): raw=%d → %.1f%%", 
            i, 
            (i < num_classes) ? class_names[i] : "?",
            (output_tensor->type == kTfLiteInt8) ? output_tensor->data.int8[i] : 0,
            confidence * 100.0f);
            
        if (i == 0 || confidence > result->confidence) {
            result->confidence = confidence;
            result->class_index = i;
        }
    }
    
    TickType_t t_end = xTaskGetTickCount();
    
    // ============================================================
    // PROFILING OUTPUT
    // ============================================================
    ESP_LOGI(TAG, "⏱️ Timing Breakdown:");
    ESP_LOGI(TAG, "  Input copy:  %lu ms", (t_input - t_start) * portTICK_PERIOD_MS);
    ESP_LOGI(TAG, "  Invoke:      %lu ms", (t_invoke - t_input) * portTICK_PERIOD_MS);
    ESP_LOGI(TAG, "  Output:      %lu ms", (t_end - t_output_start) * portTICK_PERIOD_MS);
    ESP_LOGI(TAG, "  TOTAL:       %lu ms", (t_end - t_start) * portTICK_PERIOD_MS);

    result->class_name = (result->class_index < num_classes) ? class_names[result->class_index] : "Unknown";

    return true;
}

int classifier_run_all(const uint8_t* input_rgb888, classification_result_t* results, int max_results) {
    return 0; 
}

void classifier_deinit(void) {
    if (tensor_arena) {
        heap_caps_free(tensor_arena);  // heap_caps_free funktioniert auch für aligned alloc
        tensor_arena = nullptr;
    }
}