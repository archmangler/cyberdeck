# The portable DeckOS core and apps are compiled straight from the repo.
set(DECK ${CMAKE_CURRENT_LIST_DIR}/../../..)

idf_component_register(
    SRCS
        port_k10.c k10_io.c k10_screen.c
        apps_k10.c app_camera.c app_listen.c app_wifi.c
        k10_audio.c k10_voice.c k10_link.c k10_net_tools.c k10_gateway.c k10_sensors.c k10_sentry.c
        app_vision.c k10_vision.cpp k10_speech.c k10_power.c
        ${DECK}/core/src/deck_event.c ${DECK}/core/src/deck_app.c
        ${DECK}/core/src/deck_console.c ${DECK}/core/src/deck_shell.c
        ${DECK}/core/src/deck_telemetry.c ${DECK}/core/src/deck_main.c
        ${DECK}/core/src/deck_link.c ${DECK}/core/src/deck_intent.c ${DECK}/core/src/deck_time.c
        ${DECK}/core/src/deck_log.c ${DECK}/core/src/deck_crypto.c ${DECK}/core/src/deck_panel.c
        ${DECK}/core/src/deck_power.c
        ${DECK}/apps/launcher.c
        ${DECK}/apps/sysinfo.c ${DECK}/apps/ledlab.c
    INCLUDE_DIRS . ${DECK}/core/include
    EMBED_FILES voice/clips.bin
    REQUIRES esp_driver_i2c esp_driver_rmt esp_driver_spi esp_lcd
             esp_driver_usb_serial_jtag esp_timer esp_hw_support
             esp_driver_i2s esp_driver_uart esp_driver_gpio esp32-camera esp_wifi esp_netif esp_event nvs_flash lwip esp-sr esp_http_server mbedtls
             esp_driver_tsens esp-dl pedestrian_detect human_face_detect cat_detect dog_detect
)

# Internal RAM is tight on the K10: keep a short operations log.
target_compile_definitions(${COMPONENT_LIB} PRIVATE DECK_LOG_LEN=32u)
