# 发送端与接收端 BLE 配置特征协议

> 源码核对版，核对日期：2026-12-26。依据当前工作区源码（HEAD：`eda2de4`，包含未提交修改），不是已烧录固件的版本声明。
>
> 以源码实际行为为准，覆盖旧文档中已过时的 UART 同步配置、callout 上报及发送等待说明。本次仅整理协议，不修改业务代码，不新增测试脚本，未进行硬件联调。

## 1. 角色与范围

| 项目角色 | BLE / GATT 角色 | 网络角色 |
| --- | --- | --- |
| 发送端 `transmit` | Peripheral / Server，提供七个业务特征 | Wi-Fi STA |
| 接收端 `receive` | Central / Client，发现、读写及订阅发送端特征 | Wi-Fi AP |

项目中的发送端、接收端不表示 BLE 只能单向发送：

- 接收端→发送端：Write Request，下发 AP 凭据、接收端 UDP 端点及 UART 参数。
- 发送端→接收端：Indication，上报发送端 STA IPv4 和本地 UDP 端口。

本文包含独立配置特征及通用配置特征，不包含 USB HID、OTA 或 UDP 业务数据协议。BLE 配置不使用 HID 的 `AA 55` 帧头，也不固定为 64 字节。

## 2. 服务、特征及订阅

### 2.1 服务

自定义服务 UUID：`57550001-65a1-709e-a246-6391b4207d81`。

发送端 `gatt_svr.c` 和接收端 `receiver_connect.c` 的定义一致。

### 2.2 七个业务特征

权限以发送端 Server 声明为准；方向为当前应用调用方向。

| 特征 | UUID | 权限 | 当前载荷与用途 |
| --- | --- | --- | --- |
| MAC | `33333333-2222-2222-1111-111100000000` | Read | 工厂 eFuse MAC 的冒号分隔文本，不是原始 6 字节 BLE 地址 |
| 设备类型 | `33333333-2222-2222-1111-111100000001` | Read | 文本 `esp_transmit` |
| IPv4 | `33333333-2222-2222-1111-111100000002` | Read / Write | 接收端→发送端：AP IPv4 点分文本；Read 返回发送端保存的 `remote_ip` |
| UDP 端口 | `33333333-2222-2222-1111-111100000003` | Read / Write | 接收端→发送端：接收端本地端口的十进制文本；Read 返回发送端保存的 `remote_port` |
| Wi-Fi SSID | `33333333-2222-2222-1111-111100000004` | Write | 接收端→发送端：AP SSID 文本字节 |
| Wi-Fi 密码 | `33333333-2222-2222-1111-111100000005` | Write | 接收端→发送端：AP 密码文本，允许零长度；写入后投递 STA 事件 |
| 通用配置 | `33333333-2222-2222-1111-111100000006` | Read / Write / Indicate | Write 下发 UART；Indicate 上报发送端 IPv4／端口；使用第 4 节二进制帧 |

独立文本特征没有 `BLE` 帧头，线上不发送结尾 NUL。SSID 如为 UTF-8，长度按字节计算。

接收端要求七个特征全部发现且属性满足上述要求，再发现通用配置的 CCCD。当前发现流程没有主动读取 MAC 或设备类型的内容；发现特征不等于核验了其值。

### 2.3 CCCD

- 描述符 UUID 为 `0x2902`，通过描述符发现获取句柄。
- 写入字节为 `02 00`，表示小端值 `0x0002`，启用 indication。
- 不使用 `01 00` 订阅 notification，不假定 CCCD 句柄等于特征值句柄加一。
- CCCD 写入成功后，接收端才上报 BLE 就绪，并依次投递 BLE 接收线程启动、UART 参数发送、AP 配置事件。

## 3. 独立文本配置特征

### 3.1 格式与应用时机

