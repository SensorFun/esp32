idf_component_register(
    SRCS "telegram.cpp"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_http_client esp_hw_support log mbedtls
)
