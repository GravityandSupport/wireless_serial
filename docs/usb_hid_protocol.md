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
| 主机 → 设备 | `2002` | `02` | `N` | SSID 字节 | `ble_ssid xxxx`：`AA 55 20 02 02 N xx` |
| 主机 → 设备 | `2002` | `03` | `N` | 密码字节 | `ble_pass xxxx`：`AA 55 20 02 03 N xx` |
| 设备 → 主机 | `2002` | `01` | `00` | 无 | AP 启动成功：`AA 55 20 02 01 00` |
| 设备 → 主机 | `2002` | `02` | `N` | 连入 Wi-Fi 的设备 MAC 地址 | `AA 55 20 02 02 N xx` |

## 接收端 OTA（2026-12-09）

HID 负责控制，CDC 负责传输**接收端应用固件 bin 的原始字节**，不发送合并烧录镜像、
bootloader 或分区表。保留固定 64 字节 HID 报告，下面示例省略尾部补零。

| 方向 | 功能码/子功能码 | 数据 | 说明 |
| --- | --- | --- | --- |
| PC → 设备 | `2010/01` | 无 | 开始：`AA 55 20 10 01 00` |
| PC → 设备 | `2010/02` | 4 字节大端固件总长度 | 结束：`AA 55 20 10 02 04 xx xx xx xx` |
| 设备 → PC | `2010/03` | 状态 1 字节 + 新增额度 2 字节大端 | 状态与流控：`AA 55 20 10 03 03 SS HH LL` |

状态 `SS`：`00` READY（允许按额度发送）、`01` PAUSED（写入中）、`02` SUCCESS
（校验通过并设置下次启动分区）、`03` FAILED（本轮失败，重新开始）、`04` BUSY
（拒绝重复开始，原会话继续）。除 READY 外额度均为零；BUSY 不清除原会话剩余额度。
重复开始和非法开始参数的拒绝回复为尽力发送；正常 OTA 流控/结果由写入任务限时重试。

- 缓冲容量 **4096 字节**，固件常量 `RECEIVER_OTA_BUFFER_SIZE`，PC 常量 `OTA_BUFFER_SIZE`。
  缓冲用循环读写下标和已用长度管理，不新增每个 64 字节包的状态标志。
- 开始后 PC 必须等 `AA 55 20 10 03 03 00 10 00`，才可通过 CDC 发送最多 4096 字节。
  额度按**已提交 CDC 的字节数**递减，不按 USB 分包数计算；主机串口写入部分成功时应保留偏移。
  当前额度用尽后立即停止，不能等 PAUSED 到达才停，也不能预先排队下一窗数据。
- 设备收满一窗后上报 `AA 55 20 10 03 03 01 00 00`，写入非运行 OTA 分区，
  全窗写入并释放后再发送下一次 READY。每个 READY 仅增加该次额度，不重复授权。
  不需要把 PC 每次 write 限为 64 字节；CDC 的回调边界不表示固件消息边界。
- PC 将文件全部提交 CDC 后，发送结束命令及实际文件总长度。最后一窗不足 4096 字节时
  不用补零，也不要等下一次 READY；结束命令封口并触发尾部写入。
  HID/CDC 到达顺序不保证一致，因此允许结束命令先到，设备等待总长度收齐。
  整窗结尾可能已经收到下一次 READY，PC 没有更多数据时直接结束即可。
- 设备依次执行 `esp_ota_end` 校验、`esp_ota_set_boot_partition`，成功后回复 SUCCESS，
  延迟 500 ms 自动重启并启动新分区。失败时不切换启动分区，也不重启。
- 未获额度提前发送、超额度/容量/分区大小、结束长度无效、写入或校验失败均终止本轮，
  不允许静默丢包后继续。没有活动超过 30 秒也终止；HID 发送忙最多重试 30 秒。
  断线后靠超时清理，不保证失败报告送达；重新开始前等待旧会话清理完毕。
- `system_state_t` 仅新增 `ota_in_progress`；初始化/接收/写入/校验期间为 true，
  任务完成清理后为 false。CDC 非 OTA 路径保持原有日志行为。