| 写入目标 | 正常调用约定 | 发送端当前 GATT 校验 | 保存／触发行为 |
| --- | --- | --- | --- |
| IPv4 `…000002` | 如 `192.168.4.1`，不含 NUL | 长度小于 16；四段数字，每段 1..3 位、值不超过 255；无嵌入 NUL | 更新 `remote_ip`，不单独投递 UDP 事件 |
| 端口 `…000003` | 1..65535 的十进制文本；接收端实际生成 1000..9999 | 最多 5 字节数字，非空，值为 1..65535 | 更新 `remote_port`，投递 `TRANSMIT_EVENT_SEND_ENDPOINT` |
| SSID `…000004` | 1..32 字节 | 当前辅助函数接受 0..32 字节，拒绝嵌入 NUL | 保存 `ssid`，不立即连接 |
| 密码 `…000005` | 空，或 8..63 字节，或 64 位十六进制 PSK | 当前 GATT 层只检查 0..64 字节及无嵌入 NUL | 保存 `pass`，投递 `TRANSMIT_EVENT_WIFI_STA` |

SSID 非空、密码内容规则由事件线程调用的 `transmit_wifi_start()` 再次检查。因此空 SSID、短密码、非十六进制的 64 字节密码可能先获 ATT 成功，随后在 STA 入口被拒绝。接收端正常下发前有 `wifi_credentials_valid()` 校验，通常不会主动发送这些非法凭据。

事件队列满时，密码或端口写入返回 `BLE_ATT_ERR_INSUFFICIENT_RES`，但新值已经保存到全局状态，不会事务回滚。

### 3.2 下发顺序

1. 接收端启动 AP，通过 `esp_wifi_get_config(WIFI_IF_AP, ...)` 读取实际使用的凭据。
2. 先写 SSID，等待成功，再写密码；发送端密码分支投递 STA 事件。
3. 接收端 AP 的 `WIFI_EVENT_AP_STACONNECTED` 回调投递本机端点下发事件。
4. 先写 AP IPv4 文本，等待成功，再写接收端本地 UDP 端口文本。
5. 发送端端口分支投递发送端端点上报事件。

仅写 IPv4 不会直接触发端点上报或 UDP 重建。凭据事件和配置事件读取的是消费时的最新全局状态，不保存每次写入的历史快照。

### 3.3 文本字节示例

| 目标特征 | 属性值 | 线上十六进制字节 |
| --- | --- | --- |
| IPv4 `…000002` | `192.168.4.1` | `31 39 32 2E 31 36 38 2E 34 2E 31` |
| 端口 `…000003` | `5231` | `35 32 33 31` |
| SSID `…000004` | `demo_ap` | `64 65 6D 6F 5F 61 70` |
| 密码 `…000005` | `12345678` | `31 32 33 34 35 36 37 38` |
| 密码 `…000005` | 开放 AP | 零长度属性值，不是单个 `00` |

**独立文本特征与通用配置二进制帧不能混用。**

## 4. 通用配置帧格式

目标特征为 `33333333-2222-2222-1111-111100000006`。

| 偏移 | 长度 | 内容 | 说明 |
| --- | --- | --- | --- |
| 0 | 3 | `42 4C 45` | 固定 ASCII 帧头 `BLE` |
| 3 | 1 | Function | 功能码 |
| 4 | 1 | N | 仅计算 payload 的数据长度 |
| 5 | N | Payload | 二进制数据，按功能码解释 |

- 完整长度必须等于 `5 + N`，不接受额外填充或半帧。
- 一个完整 ATT 属性值对应一帧；应用层不做跨 ATT 拼帧，没有分包编号或重组流程。
- N 范围为 0..255，协议缓冲区上限为 260 字节；实际功能仍要求固定长度。
- 没有额外 CRC、应用序号或业务执行结果字段；CCCD 两字节小端值不属于此帧。
- 普通 Write Request／Indication 还受实际 ATT MTU 限制。要完整携带一帧，应满足 `5 + N <= ATT_MTU - 3`。
- 两端封装没有长写或应用分包逻辑，不能因缓冲区为 260 字节就认为任何链路都能完整传输 260 字节。当前业务帧只有 9 或 12 字节；独立 SSID／密码的较长写入同样需核对实际 MTU。

## 5. 功能码总表

