# 项目记忆

## 发送端框架重构（2026-12-22，当前实现覆盖旧转发路径）

- 对齐接收端组织：main.c 仅初始化；BLE 广播、GAP、主机任务在 transmit_connect.c/.h；
  data_relay.cpp/.h 替代 udp_sender.c/.h，集中 UART↔UDP 队列及三个 SafeThread。
- 两端复用 receive/main/ThreadSafeBoundedQueue.h、safe_thread.cpp/.h，不复制实现。
  转发每方向队列容量 10、每条上限仍为 64/1024，满时丢新包；在途包失败持续重试，UART 仅续传后缀。
- transmit_uart.cpp 替代 .c，接收及配置应用也改用 SafeThread，配置队列容量仍为 4；
  参数范围、Mark/Space 拒绝、TX→RX 锁顺序、TX 排空与 setter 失败回滚保持原语义。
- Wi-Fi API/类型统一 transmit_wifi_* / TRANSMIT_WIFI_*，保留 CONFIG_RECEIVE_WIFI_* 配置键。
  凭据成对应用与有限重连仍由默认 Wi-Fi 事件循环串行处理，不再额外增加控制事件线程。
- BLE 配置宏提到 common/ble_config.h，receiver_def.h 包含公共头保留兼容；线协议不变。
  transmit_config.c 保留 NimBLE 线程内的 indication 状态和先 IP 后端口确认顺序。
- 当前两端实际源码为裸 UDP，本次不恢复 KCP；下文旧 KCP 迁移记录不代表当前实现。
  Wi-Fi 断开时中继撤销端口并关闭 socket，重连复用端口或冲突重选，两个队列及在途包保留。
  BLE 断连仍按既有发送端行为重启，不能把该重启等同于普通 Wi-Fi socket 重建。
- tests/run_transmit_relay_test.py 使用完整中继源码、真实队列/SafeThread 与回环 UDP 验证转发；
  tests/run_uart_config_test.py 已适配 C++ UART 和真实参数队列。主机测试不替代 ESP-IDF 与硬件验证。
- 当前 run_ota_test.py 在 state_is_ota() 断言处失败，原始 HEAD 临时副本已复现相同问题；
  属于既有 OTA 代码/测试不一致，本次发送端重构不修改 OTA。

## 公共 CDC OTA（2026-12-22，覆盖旧额度协议）

- ota.cpp/.h 替代 receiver_ota.c/.h，按用户伪代码实现；ota_start() 无参数，接收线程直接调用 HID 接收确认接口，
  不再采用确认回调注册或独立 active 变量。ota_is_active() 直接查询两个 SafeThread 的 isRunning()。
- OTA 两条文件作用域静态队列：CDC 接收队列长度 1，待写入队列长度 30，不使用智能指针。
  不使用 lifecycle_mutex、ready_mutex、ready_condition、prepared；开始/结束由控制线程串行调用。
- ota_start 先拒绝运行中的会话，再关闭队列、等待旧线程退出并清理旧句柄和残留数据，reopen 后复用静态队列。
  同步准备非运行分区，失败返回错误；成功启动写入及接收线程，HID 开始分支在准备回复前持系统锁设置 ota_in_progress=true。
- cdc_rx 通过 ota_is_active() 分流到 ota_push 或 data_relay_cdc_push，不获取系统状态锁。
  ota_push 非阻塞复制到接收队列；空指针、非法长度或队列满/关闭返回 false，不覆盖、不回退中继。
  接收线程无限阻塞 push 到写入队列，成功后直接回复单字节 00，HID 忙时最多重试 30 秒。
- ota_abort() 关闭两个队列、stop(false) 请求两线程退出，清除系统 OTA 标志，不等待线程结束。
  写入线程在当前 Flash 调用结束后释放句柄，防止跨线程提前 abort；错误时停止写入，残留数据在下次开始时清理。
  不设置 session_result、handle_open 或独立 active 变量，不传递中断错误码；interrupt_ota() 无参数。
  长度越界、写入失败或确认超时直接中断，以已有系统 OTA 标志区分正常结束和错误停止。
- ota_finish 正常结束先等待接收线程排空，再等待写入线程排空，两个等待均无超时；
  校验实际写入长度，调用 esp_ota_end/esp_ota_set_boot_partition，返回结果并清除系统 OTA 标志，不自动重启。
  finish 在线程均不运行时直接返回状态错误，由下一次 start 等待旧线程回收。
  正常停止须同时满足停止请求和队列为空；错误中断不继续排空写入。长度错误直接返回，不允许被 end 的结果覆盖。
