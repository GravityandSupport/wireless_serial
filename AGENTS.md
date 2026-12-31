# 项目记忆

## 发送端 indication 同步等待（覆盖下文旧 callout 上报状态机）

- transmit_config.c 保留文件名，CMake 按 C++ 编译以复用 receive/main/KeyWaitQueue.h，对外仍为 C 接口。
- transmit_ble_send_data(handle, data, length) 由普通任务调用，串行提交 indication 后按键独占 pop，
  本次结果等待 300 ms；NOTIFY_TX 的 0 状态不是确认，EDONE push 成功，其余非零终态 push 失败。
  断连也唤醒失败；超时不取消底层发送，迟到终态/断连前保留 pending、拒绝新提交以防串单。
- 删除 transmit_config_send_endpoint 和旧 callout/phase 状态机；data_relay 的 endpoint 事件直接
  组帧并调用通用发送函数，IP 确认成功才发送端口，均成功后投递 START_UDP。
  不能从 NimBLE 主机任务/回调调用同步发送函数；失败返回调用者，不额外自动重发。
- tests/run_transmit_endpoint_test.py 使用真实等待队列，验证终态、超时/迟到结果、断连与 IP/端口顺序。

## 发送端 endpoint 与 UDP 事件（2026-12-26，覆盖下文旧端点生命周期）

- TRANSMIT_EVENT_SEND_ENDPOINT 首次随机选择四位 local_port，重复事件复用；不把端口写入 local_ip。
  transmit_config_send_endpoint 切回 NimBLE 主机队列，保留 IP→端口逐帧 indication/确认顺序，
  两帧确认后投递 TRANSMIT_EVENT_START_UDP；订阅/网络就绪仍由现有 callout 检查并触发业务事件。
- GATT 远端端口分支校验并保存 remote_port，解锁后只投递 START_UDP，不直接启停 socket。
- START_UDP 的 socket 仅为处理函数内静态变量；先请求并等待两个旧 I/O 线程退出，再关闭旧 fd，
  创建非阻塞 UDP、绑定已上报的 local_port，按值把 fd 和目标 sockaddr 传入两个新线程。
  无全局 socket/目标变量；绑定冲突显式报错，不静默换端口。参数未齐/断网时不启动 I/O。
- 两方向业务队列保留，UART→UDP 在途包跨线程重建保留；UDP→UART 发送线程常驻。
  local_port 现在表示预选/上报的端口，不表示已经绑定；Wi-Fi 流程本次未改。
- tests/run_transmit_endpoint_test.py 覆盖 BLE 确认及 GATT 端口事件；
  tests/run_transmit_event_state_test.py 用真实线程和回环 UDP 覆盖重建、在途包及绑定失败。

## 发送端框架重构（2026-12-22，当前实现覆盖旧转发路径）

- 对齐接收端组织：main.c 仅初始化；BLE 广播、GAP、主机任务在 transmit_connect.c/.h；
  data_relay.cpp/.h 替代 udp_sender.c/.h，集中 UART↔UDP 队列及三个 SafeThread。
- 两端复用 receive/main/ThreadSafeBoundedQueue.h、safe_thread.cpp/.h，不复制实现。
  转发每方向队列容量 10、每条上限仍为 64/1024，满时丢新包；在途包失败持续重试，UART 仅续传后缀。
- transmit_uart.cpp 替代 .c，接收及配置应用也改用 SafeThread，配置队列容量仍为 4；
  参数范围、Mark/Space 拒绝、TX→RX 锁顺序、TX 排空与 setter 失败回滚保持原语义。
- Wi-Fi STA 于 2026-12-26 按伪代码重构：凭据统一放在发送端 system_state_t.ssid/pass，
  BLE 的 SSID/密码分支直接校验并保存，不增加凭据处理函数；密码写入后投递 TRANSMIT_EVENT_WIFI_STA。
  app_main 调用 transmit_wifi_init 初始化并启动驱动，不连接；事件线程快照凭据后调用
  transmit_wifi_start(ssid, pass)，仅 disconnect/set_config/connect，不调用 esp_wifi_start/stop。
  删除私有凭据、存取/状态查询接口及自定义 ESP Wi-Fi 事件。
  默认 Wi-Fi/IP 事件更新全局 wifi_connected/wifi_has_ip/local_ip，保留有限重连；状态和重试计数使用系统状态锁，
  保留 CONFIG_RECEIVE_WIFI_* 配置键。中继等到有 IP 才创建 socket；UDP 只维护 local_port。
