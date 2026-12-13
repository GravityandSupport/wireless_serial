# 项目记忆

## 接收端 CDC OTA

- `receiver_ota.c/.h` 实现独立写入任务；`system_state_t` 仅新增 `ota_in_progress`。
- HID `2010/01` 无数据开始；`2010/02` 为 4 字节大端固件总长度的结束命令；
  `2010/03` 上报状态 + 2 字节大端新增额度，状态 00 READY、01 PAUSED、02 SUCCESS、03 FAILED、04 BUSY。
- 固定 4096 字节循环缓冲，PC 必须等 READY 后按额度发送 CDC，额度用尽立即停，
  整窗写完才再授权；最后不足一窗用结束命令封口，不补零。HID 结束可以先于 CDC 尾包到达。
- 写入非运行 OTA 分区，校验成功设置下次启动分区、发送 SUCCESS 后延迟 500 ms 自动重启；超额/错误或 30 秒空闲终止。
  PC 工具 `ota_write <串口号> <xxx.bin>` 自动开始、按额度通过 CDC 上传、结束并等待校验；
  使用 pyserial，部分写入续写后缀、异常不重发，HID/CDC 均在主线程；协议详见 docs/usb_hid_protocol.md。
- Python `hidapi` 绑定 `device.read(size, 0)` 是无超时读取，不能用于排空旧报告；
  OTA 开始前排空使用正数短超时（当前 1 ms），避免 PC 等回复、设备等 START 的相互等待。

## UDP 转发到 USB CDC

- CDC→UDP 使用 `receiver_udp.c` 内独立 10×64 字节环形队列，不与既有 UDP→CDC 队列共用；
  `cdc_rx` 将非 OTA 数据入队，满时丢新数据、不阻塞 USB 回调。`udp_send_task` 轮流服务两队列。
- 远端地址来自 `system_state_t.remote_ip`（点分 IPv4 字符串）和 `remote_port`（主机序端口），
  在 `receiver_udp_start` 快照到静态 `send_to`，BLE 通用配置更新后由 bit 8 事件刷新；
  协议详情见 `docs/usb_hid_protocol.md`。

- DTR 实际变化时，`on_line_state_changed` 保存 DTR/RTS 最新值后投递
  `RECEIVER_EVENT_CDC_DTR_CHANGED`（bit 5）；RTS 单独变化不触发，重复事件可合并。
- `receiver_udp.c` 使用独立接收、发送任务和 `UDP_RECEIVE_DATA_COUNT`（当前 10）槽环形缓冲。
  读写下标均严格循环递增，满时丢弃新包，不覆盖旧数据，也不等待 USB 发送。
- 发送任务使用任务通知唤醒，一次唤醒排空全部待发数据；缓冲非空时持续发送/重试，
  不等待新 UDP 包触发。USB 忙或未就绪时保留队头槽位和已入队偏移，完成后才释放槽位。
- 发送任务只创建一次；接收异常重启不清空旧缓冲，保证旧数据排在新数据前发送。
- UDP 接收任务通过根目录 task_manager 管理：Task_Create 创建，Task_RequestStop 配合
  eventfd 唤醒 select，Task_Join 确认退出后 Task_Destroy；接收函数清理 socket 后返回。
  lifecycle_lock 串行化 start/stop，Join 时释放 api_lock，避免退出清理死锁。
- receiver_udp_stop 超时保留管理上下文，后续 stop/start 再等待回收，不强制删除任务。`receiver_udp_start` 先共用停止逻辑等待旧任务退出
  （最多 1000 ms），失败不再启动；停止/重启仅涉及接收任务，发送任务与环形缓冲保留。
- CDC 发送统一调用 `receiver_usb_send_cdc(data, length, timeout_ticks, queued)`，实现位于
  `receiver_usb.c`；总超时包含锁等待，0 为非阻塞尝试，`portMAX_DELAY` 为永久等待。
  真正错误立即返回，`queued` 返回已入队字节数；UDP 使用 20 ms 有限等待并保留偏移重试，
  确保 CDC 未就绪时 CDC→UDP 方向仍能运行。

## 代码编写偏好

- 关键代码必须写清晰的中文注释，说明意图、约束和边界；功能码等协议宏逐项注明用途、方向及数据含义。
- 设计接口及公共逻辑时考虑复用性，使用语义明确的命名、共享常量和适当的公共接口，避免重复实现。
- 复用设计遵循当前需求，避免过度抽象；本项目命令分支仍按用户要求集中在任务函数内。

## 自定义 USB HID 通讯协议

- AP 不再开机启动；BLE 就绪后投递 `RECEIVER_EVENT_START_AP`（bit 6），先停再启 AP，
  成功后投递 `RECEIVER_EVENT_SEND_WIFI_CREDENTIALS`（bit 7），处理时用 `esp_wifi_get_config`
  读取当前 AP 实际配置，再调用 `send_wifi_credentials` 下发；不使用待应用的自定义值。
  自动凭据开机各生成 8 位可见 ASCII（`!`..`~`），
  与自定义值分开保存；`use_custom_wifi_credentials` 默认为 false。
