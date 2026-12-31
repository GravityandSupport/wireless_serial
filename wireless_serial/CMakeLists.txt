# The following lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

# 配置文件采用 UTF-8；在加载 IDF 前设置，避免 Windows 下 Python 按 GBK 读取中文注释。
set(ENV{PYTHONUTF8} "1")

# 合并固件沿用发送端原来的 NimBLE 示例辅助组件（bleprph.h 的 esp_peripheral.h 依赖）。
list(APPEND EXTRA_COMPONENT_DIRS
     "$ENV{IDF_PATH}/examples/bluetooth/nimble/common/nimble_peripheral_utils")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# 项目名即固件名：构建产物为 build/wireless_serial.bin（bootloader/分区表文件名不受影响）。
project(wireless_serial)
