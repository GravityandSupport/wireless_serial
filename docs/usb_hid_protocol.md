# 设备与 PC 自定义 USB HID 通讯协议

本表记录用户于 2026-12-05 提供的协议，后续新增功能在此追加。
主机指 PC，设备指接收端。所有报文字节以十六进制表示。

## 帧结构

| 偏移 | 字段 | 长度 | 约定 |
| --- | --- | --- | --- |
| 0 | 帧头 | 2 字节 | 固定 `AA 55` |
| 2 | 功能码 | 2 字节 | 高字节在前，例如 `20 01` 表示 `0x2001` |
| 4 | 子功能码 | 1 字节 | 见功能表 |
| 5 | 数据长度 | 1 字节 | 数据内容 N 的字节数 |
| 6 | 数据内容 | N 字节 | 按功能定义 |

有效协议帧长为 `6 + N`。用户原说明为“剩下的数据长度，不包含帧头和长度字节”，
但给出的无数据报文长度为 `00`、单字节状态报文长度为 `01`；本实现按示例采用
“长度仅计算数据内容”的解释，功能码和子功能码不计入长度。

当前 USB HID 描述符采用固定 64 字节 Input/Output 报告，无 Report ID。
每个报告容纳一帧，`0 <= N <= 58`；有效帧后的字节补 `00`，补零不计入长度。
当前发送接口不分包，超过 58 字节直接拒绝。某些 PC HID API 要求在报告前额外
传入值为 `00` 的 Report ID 参数字节，该字节不属于本协议帧或上述 64 字节。

## 功能表

| 方向 | 功能码 | 子功能码 | 数据长度 | 数据内容 | 含义 / 报文示例 |
| --- | --- | --- | --- | --- | --- |
| 主机 → 设备 | `2001` | `01` | `00` | 无 | 启动一次蓝牙扫描：`AA 55 20 01 01 00` |
| 设备 → 主机 | `2001` | `01` | `01` | `00` | 扫描启动成功：`AA 55 20 01 01 01 00` |
| 设备 → 主机 | `2001` | `01` | `01` | `01` | 扫描完成：`AA 55 20 01 01 01 01` |
| 设备 → 主机 | `2001` | `01` | `01` | `02` | 启动失败，当前正在扫描，重复启动：`AA 55 20 01 01 01 02` |
| 设备 → 主机 | `2001` | `01` | `01` | `03` | 启动扫描失败：`AA 55 20 01 01 01 03` |
| 设备 → 主机 | `2001` | `02` | `N` | 发现设备的 addr | `AA 55 20 01 02 N xx`；成功存储设备后上报 |
| 主机 → 设备 | `2001` | `02` | `N` | 待连接设备的 addr | 请求连接指定蓝牙：`AA 55 20 01 02 N xx` |
| 设备 → 主机 | `2001` | `03` | `01` | `00` | 蓝牙连接成功：`AA 55 20 01 03 01 00` |
| 设备 → 主机 | `2001` | `03` | `01` | `01` | 蓝牙连接失败：`AA 55 20 01 03 01 01` |
| 设备 → 主机 | `2001` | `03` | `01` | `02` | 设备不匹配，将断开连接：`AA 55 20 01 03 01 02` |
| 设备 → 主机 | `2001` | `03` | `01` | `03` | 连接断开：`AA 55 20 01 03 01 03` |
| 主机 → 设备 | `2002` | `01` | `01` | `00` / `01` | `ble_ap_default 0/1`：00 使用 AP 事件中生成的随机凭据，01 使用自定义凭据：`AA 55 20 02 01 01 x` |
| 主机 → 设备 | `2002` | `02` | `N` | SSID 字节 | `ble_wifi ssid pass` 的第一帧：`AA 55 20 02 02 N xx` |
| 主机 → 设备 | `2002` | `03` | `N` | 密码字节 | `ble_wifi ssid pass` 的第二帧：`AA 55 20 02 03 N xx` |
| 设备 → 主机 | `2002` | `01` | `00` | 无 | AP 启动成功：`AA 55 20 02 01 00` |
| 设备 → 主机 | `2002` | `02` | `N` | 连入 Wi-Fi 的设备 MAC 地址 | `AA 55 20 02 02 N xx` |

## 公共 OTA：2048 字节逐块确认

HID 控制会话，CDC 发送应用固件 bin 原始字节。HID 报告仍固定 64 字节、端点轮询间隔保持 10 ms，
下表省略 HID 尾部补零。本协议替代旧 64 字节逐包确认，PC 和设备必须同时更新。

| 方向 | 功能码/子功能码 | 数据 | 说明 |
| --- | --- | --- | --- |
| PC → 设备 | 2010/01 | 无 | 开始：AA 55 20 10 01 00 |
| 设备 → PC | 2010/01 | 无 | 准备完成：AA 55 20 10 01 00 |
| PC → 设备 | 2010/05 | 2 字节大端本次块长度，1..2048 | 封口：满块 AA 55 20 10 05 02 08 00；123 字节尾块 AA 55 20 10 05 02 00 7B |
| 设备 → PC | 2010/03 | 1 字节 00 | 整块已进入 write_queue，可发送下一块：AA 55 20 10 03 01 00 |
| 设备 → PC | 2010/03 | 1 字节 01 | 整块未入队，原样重发当前整个块并再次封口：AA 55 20 10 03 01 01 |
| PC → 设备 | 2010/02 | 4 字节大端固件总长度 | 全部块已确认后结束：AA 55 20 10 02 04 xx xx xx xx |
| 设备 → PC | 2010/05 | 无 | OTA 完成：AA 55 20 10 05 00 |
| 设备 → PC | 2010/04 | 无 | OTA 失败，主机立即停止：AA 55 20 10 04 00 |