- HID 2010/01 无数据开始，2010/02 为 4 字节大端总长度，均不变。
  2010/03 的逐包回复改为单字节：AA 55 20 10 03 01 00 表示成功、可发下一包，
  AA 55 20 10 03 01 01 表示未接收、须原样重发当前包；拒收且未入队时才发送 01。
  设备准备完成回复 AA 55 20 10 01 00，OTA 完成回复 AA 55 20 10 05 00，均无数据。
  Python 保留旧 2010/03 五字节会话状态解析兼容，新固件以 01/05 空数据回复为准。
- 新增设备→PC 2010/04 空数据失败报告：AA 55 20 10 04 00，由 interrupt_ota 内提交一次，不阻塞等 HID。
  cdc_queue.timed_pop(packet, 20) 连续超时 500 次（约 10 秒）触发中断，成功取包清零；正常停止/关闭不计超时。
  Python 在任一 OTA 等待阶段收到 2010/04 都停止上传，不能当作单包 01 重发。
- Python 等 READY 后每次 write 最多 64 字节，收到 00 才前进，收到 01 只重发同一包；尾包不补零且确认后才结束。
  每包最多等待 45 秒，重发不延长期限；超时不重发，串口短写或异常停止，不续写未知结果的数据。
- data_relay.cpp 的 HID OTA 分支已接入 ota_start/ota_finish：开始必须空数据，成功发布系统 OTA 标志后回复 2010/01；
  结束必须四字节大端总长度，成功回复 2010/05；失败或参数长度不符回复 2010/04，回复均无数据。
  普通 CDC 收发仍在 data_relay_udp_init 初始化，data_relay_init 只初始化 HID 和事件线程。
- tests/run_ota_test.py 编译真实 OTA/队列/SafeThread 和 C USB 回调，验证两级队列、正常排空、非阻塞中断、句柄释放和重启等待；
  host_pc/test_hid_sender.py 验证主机协议。Python hidapi 排空仍使用正数 1 ms，不能用无限等待的 read(size, 0)。
- 完整线协议与当前接入边界以 docs/usb_hid_protocol.md 为准。

## 接收端 CDC 与 UDP 双向转发

- receiver_udp.c 使用两个独立 QueueHandle_t 队列：cdc_to_udp_queue 为 10×64 字节，
  udp_to_cdc_queue 为 10×1024 字节；每个方向另有一条由发送任务持有的在途数据。
  不再使用手工环形缓冲、use 标记、读写下标或用于数据发布的自旋锁。
- receiver_udp_init() 在 app_main 的 system_state_init 后、USB/BLE/网络事件生产者前调用，
  一次创建两个队列和常驻发送任务；失败时回收本轮临时资源，不发布半初始化句柄。
- cdc_rx 将非 OTA 数据用 xQueueSend(..., 0) 入 CDC→UDP 队列；UDP 接收任务同样
  零等待入 UDP→CDC 队列。队列满时丢新数据，不覆盖旧数据，不阻塞 USB/UDP 接收。
- cdc_to_udp_task、udp_to_cdc_task 分别用 xQueueReceive(..., portMAX_DELAY) 等待数据，
  各自发送，不再用任务通知或同一任务轮询两个方向。取出的在途数据成功处理后才取下一条，
  网络/USB 未就绪或出错时保留数据并延时重试，无需新包唤醒，两个方向互不等待。
- 远端地址来自 system_state_t.remote_ip（点分 IPv4）和 remote_port（主机序），
  receiver_udp_start 快照到静态 send_to，BLE 通用配置更新后由 bit 8 事件刷新。
  CDC→UDP 每次重试在 api_lock 内读取最新目标并执行非阻塞 sendto，避免 fd 被关闭复用。
- UDP 接收保持 select + eventfd，通过 task_manager 的 Task_Create、Task_RequestStop、
  Task_Join、Task_Destroy 管理；清理 socket 后返回，不能强制删除。
  lifecycle_lock 串行化 start/stop，Join 期间释放 api_lock，避免退出清理死锁。
- receiver_udp_stop 超时保留管理上下文，后续 stop/start 继续等待回收；start 最多等待旧任务
  1000 ms，失败不再启动。停止/重启仅涉及 UDP 接收任务及 socket，不删除/重置两个队列，
  不停止发送任务，也不丢弃发送任务中的在途数据。
- UDP→CDC 统一调用 receiver_usb_send_cdc，单次等待 20 ms，以 queued 累加偏移，只续传后缀。
  全部入队但 flush 尚未成功时，以零长度继续 flush，完成前不取下一包，避免重复入队。
  底层接口的总超时含锁等待；0 为非阻塞尝试，portMAX_DELAY 为永久等待，错误立即返回。
