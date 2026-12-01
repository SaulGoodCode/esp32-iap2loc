set(embed_files "www/index.html")
set(have_identity 0)
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/identity.pk8" AND EXISTS "${CMAKE_CURRENT_LIST_DIR}/certificate.p7b")
    list(APPEND embed_files "identity.pk8" "certificate.p7b")
    set(have_identity 1)
    message(STATUS "iap2loc: embedding MFi identity from main/identity.pk8 + main/certificate.p7b")
else()
    message(STATUS "iap2loc: no MFi identity in main/ (identity.pk8 + certificate.p7b); authentication will be skipped")
endif()

idf_component_register(
    SRCS "main.c" "bt_transport.c" "net_ui.c"
    INCLUDE_DIRS "."
    EMBED_FILES ${embed_files}
    PRIV_REQUIRES iap2 bt nvs_flash esp_timer esp_hw_support vfs
                  esp_wifi esp_netif esp_event esp_http_server json
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE IAP2_HAVE_IDENTITY=${have_identity})
