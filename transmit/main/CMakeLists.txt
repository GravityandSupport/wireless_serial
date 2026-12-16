# 编译应用初始化与 GATT 服务实现，头文件从当前目录查找。
set(srcs "main.c"
         "gatt_svr.c"
         "wifi_station.c"
         "udp_sender.c"
         "../../receive/main/ikcp.c"
         "transmit_uart.c"
         "transmit_config.c")

idf_component_register(SRCS "${srcs}"
                       INCLUDE_DIRS ".")
