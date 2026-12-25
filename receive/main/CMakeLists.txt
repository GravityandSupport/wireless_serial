set(srcs "main.c" 
        "wifi_ap.c" 
        "system_state.c"
        "nvs_config.c"
        "receiver_scan.cpp" 
        "receiver_connect.c" 
        "receiver_send.cpp"
        "receiver_events.cpp"
        "receiver_usb.c" 
        "ota.cpp"
        "safe_thread.cpp" 
        "data_relay.cpp"
        )

idf_component_register(SRCS "${srcs}"
                       INCLUDE_DIRS ".")
