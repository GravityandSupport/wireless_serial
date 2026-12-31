#ifndef ROLE_DETECT_H
#define ROLE_DETECT_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 角色 GPIO 引脚（占位）：按实际接线修改后重新编译。
 * 引脚配置为输入并使能内部上拉；悬空时读高电平。 */
#define ROLE_DETECT_GPIO 4
/* 电平到角色映射：高电平=发送端、低电平=接收端；按实际接线修改。
 * 修改引脚或电平语义只需改这两个宏。 */
#define ROLE_DETECT_TX_LEVEL 1

/* 由 app_main 在 system_state_init 之后、任何角色专属初始化之前串行调用：
 * 配置角色 GPIO 为输入（使能内部上拉），读取电平并把角色一次性写入
 * system_state_t.device_role（此后运行期间只读，读取走 system_state_role()
 * 免锁接口），随后安装 GPIO 中断：电平任意跳变即投递事件，
 * 由专用任务调用 esp_restart 重新开机选择角色。
 * 返回 ESP_OK 表示角色已写入且中断监控已启动。 */
esp_err_t role_detect_init(void);

#ifdef __cplusplus
}
#endif
#endif
