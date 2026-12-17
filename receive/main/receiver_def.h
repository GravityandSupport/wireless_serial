#pragma once

// 事件编号逐条入队，不是事件位掩码，不支持按位或组合投递。
#define RECEIVER_EVENT_1 1U // 事件1：预留业务事件，由独立处理函数执行。
#define RECEIVER_EVENT_2 2U // 事件2：预留业务事件，由独立处理函数执行。