2010/05 按方向区分：PC→设备为带 2 字节长度的块封口，设备→PC 仍为空数据的整份固件完成报告。
Python 保留旧 2010/03 五字节会话状态解析，但旧版逐包上传工具与新设备不兼容。

1. PC 发 START 并等待 READY，每次 CDC write 最多 2048 字节，尾块发送实际长度，不补零。
2. 每次 write 完整返回后，PC 用 2010/05 携带本次块长度封口，然后等待 2010/03 的单字节回复。
3. 设备 cdc_rx 每次仍可读取 64 字节，ota_push 将其追加到 ota.cpp 的一个静态 vector，
   不发送 USB 分包确认；vector 使用互斥保护，最多保存 2048 字节，超额则标记整块无效。
4. HID 控制线程调用 ota_commit_block(length)，允许封口先于尾部 CDC 回调到达，最多等待 100 ms。
   长度与声明一致且未超额时，零等待复制进 write_queue；失败不入队。无论成功失败均清空接收块，
   再由 HID 分支回复 00 或 01。已入队但 HID 提交失败时不能改回 01；PC 确认超时停止，不盲目重发。
5. PC 只有收到 00 才增加进度、读取下一块；收到 01 重发原块及长度封口，不增加进度或延长 45 秒期限。
   串口短写、异常或确认超时立即停止，不续传或重发未知结果的数据。进度最多每 150 ms 刷新，末块始终显示 100%。
6. 全部块（包括尾块）确认后，PC 发 FINISH 和固件总长度。设备等待写队列排空，检查没有未封口数据、
   总长一致且镜像校验通过，设置下次启动分区，回复空数据 2010/05。当前 HID 分支随后延迟 3 秒自动重启。

### 当前实现边界

- ota.cpp/.h 位于 wireless_serial/main/ 顶层（两端共性功能）；仅保留 write_queue（当前容量 50）
  及写入 SafeThread，不再有 cdc_queue 或 cdc_receive_task。
  ota_is_active() 直接查询写入线程，未引入独立 active 标志或接收线程。
- ota_start() 同步准备非运行 OTA 分区，等待旧线程回收并清空接收 vector，复用静态写队列；
  HID 开始分支准备成功后持系统锁设置 ota_in_progress=true，再回复 READY。
- 写入线程逐个写完整块，错误中断关闭写队列并非阻塞请求停止，当前 Flash 调用结束后释放句柄。
  正常 FINISH 等待已确认块排空；长度错误不得被 end 的返回值覆盖。
- 空闲超时转移到写入线程：没有写队列数据且距离最近 CDC 接收超过约 10 秒时中断。
  中断提交一次 2010/04，Python 在所有等待阶段收到该报告都停止，不当作 01 重发。
- 没有新增块序号或会话重置握手；保留单块停等，确认丢失时停止，不通过超时重发来冒重复写入风险。
  普通 CDC/UDP 转发与原有初始化路径保持不变。
- tests/run_ota_test.py 使用真实 OTA、队列、SafeThread 和 C USB 回调，覆盖完整块/尾块、封口先到、
  长度不符/超额/队列满后重传、正常排空、非阻塞中断及句柄回收。host_pc/test_hid_sender.py
  验证封口线字节、每块封口后才等待确认、整块重发、尾块和短写停止；不替代硬件 USB/Flash 联调。

## 接收端 CDC 与 UDP 双向转发

两个方向均在 receiver_udp.c 内使用独立 FreeRTOS QueueHandle_t 队列，任务结构参照发送端
transmit/main/udp_sender.c：

- CDC→UDP：cdc_rx → cdc_to_udp_queue（10×64 字节）→ cdc_to_udp_task → sendto。
- UDP→CDC：select/recvfrom → udp_to_cdc_queue（10×1024 字节）→ udp_to_cdc_task → receiver_usb_send_cdc。

receiver_udp_init() 在 app_main 中先于 USB/BLE/网络事件生产者执行，创建两个队列和常驻
发送任务；只初始化转发资源，不启动 Wi-Fi 或 socket。初始化失败回收临时资源，成功后
队列和任务不会在接收任务重启时销毁。每个队列可等待 10 条数据，另有一条出队后由对应
发送任务独占的在途数据。生产者通过 xQueueSend(..., 0) 按值复制，满时丢新数据，
不阻塞 TinyUSB/UDP 接收，不覆盖旧数据。CDC 非 OTA 数据保持每次最多 64 字节；
单次 UDP 最多读取 1024 字节，超出部分仍由 UDP 丢弃，保持既有接收行为。

两个发送任务分别阻塞等待 xQueueReceive(..., portMAX_DELAY)，不再共用一个任务轮询，
也不需要额外任务通知唤醒。发送未完成时只持有并重试当前数据，不取下一条，不改变 FIFO
顺序。网络或 USB 未就绪时延时重试，恢复后无需新数据触发，也不会卡住另一个方向。