- PC 工具提供 `ota_write <串口号> <xxx.bin>`，自动打开文件和 CDC 串口，清理旧 HID 回复，
  开始 OTA、按额度发送原始固件、提交总长度并等待 SUCCESS；路径支持 Windows 反斜杠与空格。
  串口部分写入只续写明确未提交的后缀，写入超时或异常不自动重发；5 秒串口写入超时、
  45 秒 HID 状态等待超时。HID 与 CDC 均由主线程操作，上传期间其他交互命令排队。
  `ota_start`、`ota_finish <十进制固件字节数>` 和状态/额度显示保留用于手动调试。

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
- 三个 HID 命令只更新 RAM 中的模式/自定义值，不立即重启 AP；下一次 AP 事件生效，
  暂未定义配置命令的确认回复。文本使用 UTF-8，不包含结尾 NUL，也不允许嵌入 NUL。
  SSID 为 1..32 字节；密码为空（开放 AP）或 8..58 字节，58 为当前单帧数据上限。
- 本地端口在首次 AP 启动前生成四位数 `1000..9999`；`handle_send_local_endpoint`
  按需生成并复用该值，不在每次下发时改动端口，UDP 模块保持原样。

## 接收端本机事件分发

- BLE 扫描、指定地址连接、UDP 启动和本地端点下发统一调用
  data_relay_event_push 入队，由 data_relay.cpp 的事件线程串行处理；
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

- BLE 通知/指示通过 data_relay_ble_push 复制入队；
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

发送接口声明位于 `receive/main/receiver_usb.h`，实现位于 `receive/main/receiver_usb.c`。
BLE 主功能码及其子功能码集中定义在 `receive/main/receiver_def.h`，由 `receiver_usb.h`
包含以兼容现有引用；其他功能码暂保留原定义位置：

```c
bool receiver_usb_send_hid(uint16_t function_code, uint8_t sub_function_code,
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
bool sent = receiver_usb_send_hid(RECEIVER_HID_FUNC_BLE, RECEIVER_HID_SUB_BLE_SCAN, &status, 1);
```

AP 启动成功的无数据上报：

```c
bool sent = receiver_usb_send_hid(RECEIVER_HID_FUNC_WIFI, RECEIVER_HID_SUB_WIFI_AP_STARTED, NULL, 0);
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

`receive/main/receiver_usb.c` 中的 `HID_RECEIVE_DATA_COUNT` 定义接收缓冲数量，
当前为 6。每个 `hid_receive_data_context` 元素保存报告、实际接收长度和 `use` 标记。
`use == 0` 才可写入；写入后置 1，处理任务取走数据后置 0。按环形下标保持接收顺序，
缓冲满时丢弃新报告并记录日志，不覆盖未取走的数据。

`tud_hid_set_report_cb()` 入队前先检查至少包含两个字节且帧头为 `AA 55`，
不满足则直接返回，不占用缓冲、不发送任务通知；复制报告后通过任务通知唤醒 `hid_receive_task()`。
处理任务一次唤醒后取完所有待处理报告，校验帧头和数据长度，允许报告尾部填充，
然后先 `switch` 主功能码，再 `switch` 子功能码；命令分支集中在该任务中。
`0x2001/0x01` 扫描命令通过事件触发扫描，状态使用子功能码 `01` 回复，
成功存储的设备地址使用子功能码 `02` 上报。连接请求仍为 `0x2001/0x02`，
连接请求失败回复 `03/01`，特征发现成功回复 `03/00`，不匹配回复 `03/02` 并主动断开，
当前连接的断开事件回复 `03/03`；`0x2002` 仅用于设备上报。

## PC 命令工具

`host_pc/hid_sender.py` 提供交互命令 `ble_scan`、`ble_connect <addr>`、
`help`、`quit/exit`，取消原来的周期测试发送。`send_hid()` 为统一发送接口，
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

`transmit/main/transmit_uart.c/.h` 提供 `transmit_uart_init()` 与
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

共用配置在 common/kcp_transport.h：固定 conv=0x53455231，MTU=1200（含 KCP 头），
消息模式，单消息上限 1024 字节（小于 MSS=1176），发送窗口 32、接收窗口 128，
nodelay(1,10,2,0)，保留拥塞控制。KCP 原生头字段按算法自身的小端格式，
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
