#include "image_scaler.h"
#include <string.h>
#include "esp_log.h"
#include <math.h>

static const char *TAG = "image_scaler";

// Wir nutzen 16-Bit Fixed Point für die Koordinaten-Berechnung
#define FP_SHIFT 16

/**
 * @brief Optimierte bilineare Interpolation (Artefaktfrei)
 */
esp_err_t image_scale_bilinear(const uint8_t *src, int src_w, int src_h,
                               uint8_t *dst, int dst_w, int dst_h)
{
    if (!src || !dst || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) {
        ESP_LOGE(TAG, "Invalid parameters");
        return ESP_ERR_INVALID_ARG;
    }

    const int src_stride = src_w * 3;
    const int dst_stride = dst_w * 3;

    // Ratios vorberechnen (16-Bit Fixed Point)
    // Wir ziehen 1 ab, um sicherzustellen, dass wir im Array-Bound bleiben
    uint32_t x_ratio = ((src_w - 1) << FP_SHIFT) / dst_w;
    uint32_t y_ratio = ((src_h - 1) << FP_SHIFT) / dst_h;

    for (int y = 0; y < dst_h; y++) {
        // Y-Koordinate: Ganzzahl und Bruchteil berechnen
        uint32_t y_val = y * y_ratio;
        int y_int = y_val >> FP_SHIFT;
        
        // Wir nehmen die obersten 8 Bit des Bruchteils für die Gewichtung (0-255)
        // Das vermeidet Overflow im Accumulator bei int32
        uint32_t y_fract = (y_val >> 8) & 0xFF; 
        uint32_t y_fract_inv = 256 - y_fract;

        // Zeiger vorbereiten
        const uint8_t *row0 = src + y_int * src_stride;
        const uint8_t *row1 = src + (y_int + 1) * src_stride; // y_int ist max src_h-2 durch ratio

        uint8_t *dst_ptr = dst + y * dst_stride;

        for (int x = 0; x < dst_w; x++) {
            // X-Koordinate
            uint32_t x_val = x * x_ratio;
            int x_int = x_val >> FP_SHIFT;
            
            uint32_t x_fract = (x_val >> 8) & 0xFF;
            uint32_t x_fract_inv = 256 - x_fract;

            // Pixel-Offsets
            int x_off0 = x_int * 3;
            int x_off1 = (x_int + 1) * 3;

            // Gewichtung berechnen (Summe ist immer 256*256 = 65536)
            // Dies passt bequem in int32, wenn wir später mit uint8 Pixelwerten multiplizieren
            uint32_t w00 = x_fract_inv * y_fract_inv;
            uint32_t w10 = x_fract     * y_fract_inv;
            uint32_t w01 = x_fract_inv * y_fract;
            uint32_t w11 = x_fract     * y_fract;

            // Nachbarpixel holen
            const uint8_t *p00 = row0 + x_off0;
            const uint8_t *p10 = row0 + x_off1;
            const uint8_t *p01 = row1 + x_off0;
            const uint8_t *p11 = row1 + x_off1;

            // Bilineare Interpolation für R, G, B
            // Da die Summe der Gewichte 65536 ist, entspricht "Durch 65536 teilen" einem Shift um 16
            
            // Rot
            dst_ptr[0] = (uint8_t)((p00[0] * w00 + p10[0] * w10 + 
                                    p01[0] * w01 + p11[0] * w11) >> 16);
            
            // Grün
            dst_ptr[1] = (uint8_t)((p00[1] * w00 + p10[1] * w10 + 
                                    p01[1] * w01 + p11[1] * w11) >> 16);

            // Blau
            dst_ptr[2] = (uint8_t)((p00[2] * w00 + p10[2] * w10 + 
                                    p01[2] * w01 + p11[2] * w11) >> 16);
            
            dst_ptr += 3;
        }
    }

    return ESP_OK;
}

/**
 * @brief Schnelle Nearest-Neighbor Skalierung
 */
esp_err_t image_scale_nearest(const uint8_t *src, int src_w, int src_h,
                               uint8_t *dst, int dst_w, int dst_h)
{
    if (!src || !dst || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    const int src_stride = src_w * 3;
    const int dst_stride = dst_w * 3;

    for (int y = 0; y < dst_h; y++) {
        int src_y = y * (src_h - 1) / (dst_h - 1);
        
        const uint8_t *src_row = src + src_y * src_stride;
        uint8_t *dst_row = dst + y * dst_stride;

        for (int x = 0; x < dst_w; x++) {
            int src_x = x * (src_w - 1) / (dst_w - 1);
            
            const uint8_t *src_pixel = src_row + src_x * 3;
            
            dst_row[x * 3 + 0] = src_pixel[0];
            dst_row[x * 3 + 1] = src_pixel[1];
            dst_row[x * 3 + 2] = src_pixel[2];
        }
    }

    return ESP_OK;
}