system_state_t.remote_ip 为点分 IPv4 文本，remote_port 为主机序 16 位端口。
receiver_udp_start() 将它们快照到 send_to；BLE 更新后由事件任务调用
receiver_udp_refresh_remote() 刷新，无需重启监听。CDC→UDP 每次重试都在 api_lock 内
读取最新目标并执行非阻塞 sendto；同一锁保护 socket 关闭，防止 fd 被关闭并复用。
目标缺失、socket 未启动或 sendto 失败时保留整包，20 ms 后重试，不拆分 UDP 报文。

UDP→CDC 每次调用 receiver_usb_send_cdc 最多等待 20 ms，按 queued 累加已入队偏移，
失败或超时后仅续发未入队后缀；全部入队但 flush 尚未成功时，以零长度调用继续 flush，
成功后才取下一条，避免重复发送或漏掉最后一次 flush。错误重试间隔 20 ms。

UDP 接收仍用 select + eventfd 和 task_manager 协作退出。start/stop 只管理接收任务及
socket，两个队列和发送任务中的在途数据均保留。stop 超时不强制删除，后续 start 会先
继续等待回收旧任务（最多 1000 ms），成功后才重新绑定，保证旧数据先于新数据发送。

主机回归测试入口为 tests/run_receiver_udp_queue_test.py，在 Visual Studio 开发者终端
运行即可。测试直接编译真实转发实现，以受控队列、socket、USB 后端验证初始化失败回滚、
满队列丢新数据、按值复制、FIFO、断网/目标更新重试、CDC 部分发送/零长度 flush 及
stop 超时后再 start 保留数据。测试不模拟实际 RTOS 调度或 USB/Wi-Fi 硬件，仍需真机双向压力测试。

## 待明确的地址约定

- 用户已更正扫描结果子功能码为 `02`、连接结果子功能码为 `03`。
  `02` 在设备→主机方向表示发现设备，在主机→设备方向表示连接请求，按方向区分。
- 当前扫描结果 addr 采用 7 字节：地址类型 1 字节 + `val[0..5]` 共 6 字节，
  MAC 使用 NimBLE 低字节在前顺序，显式序列化，不发送结构体填充。
  `data_relay.cpp` 的连接命令解析沿用此约定，要求恰好 7 字节，不反转地址。
- Wi-Fi MAC 的长度、编码及字节顺序尚未确定。

## AP 启动事件与凭据

- 取消开机启动 AP。BLE 特征发现成功后，经 `RECEIVER_EVENT_BLE_READY` 投递
  `RECEIVER_EVENT_START_AP`；其他业务任务也可显式投递该 AP 事件。
- AP 事件按当前模式取凭据快照，先停止旧 AP，再启动；配置无效时不停止原 AP。
  启动成功后投递 `RECEIVER_EVENT_SEND_WIFI_CREDENTIALS`，处理时通过
  `esp_wifi_get_config(WIFI_IF_AP, ...)` 读取当前 AP 实际 SSID/密码，再向 BLE 设备下发，
  不读取系统状态中尚未应用的自定义值。
- 默认 `use_custom_wifi_credentials=false`。自动 SSID 和密码在每次 AP 事件处理时各生成 8 字符，
  使用 ASCII `!`～`~`（0-9、a-z、A-Z、`!@#$` 等共 94 个可见非空白字符）。
  自动值由 `wifi_ap` 模块生成到局部缓冲区，不在系统状态中保存；切换模式不覆盖自定义设置。
- 三个 HID 子命令先校验并保存 RAM 配置，解锁后按条件投递 RECEIVER_EVENT_WIFI_AP：
  AP 模式仅在前后值变化时投递；SSID 有效更新时投递；密码仅在当前为自定义凭据模式时投递，
  自动模式仍保存密码但不因密码更新重启 AP。重复设置相同模式不触发重启。
  由现有事件线程按当前配置重启 AP；参数无效不投递，事件队列满记录失败但保留配置。
  暂未定义配置命令的确认回复。文本使用 UTF-8，不包含结尾 NUL，也不允许嵌入 NUL。
  SSID 为 1..32 字节；密码为空（开放 AP）或 8..58 字节，58 为当前单帧数据上限。
- 本地端口在首次 AP 启动前生成四位数 `1000..9999`；`handle_send_local_endpoint`
  按需生成并复用该值，不在每次下发时改动端口，UDP 模块保持原样。

当前接收端中继 I/O 线程由 receiver_relay_udp_init 单独配置栈预算：UDP 接收、CDC 接收、
CDC 发送各至少 6144 字节，原生任务名分别为 receiver_udp、receiver_cdc_rx、receiver_cdc_tx。
保留调用方更大的预算，创建后恢复调用方配置，不修改全局 pthread 默认值。UDP 1024 字节接收区
在线程内一次性分配到堆，不长期占用栈；配置失败会停止本轮线程后关闭 socket。
主机回归 tests/run_receiver_thread_config_test.py 验证配置及回收，不代替硬件栈余量测量。

## 接收端本机事件分发

- BLE 扫描、指定地址连接、UDP 启动和本地端点下发统一调用
  receiver_relay_event_push 入队，由 data_relay.cpp 的事件线程串行处理；
  事件编号集中定义在 receiver_def.h，不是位掩码，不能按位或组合投递。
  队列满时返回 false，由调用方记录失败；入队成功不表示业务执行成功。
- 本地端点下发直接调用 receiver_ble_send_data：先写 IPv4 文本，确认成功后再写
  端口文本，两者均不含结尾 NUL；等待 BLE 写入期间不持有系统状态锁。