- BLE 配置宏位于 wireless_serial/main/ble_config.h（原 common/ble_config.h 已并入工程），receiver_def.h 包含该头；线协议不变。
  transmit_config.c 保留 NimBLE 线程内的 indication 状态和先 IP 后端口确认顺序。
- 当前两端实际源码为裸 UDP，本次不恢复 KCP；下文旧 KCP 迁移记录不代表当前实现。
  Wi-Fi 断开时中继撤销端口并关闭 socket，重连复用端口或冲突重选，两个队列及在途包保留。
  BLE 断连仍按既有发送端行为重启，不能把该重启等同于普通 Wi-Fi socket 重建。
- tests/run_transmit_relay_test.py 使用完整中继源码、真实队列/SafeThread 与回环 UDP 验证转发；
  tests/run_uart_config_test.py 已适配 C++ UART 和真实参数队列。主机测试不替代 ESP-IDF 与硬件验证。
- 发送端重构时发现的 OTA 测试状态发布不一致，已在后续 2048 字节 OTA 改造中按真实 HID 调用顺序更新测试。

## 公共 CDC OTA（2048 字节逐块确认，覆盖旧逐包确认）

- OTA 为两端共性功能：ota.cpp/.h 位于 wireless_serial/main/ 顶层；RECEIVER_HID_FUNC_OTA
  分支抽为顶层 hid_ota_handler.cpp 的 hid_ota_handle(sub, data, length)，两端 hid_receive_task
  收到 2010 主功能码时统一调用，内部完成 START/BLOCK_END/FINISH 处理、HID 回复及完成重启。
  发送端也初始化 USB CDC/HID 仅用于 OTA 通道；hid_ota_handler 只依赖 ota.h/usb_device.h/system_state。
- ota.cpp/.h 只保留 write_queue（当前容量 50）和写入 SafeThread；删除 cdc_queue、cdc_receive_task。
  CDC 回调调用 C 接口 ota_push，数据追加到一个静态 std::vector<uint8_t>，互斥保护，容量上限 2048；
  不按 USB 64 字节分包回复，超额标记整块无效，封口时统一拒收。
- PC 每次 CDC write 最多 2048 字节，然后发 2010/05，携带 2 字节大端本次块长度（1..2048）。
  满块 AA 55 20 10 05 02 08 00，123 字节尾块 AA 55 20 10 05 02 00 7B，不补零。
- HID 分支调用 ota_commit_block(length)，最多等待尾部 CDC 回调 100 ms，再校验声明长度并零等待复制进 write_queue。
  成功回复 AA 55 20 10 03 01 00，失败清空接收块并回复 AA 55 20 10 03 01 01；主机重发整个原块及封口。
  成功块不能再次入队；确认丢失时 PC 超时停止，不通过超时重发未知结果的数据。
- 2010/01 开始、2010/02 的 4 字节大端总长度不变。2010/05 按方向区分：
  PC→设备为有长度的块封口，设备→PC 仍为空数据整份 OTA 完成；2010/04 空数据为失败。
- ota_start 同步准备分区；控制线程在准备成功后发布 ota_in_progress=true 并回复 READY。
  ota_is_active 查询写入线程，不新增 active 状态；开始/结束由 HID 控制线程串行处理。
  正常 finish 排空已确认写队列，检查没有未封口数据及总长，校验镜像并设置启动分区。
  当前 HID 结束分支回复成功后延迟 3 秒自动重启。
- ota_abort 关闭写队列、stop(false) 请求退出，清除系统标志；当前 Flash 调用返回后写入线程回收句柄。
  空闲超时由写入线程检查：队列空且最近 CDC 接收超过约 10 秒则中断，上报 2010/04。
- HID 端点保持 10 ms 轮询；Python 进度每 150 ms 最多刷新一次，每块等待最多 45 秒，01 重试不延长期限。
  hidapi 排空仍用正数 1 ms；短写或异常停止，不续写未知前缀。
