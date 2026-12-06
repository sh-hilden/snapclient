idf_component_register(SRCS "main.c" "connection_handler.c" "link_watchdog.c" "panic_record.c"
                       INCLUDE_DIRS "."

                       PRIV_REQUIRES esp_timer esp_wifi nvs_flash audio_board audio_hal audio_sal net_functions opus flac ota_server
                       				 ui_http_server network_interface custom_board settings_manager tas5805m_settings udp_logger
                       				 app_update esp_app_format lwip
                       )

set_source_files_properties(main.c PROPERTIES COMPILE_FLAGS -Wno-implicit-fallthrough)

# multiroom: Absturz-Aufzeichnung (main/panic_record.c) haengt sich vor den
# Panic-Handler von ESP-IDF und rettet Grund/Adresse/Task ueber den Neustart.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
