set(srcs "main.c" 
        "wifi_ap.c" 
        "system_state.c" 
        "receiver_scan.cpp" 
        "receiver_connect.c" 
        "receiver_config.c" 
        "receiver_send.cpp"
        "receiver_events.c" 
        "ikcp.c" 
        "receiver_usb.c" 
        "receiver_ota.c" 
        "task_manager.c" 
        "safe_thread.cpp" 
        "data_relay.cpp"
        )

idf_component_register(SRCS "${srcs}"
                       INCLUDE_DIRS ".")