- tests/run_ota_test.py 验证真实 OTA/队列/SafeThread/C USB 回调的块封口、尾块、队列满重发、排空及回收；
  host_pc/test_hid_sender.py 验证主机线协议。测试按真实 HID START 分支在准备后发布系统 OTA 标志。
  完整协议与接入边界以 docs/usb_hid_protocol.md 为准，主机测试不替代硬件联调。

## 接收端中继 I/O 栈预算

- 当前 receiver_relay_udp_init 在创建 UDP 接收、CDC 接收和 CDC 发送线程时，将各线程栈下限设为 6144 字节，
  保留调用方已有更大栈、优先级及亲和性；创建后恢复调用方 pthread 配置，不改全局默认值。
- 三个 ESP-IDF 原生任务名分别为 receiver_udp、receiver_cdc_rx、receiver_cdc_tx，
  与 SafeThread 逻辑名区分；配置中途失败先停止已启动线程，再关闭共用 socket。
- UDP 1024 字节接收区改为线程内一次分配的 vector，不长期占用线程栈。
  tests/run_receiver_thread_config_test.py 检查栈和任务名配置、保留更大预算、恢复及失败回收；
  不代表硬件栈峰值已测量，新增 printf 后仍须硬件压力测试。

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
- PC 命令 `ble_ap_default 0/1` 用 `0x2002/0x01`；`ble_wifi <ssid> <pass>` 先校验两项，
  再按 `0x2002/0x02`、`0x2002/0x03` 依次发送 SSID、密码。旧 ble_ssid/ble_pass 已移除；
  含空格使用引号，空密码用双引号空字符串，# 和反斜杠保留原字符。三个配置子命令保存后解锁投递 RECEIVER_EVENT_WIFI_AP：模式仅变化时投递，SSID 保持有效更新即投递，密码仅自定义模式投递；自动模式仍保存密码。事件线程重启 AP，无效参数不投递。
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
- USB 发送接口已上移为顶层共享模块（2026-12-31，覆盖旧 receiver_usb.c 路径记录）：
  `wireless_serial/main/usb_device.c/.h`，函数为
  `bool usb_device_send_hid(uint16_t function_code, uint8_t sub_function_code, uint8_t *data, uint8_t data_length)`
  及 `usb_device_ota_pack_status_report`；true 只表示已提交 USB 协议栈。
  两端 main.c 均调用 `usb_device_init()`；它在 role_detect_init 之后读取 device_role：
  产品名/序列号字符串按角色区分（Receiver/Transmitter），CDC 线路事件回调仅接收端注册
  （发送端 UART 参数以 BLE 下发为准，DTR/RTS 无业务用途）；接口组合两端均为 CDC+HID，
  发送端 CDC 仍承载 OTA 固件字节，任何一端都不能省略 CDC 或 HID。
  `RECEIVER_HID_*` 协议宏保留原名，现集中在 usb_device.h（BLE 功能码仍在 receiver_def.h）。
- 主功能码和子功能码统一在 `usb_device.h`/`receiver_def.h` 中用宏定义，按“主功能码 + 其所属子功能码”
  连续分组排列；收发代码使用这些宏。
- USB HID 回调在顶层 usb_device.c 内按角色分发（原 usb_bridge.cpp 已并入删除）：
  接收端 receiver_relay_hid_push、发送端
  transmit_relay_hid_push 复制报告入各自 HID 队列（当前容量 10，满时丢新报告）。
  usb_device.c 不维护环形 HID 缓冲或 hid_receive_task，也不再直接调用角色中继之外的逻辑；
  CDC 非 OTA 数据、DTR/RTS 快照、欢迎图案及串口参数事件同样在 usb_device.c 内按角色处理，
  发送端 CDC 仅 OTA 用途，非 OTA 数据丢弃、忽略 PC 侧 line coding（UART 参数以 BLE 下发为准）。
  两端 hid_receive_task 框架一致（校验 AA 55 帧头、功能码和有效数据长度后按主/子功能码分发）；
  接收端处理 BLE、Wi-Fi 配置，OTA 分支两端统一调 hid_ota_handle；发送端仅 OTA case。
  接收端 receiver_relay_init 与发送端 transmit_relay_init 均在 USB 初始化前启动 HID 消费线程。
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

- 两端使用用户的 receive/main/ikcp.c/.h 同一份源码，公共参数/适配原在 common/kcp_transport.h（该文件已随 common/ 目录删除，仅历史记录）。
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
