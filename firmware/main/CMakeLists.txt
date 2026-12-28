idf_component_register(
    SRCS
        "main.cpp"
        "log_buffer.cpp"
        "app_config.cpp"
        "wifi_portal.cpp"
        "usb_audio.cpp"
        "mp3_stream.cpp"
        "sendspin_service.cpp"
        "shazam_client.cpp"
        "display_st7789.cpp"
        "web_ui.cpp"
    INCLUDE_DIRS
        "."
)
target_compile_features(${COMPONENT_LIB} PRIVATE cxx_std_20)
