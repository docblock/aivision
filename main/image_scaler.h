#ifndef IMAGE_SCALER_H
#define IMAGE_SCALER_H

#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Bilineare Interpolation für RGB888 Bilder
 * 
 * @param src       Quellbild (RGB888)
 * @param src_w     Breite des Quellbilds
 * @param src_h     Höhe des Quellbilds
 * @param dst       Zielbild (RGB888, muss vorab allokiert sein)
 * @param dst_w     Gewünschte Breite
 * @param dst_h     Gewünschte Höhe
 * @return esp_err_t ESP_OK bei Erfolg
 */
esp_err_t image_scale_bilinear(const uint8_t *src, int src_w, int src_h,
                                uint8_t *dst, int dst_w, int dst_h);

/**
 * @brief Schnelle Nearest-Neighbor Skalierung (für Preview/Debug)
 */
esp_err_t image_scale_nearest(const uint8_t *src, int src_w, int src_h,
                               uint8_t *dst, int dst_w, int dst_h);

#ifdef __cplusplus
}
#endif

#endif // IMAGE_SCALER_H