| 功能码 | 宏 | 方向及操作 | N | Payload |
| --- | --- | --- | --- | --- |
| `01` | `BLE_CONFIG_FUNC_UART` | 接收端→发送端，Write Request | `07` | 大端波特率 4 字节，数据位、停止位、校验位各 1 字节 |
| `02` | `BLE_CONFIG_FUNC_IPV4` | 发送端→接收端，Indication | `04` | IPv4 网络序 4 字节 |
| `03` | `BLE_CONFIG_FUNC_UDP_PORT` | 发送端→接收端，Indication | `04` | 四字节无符号大端端口，1000..9999 |

三个功能码、长度和字节序与 `wireless_serial/main/ble_config.h` 及两端实现一致。方向由协议约定，不由项目角色名称推断。

## 6. UART 配置：01/07

### 6.1 Payload 布局

| Payload 偏移 | 长度 | 内容 | 编码 |
| --- | --- | --- | --- |
| 0 | 4 | 波特率 | 无符号大端整数，115200 为 `00 01 C2 00` |
| 4 | 1 | 数据位 | `05`、`06`、`07`、`08` |
| 5 | 1 | 停止位 | `00`=1 位；`01`=1.5 位；`02`=2 位 |
| 6 | 1 | 校验位 | `00`=None；`01`=Odd；`02`=Even；`03`=Mark；`04`=Space |

停止位、校验位沿用 USB CDC 编码，不能直接当作 ESP-IDF UART 枚举。接收端允许协议范围内的 Mark／Space，发送端当前 UART 入口返回 `ESP_ERR_NOT_SUPPORTED`，不会静默改成 None。

### 6.2 当前处理链路

- CDC 参数变化：接收端保存参数并投递 `RECEIVER_EVENT_SEND_UART_CONFIG`；CCCD 订阅就绪时也补发最新参数。
- `receiver_send_uart_config()` 检查波特率非零、数据位 5..8、停止位 0..2、校验位 0..4，按大端组帧；该入口也保存接收端 NVS 参数。
- 发送端 `transmit_config_access()` 检查完整帧及 N=7，整体保存四项参数，再投递 `TRANSMIT_EVENT_UART_CONFIG_RECEIVED`。
- 事件线程读取最新参数快照，解锁后调用 `transmit_uart_request_config()`。连续事件可能读取相同最新值，不保证逐组执行每份历史配置。
- UART 入口进一步检查 `UART_BITRATE_MAX`、时钟分频约束及初始化状态，再转换硬件枚举。
- 等待 TX 排空最长 1000 ms，使用字段 setter 应用；setter 失败尝试回滚私有 `active_config`，结果记录日志。
- 全局 UART 参数是最新收到的待应用值，不是硬件成功状态；应用失败不自动恢复全局旧值。
- 队列满返回 ATT 资源不足，但参数已保存。ATT 成功只表示帧被接受并投递；没有 UART 硬件应用成功／失败的 BLE 回复功能码。

### 6.3 完整帧示例

115200、8 数据位、1 停止位、无校验，12 字节：

```text
42 4C 45 01 07 00 01 C2 00 08 00 00
```

230400、7 数据位、2 停止位、偶校验，12 字节：

```text
42 4C 45 01 07 00 03 84 00 07 02 02
```

## 7. 发送端 IPv4 上报：02/04

Payload 是地址的四个网络序字节，不是点分文本。上报 `192.168.4.2`，完整 9 字节：

```text
42 4C 45 02 04 C0 A8 04 02
```

接收端检查 N=4，拒绝 `0.0.0.0`、`255.255.255.255` 及组播地址，转换为点分文本后保存到 `remote_ip`。同时将旧 `remote_port` 清零，等待后续端口帧；此时不投递 UDP 启动事件。

因此一次上报必须先 IP、后端口，不能把只收到 IP 当作端点完整更新。

## 8. 发送端 UDP 端口上报：03/04

Payload 为四字节大端整数，不是两字节端口，也不是 ASCII。接收端检查 N=4，仅接受 1000..9999。

