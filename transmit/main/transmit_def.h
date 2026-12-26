#ifndef TRANSMIT_DEF_H
#define TRANSMIT_DEF_H

/* 独立事件编号，不能按位或组合；STA 已接入业务，其余事件暂留分支。 */
#define TRANSMIT_EVENT_SEND_ENDPOINT        1U /* 发送端→接收端：发送本机 UDP IP 和端口。 */
#define TRANSMIT_EVENT_UART_CONFIG_RECEIVED 2U /* 接收端→发送端：收到串口参数配置。 */
#define TRANSMIT_EVENT_START_UDP            3U /* 发送端内部：启动或更新 UDP 端点。 */

#define TRANSMIT_EVENT_WIFI_STA             4U /* BLE 密码写入→事件线程：快照凭据并连接 STA。 */

#endif