- receiver_events_init 保留为空初始化接口，旧事件组、处理任务和
  receiver_events_post 接口已移除；独立的按键等待队列仍保留。
  原本无处理逻辑的远端端点刷新事件不再投递，收到远端端口后投递 UDP 启动事件。
- CDC 的 on_line_state_changed 直接保存并处理 DTR/RTS；沿用当前代码的判断：
  任一状态实际变化且 DTR 为真时，将欢迎图案复制到 CDC 发送队列，
  不包含结尾 NUL，不在 USB 回调中等待发送完成；相同状态重复通知不发送。

### BLE 接收队列

- BLE 通知/指示通过 receiver_relay_ble_push 复制入队；
  队列容量为 10，元素类型为 std::vector<uint8_t>，仅保存完整 ATT 数据，
  不附加连接句柄，单条最多 BLE_CONFIG_FRAME_MAX（260）字节。
  支持链式 mbuf，回调返回后不保留协议栈指针；空数据、超长、复制失败或队列满时返回 false。
- 描述符发现成功后仅投递写 CCCD 事件；handle_write_cccd 在 sent 为真时投递
  RECEIVER_EVENT_START_BLE_RECEIVE。启动处理函数先 stop(true)，再设置回调并 start，
  重启保留队列；线程启动前到达的数据先留在队列中。
- BLE 接收线程以 20 ms 有限等待取包，先校验至少 5 字节、BLE 帧头及精确数据长度，
  再按 received[3] 的功能码在任务 switch 分支内处理 IPv4 和端口；未知功能码忽略。
  IPv4 仍为 4 字节网络序，端口仍为 4 字节大端且限 1000..9999，协议格式不变。
  队列不携带连接来源信息，解析不再按连接句柄过滤；协议帧格式不变。

主机回归入口为 python3 tests/run_receiver_ble_queue_test.py，使用真实队列、SafeThread
及两端源文件内的协议逻辑，检查组帧、大端编解码、链式数据复制、队列满/FIFO、异步解析及线程重启。
该测试不替代固件完整编译和硬件上的 BLE 重连、并发及压力验证。

## 固件发送接口

发送接口声明位于 `wireless_serial/main/usb_device.h`，实现位于 `wireless_serial/main/usb_device.c`
（原 `receiver/receiver_usb.c` 上移为两端共用模块，原 usb_bridge.cpp 的角色分发逻辑
已并入其中）；`usb_device_init` 按开机角色选择产品名/序列号字符串及 CDC 线路事件回调，
回调内按角色分发数据去向。BLE 主功能码及其子功能码集中定义在
`wireless_serial/main/receiver/receiver_def.h`，
由 `usb_device.h` 包含以兼容现有引用；其他功能码暂保留原定义位置：

```c
bool usb_device_send_hid(uint16_t function_code, uint8_t sub_function_code,
                               uint8_t *data, uint8_t data_length);
```

`data_relay.cpp` 的 HID 队列解析按主功能码、子功能码嵌套分发：`2001/01`
要求无数据并投递扫描事件；`2001/02` 将 7 字节地址保存到 `await_ble_mac`，
解锁后投递连接事件。短帧、错误帧头、声明数据超过实际长度/58 字节及命令参数长度
不符的报告不执行业务；允许固定报告尾部补零。本次仅实现这两个分支，其他命令不新增处理。

| 返回值 | 含义 |
| --- | --- |
| `true` | 报告已提交 USB 协议栈，不代表 PC 已接收或处理 |
| `false` | 参数无效、USB HID 未就绪、IN 端点忙或报告提交失败 |

普通任务调用，不可在 ISR 中使用。接口不等待端点、不自动重试。
例如上报扫描启动成功：

```c
uint8_t status = 0x00;
bool sent = usb_device_send_hid(RECEIVER_HID_FUNC_BLE, RECEIVER_HID_SUB_BLE_SCAN, &status, 1);
```

AP 启动成功的无数据上报：

```c
bool sent = usb_device_send_hid(RECEIVER_HID_FUNC_WIFI, RECEIVER_HID_SUB_WIFI_AP_STARTED, NULL, 0);
```

功能码宏按主功能及所属子功能分组定义：

```c
#define RECEIVER_HID_FUNC_BLE 0x2001
#define RECEIVER_HID_SUB_BLE_SCAN 0x01
#define RECEIVER_HID_SUB_BLE_DEVICE_FOUND 0x02
#define RECEIVER_HID_SUB_BLE_CONNECT 0x02
#define RECEIVER_HID_SUB_BLE_CONNECT_RESULT 0x03

#define RECEIVER_HID_FUNC_WIFI 0x2002
#define RECEIVER_HID_SUB_WIFI_AP_STARTED 0x01
#define RECEIVER_HID_SUB_WIFI_DEVICE_CONNECTED 0x02
```

## 固件接收处理

USB 模块不再创建 hid_receive_task 或环形接收缓冲。tud_hid_set_report_cb 校验接口、
报告类型及 1..64 字节长度后，按设备角色分发：接收端调用
receiver_relay_hid_push、发送端调用 transmit_relay_hid_push，各自复制入本角色 HID 队列。
当前 HID 队列容量为 10，满时丢新报告，不覆盖旧报告。两端角色均在安装 USB 驱动前启动
本角色的 HID 消费线程（接收端 receiver_relay_init、发送端 transmit_relay_init），首条报告即可入队。