上报 `5231`（`0x146F`），完整 9 字节：

```text
42 4C 45 03 04 00 00 14 6F
```

发送端首次在 endpoint 事件中选择四位 `local_port`，后续复用。该字段表示预选／已上报端口，不等于 socket 已绑定。

- 发送端先发 IP，等待确认，再发端口；均成功后投递 `TRANSMIT_EVENT_START_UDP`。
- 接收端保存合法端口后投递 `RECEIVER_EVENT_START_UDP`。
- 两端由各自事件线程初始化 UDP；BLE 确认不能证明 socket 已成功绑定。
- 发送端绑定已上报端口失败时记录错误，不静默换端口。

独立端口文本特征的 1..65535 与这里的 1000..9999 不同；它们方向和编码不同，不能混用。

## 9. Read 和未知功能码

### 9.1 通用配置 Read

发送端 Read 返回 `transmit_config_access()` 最后一次接受并缓存的完整 Write 帧；尚无缓存时返回 `BLE_ATT_ERR_UNLIKELY`。

这不是实时 UART 参数查询，也不是最后一帧 indication 回读：底层发送函数不更新该缓存。UART 已入队但应用失败时，Read 仍可能读到请求帧。缓存是函数内静态对象，当前连接／断连分支没有重置它。

当前接收端没有主动读取该特征的业务入口。

### 9.2 未知功能码

| 接收位置 | 当前行为 |
| --- | --- |
| 发送端通用配置 Write | 完整帧校验通过后无业务动作，但缓存并返回成功 |
| 接收端 BLE 接收线程 | 不更新配置、不触发事件，忽略该帧 |

因此 ATT 成功不代表双方支持该功能。当前没有协议版本协商或能力查询字段。

## 10. 发送接口及确认语义

### 10.1 组帧接口

```cpp
// 接收端：自动组帧，底层使用 Write Request。
bool receiver_config_write(uint8_t function, const uint8_t *data, uint8_t length);

// 发送端：自动组帧，底层使用 indication 并等待结果。
bool transmit_config_write(uint8_t function, const uint8_t *data, uint8_t length);
```

两者均允许 `length=0, data=NULL`，发送 5 字节协议头；非零长度时空指针返回 false。具体功能仍按固定长度校验，如 UART 空 payload 会被拒绝。

### 10.2 当前实现的实际等待行为

| 项目 | 接收端 receiver_ble_send_data | 发送端 transmit_ble_send_data |
| --- | --- | --- |
| 底层 | `ble_gattc_write_flat()` | `ble_gatts_indicate_custom()` |
| 等待时间 | 源码常量 300 ms | 源码常量 300 ms，不含发送锁等待 |
| 队列 | `KeyWaitQueue<uint16_t,uint8_t>` | 同类队列 |
| 结果键 | 递增 16 位键，经完成回调 arg 回传 | 固定键 1，发送函数内互斥串行 |
| 成功 | 完成回调 `error->status == 0` | 配置特征句柄匹配、indication=true 且 `status == BLE_HS_EDONE` |
| 异步失败 | 回调 push 0，pop 返回 false | 非 EDONE 不 push，继续等超时 |
| 提交失败 | 直接 false | 直接 false |
| 断连 | 没有单独向结果队列 push；依赖完成回调或超时 | 本模块只清连接句柄、不 push；外层 GAP 会重启设备，未被重启打断时才继续等超时 |
| 超时后 | 不取消底层写入 | 不取消 indication，也没有 pending 门禁 |

发送端 `status=0` 不是对端确认。其当前回调未额外比较事件的连接句柄，只检查特征句柄、indication 标志和 EDONE。

接收端底层函数即使长度为 0 也拒绝 `data=NULL`，但上层空数据封装不受影响，因为传给底层的是非空的已组装帧。

同步发送只能在普通任务使用，不能在 NimBLE 主机任务、BLE 回调或 ISR 中 pop 等待。

### 10.3 固定键边界

