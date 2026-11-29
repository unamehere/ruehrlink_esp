idf_component_register(SRCS "api.c" "auth.c" "tls_cert.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES esp_http_server esp_https_server mbedtls esp_driver_gpio esp_timer esp_app_format nvs_flash
                                     appliance net storage recipes led factory sequencer update diag app_update lwip)