两端 hid_receive_task 框架一致：以有限等待取包，校验 AA 55 帧头、功能码和有效数据长度，
允许报告尾部补零，再按主功能码分发。接收端集中处理 BLE、Wi-Fi 配置及 OTA（Wi-Fi 分支持锁
更新状态并解锁后投递 AP 重启事件，不在 HID 线程启停网络）；发送端仅处理 OTA。
RECEIVER_HID_FUNC_OTA 分支两端统一调用顶层 hid_ota_handler.cpp 的 hid_ota_handle，
子功能码处理与 HID 回复都封装在该公共函数内。发送端 USB CDC/HID 仅用于 OTA 通道，
非 OTA CDC 数据在 usb_device.c 中按角色丢弃，PC 侧 line coding 变化不影响 BLE 下发的 UART 参数。

`0x2001/0x01` 扫描命令经事件唤醒独立的 SafeThread 扫描线程，手动唤醒不检查连接句柄。
扫描线程每次等待 30 秒，超时后仅在连接句柄为 `BLE_HS_CONN_HANDLE_NONE` 时自动扫描；
每次尝试扫描 2500 ms，启动结果由扫描线程使用子功能码 `01` 回复，
成功存储的设备地址使用子功能码 `02` 上报。连接请求仍为 `0x2001/0x02`，
连接请求失败回复 `03/01`，特征发现成功回复 `03/00`，不匹配回复 `03/02` 并主动断开，
当前连接的断开事件回复 `03/03`；`0x2002` 同时用于 PC 配置 AP 与设备上报，按子功能码及方向区分。

扫描结束且无 BLE 连接时，优先连接本轮发现的上次设备（地址类型及原始 MAC 均须匹配）；
历史地址读取失败或不在扫描结果中时，连接本轮首个匹配设备；结果为空则不连接。
自动连接通过现有连接事件线程执行。CCCD 订阅成功后将待连接地址保存到 NVS，启动时加载；
保存失败只记录日志，不撤销连接。上述行为不改变 HID 帧格式。

主机 Wi-Fi 配置命令统一为 ble_wifi <ssid> <pass>，先校验两项，再按上述 2002/02、2002/03
各发送一帧；旧 ble_ssid、ble_pass 已移除。SSID 为 1..32 UTF-8 字节，密码为空或 8..58 字节；
含空格使用引号，例如 ble_wifi "my ap" "Abc12 34"，空密码使用 ble_wifi my_ap ""。
# 和反斜杠作为凭据原始字符保留；选择自定义模式仍需另发 ble_ap_default 1，不隐式切换模式。
两帧不是设备端原子事务，未新增凭据确认回复。

## PC 命令工具

`host_pc/hid_sender.py` 提供交互命令 `ble_scan`、`ble_connect <addr>`、
`ble_wifi <ssid> <pass>`、`ble_ap_default 0/1`、`help`、`quit/exit`，取消原来的周期测试发送。`send_hid()` 为统一发送接口，
`parse_report()` 校验输入帧，`handle_received_report()` 按主功能码及子功能码
集中处理设备上报。输入线程等待命令，主线程串行读写 HID，等待输入时仍可接收。

当前 `ble_connect` 的 addr 参数是十六进制原始字节，例如 `01:23:45:67:89:AB`，
将按输入顺序直接发送，不反转、不附加地址类型；固件连接请求要求输入包含地址类型的 7 字节数据。
接收子功能码 `01` 按扫描状态解释，`02` 显示原始 addr，
`03` 按连接结果解释，不再根据数据长度猜测扫描状态与设备地址。
详细命令及无需硬件的测试方法见 `host_pc/README.md`。

## BLE 通用配置特征（2026-12-14）

此协议用于接收端与发送端之间的 BLE GATT 通讯，与 USB HID 帧独立。
既有服务新增 UUID `33333333-2222-2222-1111-111100000006`，支持 Read、Write Request、
Indicate。接收端作为 GATT Client 发现、读取、写入和订阅；发送端作为 GATT Server 提供特征。
CCCD 通过描述符发现取得，写入 `02 00` 订阅 indication；七个特征及订阅全部成功后才宣布 BLE 就绪。

帧结构：`42 4C 45`（ASCII 帧头 BLE）+ 功能码 1 字节 + 数据长度 1 字节 + 二进制数据。
长度只计算数据内容，一个 ATT 值为一帧，不补零、不含 NUL 终止符或校验和。
接收时严格校验长度，拒绝缺失或多余字节。用户已确认 IP 和端口均为整数，**不是 ASCII 数字**。
IPv4 使用网络顺序的四个地址字节；端口使用 4 字节无符号大端整数，沿用项目的业务整数序约定。
原示例中 IP 长度 `0F` 不再使用，二进制 IPv4 实际长度为 `04`。

| 方向 | 功能码 | 长度 | 数据含义 |
| --- | --- | --- | --- |
| 接收端→发送端 | `01` | `07` | 波特率4字节大端 + 数据位1字节（5/6/7/8）+ 停止位1字节 + 校验位1字节；停止位和校验位沿用 USB CDC 编码，见下文 |
| 发送端→接收端 | `02` | `04` | STA 实际 IPv4，四个二进制地址字节 |
| 发送端→接收端 | `03` | `04` | 发送端 UDP 监听端口，4 字节大端整数，随机值 1000..9999 |

