# Platform-neutral iAP2 core (also built on the host by test/host).
idf_component_register(
    SRCS "iap2_port.c" "iap2_csm.c" "iap2_link.c" "iap2_identification.c" "iap2_mfi.c" "iap2_nmea.c" "iap2_session.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_timer mbedtls
)
