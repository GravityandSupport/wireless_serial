# 合并固件：同一程序按开机角色 GPIO 电平运行接收端或发送端角色。
# 目录结构：main.c 与共享模块（system_state/nvs_config/role_detect/safe_thread 等）在本层；
# 接收端源码在 receiver/，发送端源码在 transmitter/（data_relay 符号已改名 transmit_relay_* 避免冲突）。
# 引号包含优先各自源码目录，两端同名头文件（data_relay.h 等）互不遮蔽；
# main.c 引用两端 data_relay.h 必须带子目录前缀（receiver/... 或 transmitter/...）。
set(srcs "main.c"
        "role_detect.c"
        "system_state.c"
        "nvs_config.c"
        "safe_thread.cpp"
        "receiver/data_relay.cpp"
        "receiver/receiver_scan.cpp"
        "receiver/receiver_connect.c"
        "receiver/receiver_send.cpp"
        "receiver/receiver_events.cpp"
        "receiver/receiver_usb.c"
        "receiver/ota.cpp"
        "receiver/wifi_ap.c"
        "transmitter/transmit_connect.c"
        "transmitter/gatt_svr.c"
        "transmitter/wifi_station.c"
        "transmitter/data_relay.cpp"
        "transmitter/transmit_uart.cpp"
        "transmitter/transmit_config.cpp"
        )

idf_component_register(SRCS "${srcs}"
                       INCLUDE_DIRS "." "receiver" "transmitter"
                       )