串口参数发送接口为 `receiver_send_uart_config()`，定义在 `receive/main/data_relay.cpp`，
声明在 `data_relay.h`。函数持锁一次性读取 `system_state_t.baud_rate/data_bits/stop_bits/parity`，
解锁后通过 `receiver_config_write()` 同步发送，不在持锁期间等待 BLE 回调。
状态默认 115200、8 数据位、1 停止位、无校验。波特率为 0、数据位不在 5..8、
停止位不在 0..2 或校验位不在 0..4 时返回 false，不提交写入；其他情况返回底层 BLE 写入结果。
停止位沿用 USB CDC 编码：0=1 位、1=1.5 位、2=2 位；
校验位：0=无、1=奇、2=偶、3=Mark（固定 1）、4=Space（固定 0）。
这些协议编码不是 ESP-IDF UART 枚举，不直接假定发送端硬件支持全部组合。
USB CDC 参数回调校验并持锁更新四项状态，仅在实际变化时零等待投递
`RECEIVER_EVENT_SEND_UART_CONFIG`，由中继事件线程调用发送函数，USB 回调不等待 BLE 写入。
事件处理时读取最新状态，因此快速变化可能合并到最新配置；事件队列满时保留状态并记录错误。
每次 BLE 订阅写入成功后也投递一次配置发送，补发连接前变化及重连后的最新参数。
发送端校验 `01/07` 并转换 CDC 编码，零等待入 4 条容量的配置队列；队列满返回 ATT 资源不足，
不支持或无效参数返回 ATT Value Not Allowed。当前 IDF UART 驱动仅支持无/奇/偶校验，
Mark/Space 明确拒绝，不静默映射；波特率还须满足硬件上限及当前时钟分频器范围。
配置任务按 TX→RX 顺序获取互斥，最多等待旧 TX 排空 1000 ms，然后用字段 setter 切换，
不调用会复位 FIFO 的 uart_param_config，不主动清空收发缓冲。TX 排空超时保留旧参数，
setter 失败尝试回滚并记录错误。ATT 确认仅表示入队，实际应用成功看发送端
`UART config applied` 日志；目前没有新增应用结果回包。

例如默认 115200、8N1 的完整帧为 `42 4C 45 01 07 00 01 C2 00 08 00 00`，
完整串口参数帧为 12 字节，不含额外 NUL 或补零。

例如 `192.168.4.2:1234`：

```text
42 4C 45 02 04 C0 A8 04 02
42 4C 45 03 04 00 00 04 D2
```

发送端在 STA 获取 IP 且 UDP socket 成功绑定后，先上报 IP，再上报端口。
每帧获得 ATT indication 确认后才推进，提交失败重试；订阅晚于获取 IP 也会补发。
端点改变或重新订阅时重新上报。ATT 确认是 BLE 传输确认，不是业务处理确认。
接收端写入 `system_state_t.remote_ip/remote_port`，投递事件刷新 CDC→UDP 发送目标，
不重启本地监听、不清空待发队列；新 IP 帧和 BLE 断连清除旧端口。
原有 IPv4/端口两个文本特征继续用于接收端下发自身 AP 的 UDP 端点。

通用特征读取返回最近写入或上报的完整帧，尚无值时返回 ATT 错误。
通用写入对 `01/07` 执行串口配置校验和异步入队；其他功能码保留原有帧存取行为，不执行未定义业务。
接收端在 `data_relay.cpp` 中提供 `receiver_config_write()`，声明位于 `data_relay.h`，
直接组装 BLE 帧后发送；不再提供主动读取接口或配置读取回调。普通写入受 MTU-3 限制，
不做长写拆分；两种已实现的上报都是 9 字节，默认 MTU 即可承载。

### 发送端 UART 与 UDP 转发

`transmit/main/transmit_uart.cpp/.h` 提供 `transmit_uart_init()` 与
`transmit_uart_send(data, length, written)` 与 `transmit_uart_request_config()`，初始化由 `app_main()` 调用。
驱动初始化与 select 接入参照 ESP-IDF v5.2.1 官方 `examples/system/select/main/select_example.c`。
默认 UART1、115200、8N1、无流控，TX GPIO17、RX GPIO16，可在 menuconfig 的
`Transmit UART Configuration` 中修改。需按实际板卡核对引脚，尤其是 Flash/PSRAM 占用。
UART0 控制台独立保留；UART1 关闭 VFS 换行转换，CR、LF、NUL 等二进制字节保持原样。
运行期参数配置保留 UART 驱动、VFS fd、引脚和转发队列，收发各自加锁，select 等待不持锁。
参数切换期间外部设备若持续发送可能产生帧错误，需在硬件上验证切换时序，不承诺无损切换。

UART 接收任务用 select 等待 UART VFS fd；UDP 接收任务用 select 等待非阻塞 socket。
UART→UDP 使用独立 10×64 字节队列，UDP→UART 使用独立 10×1024 字节队列，
每个发送任务另持有一个正在处理的报文。队列满时丢新数据、不覆盖旧数据。
两个方向由独立工作任务发送，断网或串口忙不会阻塞另一个方向的接收。
UART 按实际读取结果（每次最多 64 字节）打包 UDP，不保留应用消息边界。
单个 UDP 超过 1024 字节时整包丢弃；空报文忽略。串口部分发送只续发剩余后缀；
UDP 提交失败保留队头并延时重试。UDP 本身不保证到达、顺序或去重，本次不增加可靠传输协议。
发送端不再生成周期 UDP 测试文本；随机端口在成功绑定后才公布，重建时优先复用，冲突时重选。

