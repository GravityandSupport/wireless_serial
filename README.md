# wireless_serial

ESP32 发送端与 ESP32-S3 接收端已合并为同一固件工程（`wireless_serial/`），开机由角色 GPIO 电平决定运行哪种角色；两端共用的 BLE 配置协议常量在 `wireless_serial/main/ble_config.h`，线程和队列实现同目录共享。

## 开发环境与硬件

- 使用 ESP-IDF **v5.2.8**，安装 ESP32 和 ESP32-S3 工具链，并在当前终端加载 ESP-IDF 环境。其他版本尚未验证。
- 接收端 `receive`：ESP32-S3，当前配置为 **16 MB Flash**，`partitions.csv` 包含两个 2 MiB OTA 应用槽。
- 发送端 `transmit`：ESP32，当前配置为 **2 MB Flash**，使用内置大单应用分区；UART1 默认 TX GPIO17、RX GPIO16，115200 8N1。
- 配置针对上述硬件保存；更换芯片、Flash 容量或接线后需相应调整。

## 克隆后编译与烧录

在仓库根目录运行（`<设备串口>` 替换为所连接设备的串口）：

```sh
# 接收端
idf.py -C receive build
idf.py -C receive -p <设备串口> flash monitor

# 发送端
idf.py -C transmit build
idf.py -C transmit -p <设备串口> flash monitor
```

两端均提交完整 `sdkconfig`、`sdkconfig.defaults` 和构建入口，`idf.py` 会自动读取芯片目标及配置，无需先执行 `set-target` 或 `menuconfig`。终端若已手工设置 `IDF_TARGET`，须清除该变量或确保它与待构建工程一致。

接收端的 `main/idf_component.yml` 和 `dependencies.lock` 声明并锁定 TinyUSB 依赖；首次构建需联网，由 ESP-IDF Component Manager 下载到 `managed_components`。发送端引用 ESP-IDF 安装目录内的 NimBLE 示例辅助组件，路径随 `IDF_PATH` 解析。

## 版本管理

- 提交源码、头文件、CMake/Kconfig、两端 `sdkconfig` 与默认配置、自定义分区表、组件依赖清单和锁文件。
- `build`、`managed_components`、编译产物、`sdkconfig.old`、Python 缓存和本机编辑器配置不提交。
- 在 `menuconfig` 中修改并验证配置后，提交相应工程的 `sdkconfig`；芯片、Flash、分区等默认设置变化时同步维护 `sdkconfig.defaults` 和分区表。
- 本地旧副本 `receive33`、`transmit33` 不作为正式构建入口，继续忽略。
