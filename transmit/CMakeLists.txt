# The following lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

# 注册 NimBLE 示例辅助组件，提供地址打印及配对控制台的头文件和实现。
list(APPEND EXTRA_COMPONENT_DIRS
     "$ENV{IDF_PATH}/examples/bluetooth/nimble/common/nimble_peripheral_utils")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(wireless_transmit)
