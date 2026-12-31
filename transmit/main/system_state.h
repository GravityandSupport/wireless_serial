#ifndef TRANSMIT_SYSTEM_STATE_H
#define TRANSMIT_SYSTEM_STATE_H

/* 合并固件后两端共用同一份系统状态（实现在 receive/main/system_state.{h,c}）。
 * 保留本转发头使发送端源码的 #include "system_state.h" 无需逐个修改；
 * 发送端原独立实现已从合并工程编译清单移除。 */
#include "../../receive/main/system_state.h"

#endif
