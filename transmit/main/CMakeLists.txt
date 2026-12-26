# 两端复用同一份线程与有界队列实现，不复制公共基础设施。
set(srcs "main.c"
         "system_state.c"
         "transmit_connect.c"
         "gatt_svr.c"
         "wifi_station.c"
         "data_relay.cpp"
         "transmit_uart.cpp"
         "transmit_config.cpp"
         "../../receive/main/safe_thread.cpp")

idf_component_register(SRCS "${srcs}"
                       INCLUDE_DIRS ".")
