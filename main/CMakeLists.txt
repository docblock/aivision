idf_component_register(
    SRCS
        camera_dsi_main.c
        webserver.c
        image_classifier.cc
        image_preprocessing.c
        image_scaler.c
        model.cc
    INCLUDE_DIRS
        "."
    REQUIRES
        esp_mm
        esp_driver_isp
        esp_driver_cam
        esp_driver_i2c
        sensor_init
        esp_driver_jpeg
        esp_wifi
        esp_netif
        nvs_flash
        esp_event
        esp_http_server
        esp_driver_ppa
        mqtt
)

# ESP-NN Aktivierung (nach dem Register)
target_compile_definitions(${COMPONENT_LIB} PUBLIC ESP_NN)
target_compile_definitions(${COMPONENT_LIB} PUBLIC CONFIG_TFLITE_MICRO_ESP_NN)