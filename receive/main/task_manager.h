
#ifndef TASK_MANAGER_H
#define TASK_MANAGER_H

#include <stdint.h>
#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TASK_STATE_CREATED = 0,
    TASK_STATE_RUNNING,
    TASK_STATE_STOPPING,
    TASK_STATE_STOPPED
} TaskState_t;

typedef struct TaskContext TaskContext_t;

/* 用户任务函数 */
typedef void (*TaskFunc_t)(TaskContext_t *task);

/* 任务管理结构体 */
struct TaskContext {
    TaskHandle_t task;
    EventGroupHandle_t event;

    /* 状态读写通过对象自旋锁同步；volatile 不能代替 ESP32 双核互斥。 */
    portMUX_TYPE lock;
    volatile TaskState_t state;
    bool request_stop;

    TaskFunc_t func;
    void *arg;
};

/* 任务创建 */
TaskContext_t *Task_Create(const char *name,
                           uint16_t stack_depth,
                           UBaseType_t priority,
                           TaskFunc_t func,
                           void *arg);

/* 请求退出，不阻塞；CREATED/RUNNING 均转为 STOPPING，入口不会覆盖停止请求。 */
bool Task_RequestStop(TaskContext_t *task);

/* 等待任务退出 */
bool Task_Join(TaskContext_t *task, uint32_t timeout);

/* 请求退出并等待任务退出 */
bool Task_Stop(TaskContext_t *task, uint32_t timeout);

/* 判断是否收到退出请求 */
bool Task_ShouldStop(TaskContext_t *task);

/* 判断任务是否正在运行 */
bool Task_IsRunning(TaskContext_t *task);

/* 获取任务状态 */
TaskState_t Task_GetState(TaskContext_t *task);

/* 获取原生 FreeRTOS 任务句柄 */
TaskHandle_t Task_GetHandle(TaskContext_t *task);

/* 仅退出事件已发布后才能释放；通常先成功 Task_Join，再由唯一所有者销毁。
 * 调用方必须保证没有其他 API 调用/Join 等待者，释放后指针失效，不能重复销毁。
 * 用户函数必须返回，不可自行 vTaskDelete，否则无法发布退出事件。 */
bool Task_Destroy(TaskContext_t *task);

#ifdef __cplusplus
}
#endif

#endif