硬件验收：两端同时更新固件，核对两个 9 字节配置帧与实际 IP/监听端口一致；
测试 PC CDC→接收端 UDP→发送端 UART，以及发送端 UART→UDP→接收端 CDC。
覆盖断网、BLE 重连、缓冲满、超长 UDP、CR/LF/NUL 不变形和部分发送不重复。

无需硬件的协议测试已并入 `tests/run_receiver_ble_queue_test.py`，提取两端源文件中的实际逻辑，
覆盖已知二进制帧、错误头、缺失/多余字节、0/255 字节数据以及含高位的 32 位整数。
协议宏统一位于 `receive/main/receiver_def.h`；组帧在各发送函数内完成，字节序及发送端
校验辅助函数仅在使用它们的源文件内定义，不再使用公共协议头。
`tests/run_uart_config_test.py` 提取真实发送端 ATT 解析和 UART 配置逻辑，使用受控驱动、队列
检查参数映射、回调异步入队、TX 排空、失败回滚及非法/不支持/队列满错误。
接收端回归额外检查实际 CDC 参数回调、重复变化过滤及 BLE 就绪补发；不代替上述硬件链路验收。


## KCP 双端迁移（2026-12-15，覆盖前述裸 UDP 转发说明）

接收端和发送端均改用 KCP over UDP，原有 receiver_udp_*、udp_sender_* 接口名为兼容调用方保留。
BLE 仍下发原有 IP/UDP 监听端口，不新增或改变配置帧。两端必须同时更新固件，旧裸 UDP 不兼容。
编译均使用用户提供的 receive/main/ikcp.c、ikcp.h 同一份源码，未修改第三方算法文件。

共用配置原在 common/kcp_transport.h（固定 conv=0x53455231，MTU=1200（含 KCP 头），
消息模式，单消息上限 1024 字节（小于 MSS=1176），发送窗口 32、接收窗口 128，
nodelay(1,10,2,0)，保留拥塞控制）。当前实现已回到裸 UDP，kcp_transport.h 文件已删除，
以上参数仅为历史记录。KCP 原生头字段按算法自身的小端格式，
不使用 BLE 配置的大端业务整数格式。conv 是双方约定的会话标识，不是鉴权信息。

每个设备使用实际绑定并通过 BLE 公布的同一个 UDP socket 输出数据、ACK、探测和重传。
输入严格匹配已配置对端 IPv4 和监听端口，再交 ikcp_input，超 MTU UDP 整包忽略。
只有 ikcp_recv 得到的完整消息才能送 CDC/UART，原始 KCP 头不会进入串口。
select 使用 10 ms 超时驱动 ikcp_update，空闲、丢包、应用队列满时仍运行 ACK/重传逻辑。

发送任务只有在 ikcp_send 接受后才取下一条；ikcp_waitsnd 最大限制为 32 段，防止断网时
不断把应用队列搬到无界 KCP 发送缓存。用户提供版本 ikcp_send 返回接受的字节数，
适配同时兼容旧版返回 0 的成功约定。输出回调 sendto 失败不重复提交应用消息，由 KCP 超时重传。
同一把锁保护每端所有 KCP API 和 socket 生命周期，输出回调已在锁内，不能再次加锁。

应用发送入口仍是 10×64 队列，满时零等待失败；KCP 不能挽回入队前被丢弃的数据。
应用接收仍为 10×1024 队列，但满时不从 KCP 取出消息，通过接收窗口背压，
不会在 KCP 已确认后因应用队列满而丢消息。CDC/UART 部分发送保留进度持续重试，
已全部入 CDC 软件缓冲但未 flush 完成时以零长度继续 flush。

stop/start 仅关闭/重建底层 socket，保留 KCP 状态、应用队列和在途消息，恢复后继续重传。
当前没有会话协商、鉴权或持久化：仅支持同一对设备的一条会话；不能把保留中的会话切给另一设备。
任何一端重启都会丢失序号和未确认数据，必须两端一起重启重建会话，不能承诺跨重启可靠。
接收确认只表示进入对端 KCP 缓存，不表示 PC 或外部 UART 已消费。

验证：两端 IDF 构建；接收端受控队列/USB/socket 回归；tests/kcp_transport_test.c 直接编译
真实 KCP，在双向 400 条 64/1024 字节消息中注入丢包、重排、重复、输出失败和 2 秒消费暂停，
核对顺序、二进制内容、不重复及待确认段数上限。此测试不替代真机 Wi-Fi/USB/UART 压力测试。


## 发送端框架重构（2026-12-22，当前代码实现边界）

本节以当前源码为准，覆盖上文已过时的转发实现路径及 KCP 迁移说明：当前两端实际使用裸 UDP，
本次重构没有引入 KCP，也没有修改 HID、BLE UUID、ATT 配置数据及字节序。

- 发送端 main.c 只按顺序初始化 NVS、全局状态、STA 驱动、中继、UART、BLE；STA 初始化不连接 AP。
  广播、GAP 回调、配对配置及 NimBLE 主机任务集中到 transmit_connect.c/.h，保留现有断连重启策略。
- data_relay.cpp/.h 替代 udp_sender.c/.h，统一通过 data_relay_uart_push()、
  receiver_relay_udp_push() 复制入队，data_relay_udp_start() 更新目标，
  data_relay_local_port() 提供实际绑定端口；GATT 回调不创建或等待转发线程。