- PC 新命令 `ble_ap_default 0/1`、`ble_ssid <文本>`、`ble_pass <文本>` 使用
  `0x2002/0x01`、`0x2002/0x02`、`0x2002/0x03`，只更新配置，下一次 AP 事件生效。
  SSID 1..32 字节，密码空或 8..58 字节；本地端口首次 AP 启动时随机生成四位数并复用。
- 用户要求持续记录并扩充设备与 PC 的自定义 HID 协议。
- 协议表及待明确事项以 `docs/usb_hid_protocol.md` 为准；变更相关代码时同步维护。
- 帧结构：`AA 55` + 2 字节大端功能码 + 1 字节子功能码 + 1 字节数据长度 + 数据。
  按用户报文示例，长度仅计算数据内容；原文字描述的歧义已记录在协议表中。
- 当前固定 64 字节 HID 报告，无 Report ID，最多 58 字节数据，尾部补零。
- `0x2001/0x01` 用于 BLE 扫描请求及状态；`0x2001/0x02` 在设备→PC 方向上报发现设备的 addr，
  在 PC→设备方向用于指定地址连接；`0x2001/0x03` 在设备→PC 方向上报连接结果。
  连接结果使用宏：00 成功、01 失败、02 设备不匹配将断开、03 当前连接已断开；Python 同步解析。
  `0x2002/0x01` 用于 AP 启动成功，`0x2002/0x02` 用于 Wi-Fi 设备连接及 MAC 上报。
- 扫描结果帧已更正为 `AA 55 20 01 02 N xx`，不再与扫描状态共用子功能码。
  当前固件上报的 addr 为地址类型 1 字节 + NimBLE 顺序 MAC 6 字节；其他地址编码勿擅自假设。
- 用户最新要求 HID 发送接口放在 `receive/main/receiver_usb.c`：
  `esp_err_t receiver_usb_send_hid(uint16_t function_code, uint8_t sub_function_code, uint8_t *data, uint8_t data_length)`，
  声明在对应头文件。`ESP_OK` 只表示已提交 USB 协议栈。
- 主功能码和子功能码统一在 `receiver_usb.h` 中用宏定义，按“主功能码 + 其所属子功能码”
  连续分组排列；收发代码使用这些宏。
- USB HID 接收使用 `receiver_usb.c` 中的 `hid_receive_data` 环形缓冲，数量由
  `HID_RECEIVE_DATA_COUNT` 定义（当前 6）；写入前检查 `use`，满时丢弃新报告。
  回调复制后通过任务通知唤醒 `hid_receive_task`；任务校验帧后按主功能码、子功能码
  嵌套 switch 分发。用户要求命令逻辑集中在任务分支内，暂不拆成多个处理函数。
- PC 端 `host_pc/hid_sender.py` 为交互式 HID 工具，无周期测试发送。命令为
  `ble_scan`、`ble_connect <十六进制原始地址字节>`、`help`、`quit/exit`。
  收发复用 `build_report`、`send_hid`、`parse_report`，接收分支集中在
  `handle_received_report`；HID 读写统一在主线程，后台线程仅负责控制台输入。
  地址按输入顺序原样发送，不反转、不附加类型，具体 BLE 地址编码仍待明确。

## BLE 通用配置与发送端 UART 转发

- 通用配置 UUID 尾号 `000006`，Read/Write/Indicate；接收端发现七个特征及 CCCD、
  写 `02 00` 订阅成功后才就绪。公共协议在 `common/ble_config_protocol.h`。
- 帧头 ASCII `BLE` + 功能码 1 字节 + 数据长度 1 字节 + 二进制数据。用户确认 IP、端口非 ASCII；
  `02/04` 为 4 字节网络序 IPv4，`03/04` 为 4 字节大端端口整数，`01` 波特率暂不实现。
- 发送端 STA 有 IP 且随机四位 UDP 端口 bind 成功后，先 IP 后端口，indication 确认后推进；
  端点变化或重新订阅补发。接收端写 remote_ip/remote_port，以 bit 8 事件刷新 CDC→UDP 目标。
- `transmit_uart.c/.h` 提供初始化/发送接口。app_main 先初始化 UDP 队列，再启动 UART。
  参照 IDF v5.2.1 官方 `examples/system/select`；UART1 默认 GPIO17/16、115200 8N1，
  可 menuconfig 调整；UART 和 UDP 接收均用 select，UART 关闭换行转换。
- UART→UDP 10×64、UDP→UART 10×1024 独立队列与发送任务，另各有一条在途数据；
  满时丢新数据，串口部分发送只续传后缀，超 1024 字节 UDP 整包丢弃，移除周期测试 UDP。
- receiver_udp_start/stop 用 lifecycle_lock 串行，api_lock 保护 socket 生命周期和 sendto；
  两方向轮流服务，CDC 有限等待且保留 offset，无进度让出 CPU，避免拖住另一方向或空转。