发送端每次提交前 clear 旧结果，可以清掉已经入队的旧确认；超时后仍允许新调用。若上一笔迟到 EDONE 在下一笔提交后到达，固定键无法区分批次，可能被下一笔 pop 消费。当前没有旧注释所说的 pending 门禁。

接收端递增键在 16 位回绕后，也无法区分同键旧回调；当前没有跨链路应用序号。

### 10.4 ATT 确认与应用处理

接收端 NOTIFY_RX 回调仅尝试复制并放入容量 10 的 BLE 队列，失败时记录日志并返回；后续线程才解析配置。没有应用层 ACK，因此 EDONE 不能证明对端已保存参数、成功投递事件或绑定 UDP。

UART Write 的 ATT 成功也不表示串口硬件已配置成功。

## 11. 成功路径与启动时序边界

```mermaid
sequenceDiagram
    participant R as 接收端 Central / Client
    participant T as 发送端 Peripheral / Server
    R->>T: 发现服务、七个特征及 CCCD
    R->>T: CCCD Write 02 00
    T-->>R: Write 完成
    R->>T: 通用配置 01/07 UART 参数
    Note over T: 保存参数，投递 UART 事件，异步应用
    R->>T: 独立特征 SSID 文本
    R->>T: 独立特征密码文本
    Note over T: STA 事件连接 AP，异步 DHCP
    Note over R: AP 检测到 STA 关联后投递本机端点事件
    R->>T: 独立特征 AP IPv4 文本
    R->>T: 独立特征接收端端口文本
    Note over T: endpoint 事件要求 local_ip 已有效
    T->>R: Indication 02/04，发送端 IPv4
    R-->>T: ATT Confirmation
    T->>R: Indication 03/04，发送端端口
    R-->>T: ATT Confirmation
    Note over R,T: 各自投递 UDP 启动事件，绑定结果看日志
```

上图是满足前置条件时的成功路径，不表示所有异步时序已经由实现保证。

**待联调确认：** 接收端通过 AP_STACONNECTED 触发端点文本下发，发送端到 GOT_IP 才保存自身 IP。若发送端提前处理远端端口写入所触发的 endpoint 事件，`local_ip` 仍为 `0.0.0.0` 时会直接返回。当前 GOT_IP 分支不重新投递该事件，也没有旧版 callout 补发，不能保证一定完成双向端点交换。

发送端 BLE 断连仍会在 `transmit_connect.c` 调用 `esp_restart()`，不能把普通 socket 重建当作 BLE 断连恢复。

## 12. 核对结论与差异清单

| 编号 | 核对项目 | 结果 |
| --- | --- | --- |
| C01 | 服务、七个特征 UUID 及属性 | 两端一致；发现不包含对 MAC／设备类型值的主动核验 |
| C02 | CCCD | 发现实际描述符并写 `02 00`，使用 indication |
| C03 | 帧头、长度、三个功能码 | 两端一致，完整帧精确匹配 5+N |
| C04 | UART 数据布局 | 一致；Mark／Space 在发送端异步硬件入口不支持 |
| C05 | 二进制端点 | 一致；IP 网络序，端口四字节大端且为 1000..9999 |
| C06 | 文本／二进制端点 | 共存且用途不同；独立文本 Read 是接收端目标端点 |
| D01 | 接收端等待时长注释 | `.h` 仍写 100 ms，`.cpp` 实际为 300 ms，以实现为准 |
| D02 | 发送端超时门禁注释 | `.h` 及旧文档称有 pending 门禁；当前只有固定键、发送锁和提交前 clear |
| D03 | SSID／密码校验 | GATT 层当前仅做文本字节边界检查，内容规则在 STA 入口异步校验 |
| D04 | UART 接口注释 | `transmit_uart.h` 仍描述独立配置队列；当前入口同步校验、排空并应用，由事件线程调用 |
| D05 | UART 全局状态 | 最新待应用值，不代表硬件当前值；没有执行结果回复 |
| D06 | 启动时序 | AP 关联与 STA GOT_IP 的时序可能导致 endpoint 提前消费且无补发，需联调确认 |
| D07 | 未知功能码 | 发送端接受并缓存完整帧，接收端忽略；ATT 成功不是功能支持确认 |
| D08 | BLE 接收队列 | 仅保存载荷，不带连接／特征句柄；满时可丢弃，线程重启保留队列，不具备会话标识 |
| D09 | 端口状态 | 非零 local_port 或 BLE 已确认，不等于 bind 成功；没有绑定结果回复 |
| D10 | 通用配置 Read | 最近接受的 Write 缓存，不是实时查询或 indication 回读 |