- UART→UDP 与 UDP→UART 各用容量 10 的静态 ThreadSafeBoundedQueue，每条分别最多 64/1024 字节，
  满时丢新数据；独立 SafeThread 保留在途包重试。UDP 只接收指定对端，超长报文整包丢弃。
  Wi-Fi 断开撤销端口发布并回收 socket，重连复用端口或冲突重选，业务队列和发送线程继续保留数据。
- transmit_uart.cpp 的 UART 接收和参数应用也使用 SafeThread；参数队列容量仍为 4。
  参数校验、ATT 返回码、TX→RX 加锁、排空 TX 后使用 setter 及失败回滚语义不变。
- 发送端 STA 于 2026-12-26 改为 transmit_wifi_start(ssid, pass)：BLE 写 SSID 只保存到
  system_state_t.ssid，写密码时保存 pass 并投递 TRANSMIT_EVENT_WIFI_STA；必须先有有效 SSID。
  GATT 分支直接处理校验和保存，不调用 Wi-Fi API；队列满返回 ATT 资源不足，保留凭据供主机重试。
  事件线程读取最新凭据快照后调用连接接口，重复事件不保证逐组保存历史凭据。
  密码可为空（开放 AP）、8..63 字节或 64 位十六进制 PSK；SSID 为 1..32 字节。
  app_main 调用 transmit_wifi_init() 初始化并启动 STA 驱动，不自动连接；后续 start 仅执行
  disconnect/set_config/connect，不调用 esp_wifi_start/stop。不等待关联/DHCP，ATT 成功只代表入队。
  凭据及连接/IP 标志统一在 system_state_t，原凭据存取和 Wi-Fi 状态查询接口、自定义事件已删除。
  默认 Wi-Fi/IP 回调负责状态及有限重连，保留原 menuconfig 配置键；UUID、文本编码和线协议不变。
  BLE 通用配置常量统一位于 wireless_serial/main/ble_config.h；接收端 receiver_def.h 包含该公共头，原调用入口兼容。
- tests/run_transmit_relay_test.py 编译完整中继源文件并运行真实有界队列、SafeThread 和回环 UDP，
  检查复制/FIFO/满队列、发送失败重试、对端过滤、超长包、UART 部分发送及断网恢复。
  这些主机检查不替代 ESP-IDF 固件编译、RTOS 调度与双设备硬件验证。

HID 的有效 AP 模式、SSID、密码配置在更新运行状态后按字段写入 NVS；字符串保存完整数组，
自动模式下设置的自定义密码也持久化。CDC 参数变化沿用现有串口配置事件，在事件线程中
保存波特率、数据位、停止位、校验位后下发 BLE；订阅就绪补发也会保存当前参数。
NVS 写入均在系统状态锁外完成，失败记录错误并继续现有应用流程，不新增 HID 回复。


## 发送端 endpoint/UDP 事件调整（2026-12-26）

本节覆盖前文“绑定成功后才上报本机端口”的生命周期说明，BLE 帧、UUID、功能码及字节序不变。
STA 已取得 IP、通用配置已订阅时，由 SEND_ENDPOINT 事件首次生成四位 local_port（重复事件复用），
再切回 NimBLE 主机任务依次发送本机 IPv4 和端口。每帧均等待 indication 确认，端口确认后才投递
START_UDP；确认失败重发当前帧，启动事件队列满则继续尝试投递，不重复发送已确认的两帧。
GATT 的远端端口写入分支只保存 remote_port、解锁后投递 START_UDP；满队列返回 ATT 资源不足，
保留新端口供主机重试，不在 BLE 回调创建或回收转发线程。

START_UDP 串行回收两个旧 I/O 线程后关闭旧 socket，创建非阻塞 socket 并绑定已上报的 local_port。
fd 和目标地址按值传入收发线程，不再通过全局 socket/目标变量共享；业务队列及 UART→UDP 在途包保留。
端点参数未齐或 Wi-Fi 未就绪时等待下一启动事件；绑定失败显式记录，不改成对端未知的端口。
因此 local_port 为预选/已上报端口，不能单凭非零判断 UDP 已成功绑定。仍需真机验证时序和双向压力。


### 发送端 indication 改为同步结果等待

本节覆盖上文旧 callout/phase 上报机制，帧格式和字节序不变。普通事件线程通过
transmit_ble_send_data(value_handle, data, length) 同步发送完整 ATT 值；接口复用 KeyWaitQueue，
BLE_GAP_EVENT_NOTIFY_TX 回调按当前连接/特征匹配等待项，status=0 不结束等待，BLE_HS_EDONE
发布成功，其他非零终态发布失败，断连同样发布失败。回调可先于 pop 到达，结果独占消费。

单次结果等待最多 300 ms（不含发送串行锁等待），失败或超时返回 false，不额外自动重发。
超时不取消底层 indication；由于 NOTIFY_TX 没有用户自定义序号，在迟到终态或断连前拒绝新提交，
避免旧确认完成下一笔。此同步接口不能在 NimBLE 主机任务、回调或 ISR 调用。
endpoint 事件直接依次发送 IP 帧和端口帧，每次检查返回值，两次成功才投递 START_UDP；
旧 transmit_config_send_endpoint、主机队列转发及 callout 上报状态机已移除。