- DTR 实际变化时，on_line_state_changed 保存 DTR/RTS 最新值后投递
  RECEIVER_EVENT_CDC_DTR_CHANGED（bit 5）；RTS 单独变化不触发，重复事件可合并。
- 主机回归测试 tests/run_receiver_udp_queue_test.py 编译真实 receiver_udp.c，检查队列满、
  按值复制/FIFO、初始化回滚、发送恢复、部分 CDC 发送/flush 和 stop/start 保留数据；
  使用受控后端，不替代硬件上的 RTOS 并发和双向压力测试。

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
  写 `02 00` 订阅成功后才就绪。协议宏统一在 `receive/main/receiver_def.h`；接收端通用配置写入在 `data_relay.cpp` 内直接组帧，声明在 `data_relay.h`。不再提供主动配置读取接口，编解码辅助函数在对应源文件内定义。
- 帧头 ASCII `BLE` + 功能码 1 字节 + 数据长度 1 字节 + 二进制数据。用户确认 IP、端口非 ASCII；
  `02/04` 为 4 字节网络序 IPv4，`03/04` 为 4 字节大端端口整数；`01/07` 为接收端下发串口参数：4 字节大端波特率、数据位/停止位/校验位各 1 字节。`receiver_send_uart_config()` 在 data_relay.cpp 内持锁快照 system_state_t 后解锁发送，状态默认 115200/8N1；停止位采用 USB CDC 0=1位、1=1.5位、2=2位，校验位 0=无、1=奇、2=偶、3=Mark、4=Space，CDC 参数实际变化时保存状态并投递发送事件，事件线程发送；BLE 订阅成功时补发最新配置。发送端解析后零等待入4条配置队列，专用任务按TX→RX加锁、等待TX排空后用字段setter配置UART，失败回滚；Mark/Space返回不支持，ATT确认只表示入队，应用结果看日志。
- 发送端 STA 有 IP 且随机四位 UDP 端口 bind 成功后，先 IP 后端口，indication 确认后推进；
  端点变化或重新订阅补发。接收端写 remote_ip/remote_port，以 bit 8 事件刷新 CDC→UDP 目标。
- `transmit_uart.c/.h` 提供初始化/发送接口。app_main 先初始化 UDP 队列，再启动 UART。
  参照 IDF v5.2.1 官方 `examples/system/select`；UART1 默认 GPIO17/16、115200 8N1，
  可 menuconfig 调整；UART 和 UDP 接收均用 select，UART 关闭换行转换。
- UART→UDP 10×64、UDP→UART 10×1024 独立队列与发送任务，另各有一条在途数据；
  满时丢新数据，串口部分发送只续传后缀，超 1024 字节 UDP 整包丢弃，移除周期测试 UDP。
- receiver_udp_start/stop 用 lifecycle_lock 串行，api_lock 保护 socket 生命周期和 sendto；
  两方向使用独立 QueueHandle_t 和常驻发送任务，CDC 有限等待且保留 offset，错误延时重试；
  全部入队后仍需确认 flush 成功，避免最后一包停留在 USB 软件缓冲。


## KCP 迁移（2026-12-15，覆盖前述裸 UDP 转发细节）

- 两端使用用户的 receive/main/ikcp.c/.h 同一份源码，公共参数/适配在 common/kcp_transport.h。
  conv=0x53455231，MTU1200、单消息最大1024、消息模式、窗口32/128、nodelay(1,10,2,0)。
- 原 UDP API 名和 BLE 端点帧保留，底层变为 KCP over UDP，不兼容裸 UDP，必须同时更新两端。
  双向由实际公布监听 socket 收发，输入只接受配置的对端 IP/端口，select 10ms 周期驱动 update。
- 同一把锁串行化每端所有 KCP API、输出和 socket 关闭；输出回调不能递归加锁。
  waitsnd 限制32，send 接受后才消费下一条，输出失败由 KCP 重传，不重复提交应用数据。
- CDC/UART 发送入口满队列仍丢新数据；KCP 解码后的应用接收队列满则暂停 recv，以窗口背压。
  本次把现有三次重试后丢弃改回持续保留重试，接收端最小等待10ms避免1ms换算为0 tick忙等。
- stop/start 保留 KCP 控制块、序号、待确认及应用队列；只支持同一设备对。无会话重置握手，
  单端重启不能透明恢复，须两端一起重建会话；不能承诺跨重启或应用入队前丢弃数据的可靠性。
- tests/kcp_transport_test.c 用真实算法做双向丢包/乱序/重复/背压测试；
  receiver_udp_queue_test.c 为平台与传输适配受控测试，不能替代射频及并发硬件验证。