以上是当前实现事实或明确标注的时序推断。本次没有修正业务代码、头文件或旧文档，也没有新增功能码。

## 13. 人工联调检查项

以下检查本次未执行，未生成测试脚本：

- 发现七个特征及实际 CCCD，确认写入 `02 00`。
- 用 115200/8N1 示例核对 12 字节内容及 UART 事件日志。
- 用 Mark／Space 或非法波特率区分 ATT 接受与硬件拒绝。
- 使用开放 AP、32 字节 SSID、较长密码时核对实际 MTU 和属性值完整性。
- 同时记录 AP_STACONNECTED、端口文本写入、STA GOT_IP、endpoint 事件顺序，检查第 11 节启动缺口。
- 确认接收端 IP 帧清除旧端口，后续端口帧才触发 UDP 初始化。
- 区分 indication 提交状态 0 与确认 EDONE。
- 延迟超过 300 ms、迟到确认和 BLE 重连时核对结果归属，不用新发送成功推断旧超时帧未收到。
- 核对两端实际 bind 日志，不仅观察 BLE 发送返回值。

## 14. 核对源码索引

链接相对本文；用函数名定位，避免后续代码增删造成行号失效。

| 文件 | 核对入口 |
| --- | --- |
| [公共协议常量](../wireless_serial/main/ble_config.h) | UUID、帧上限、功能码、UART 编码 |
| [发送端 GATT](../wireless_serial/main/transmitter/gatt_svr.c) | gatt_svr_svcs、gatt_svr_write_text、gatt_svc_access |
| [发送端通用配置](../wireless_serial/main/transmitter/transmit_config.cpp) | transmit_config_write、transmit_ble_send_data、transmit_config_gap_event、transmit_config_access |
| [发送端配置接口](../wireless_serial/main/transmitter/transmit_config.h) | 对外接口及旧 pending 注释 |
| [发送端中继](../wireless_serial/main/transmitter/data_relay.cpp) | handle_uart_config_received、handle_send_endpoint、handle_start_udp |
| [发送端 UART](../wireless_serial/main/transmitter/transmit_uart.cpp) | transmit_uart_request_config、uart_apply_requested_config |
| [发送端 UART 头文件](../wireless_serial/main/transmitter/transmit_uart.h) | 配置队列旧注释 |
| [发送端 STA](../wireless_serial/main/transmitter/wifi_station.c) | transmit_wifi_start、GOT_IP 分支 |
| [发送端连接](../wireless_serial/main/transmitter/transmit_connect.c) | GAP 分发、断连重启 |
| [接收端连接](../wireless_serial/main/receiver/receiver_connect.c) | UUID／属性／CCCD 发现、connection_gap_event |
| [接收端中继](../wireless_serial/main/receiver/data_relay.cpp) | receiver_config_write、receiver_send_uart_config、ble_receive_task、CCCD／凭据／端点事件 |
| [接收端发送](../wireless_serial/main/receiver/receiver_send.cpp) | SEND_WAIT_MS、write_complete、receiver_ble_send_data |
| [接收端发送头文件](../wireless_serial/main/receiver/receiver_send.h) | 100 ms 旧注释 |
| [接收端 AP](../wireless_serial/main/receiver/wifi_ap.c) | wifi_credentials_valid、ap_event |
| [接收端 CDC](../wireless_serial/main/receiver/receiver_usb.c) | on_line_coding_changed |
| [共享等待队列](../wireless_serial/main/KeyWaitQueue.h) | push、pop、有效期、独占消费、clear |
