# 合并固件：同一程序按开机角色 GPIO 电平运行接收端或发送端角色。
# 接收端源码保持原名；发送端 data_relay 符号已改名为 transmit_relay_* 避免冲突。
# transmit/main 的 system_state.c（已并入接收端实现）与 main.c（已合并进本目录）不参与编译。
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
        "role_detect.c"
        "../transmit/main/transmit_connect.c"
        "../transmit/main/gatt_svr.c"
        "../transmit/main/wifi_station.c"
        "../transmit/main/data_relay.cpp"
        "../transmit/main/transmit_uart.cpp"
        "../transmit/main/transmit_config.cpp"
        )

# 追加 transmit/main 到头文件搜索路径，使合并后的 main.c 能包含发送端模块头文件；
# 引号包含优先各自源码目录，两端同名头文件（data_relay.h 等）互不遮蔽。
idf_component_register(SRCS "${srcs}"
                       INCLUDE_DIRS "." "../transmit/main"
                       )
