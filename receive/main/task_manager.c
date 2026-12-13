
#include "task_manager.h"
#include <stdlib.h>
#include <string.h>

#define TASK_EVENT_STOPPED    (1U << 0)

/*
 * 内部任务入口
 */
static void Task_Entry(void *parameter)
{
    TaskContext_t *task = (TaskContext_t *)parameter;

    /* 更新任务状态 */
    /* 创建后可能立即收到停止请求，不能用 RUNNING 覆盖 STOPPING。
     * 仍调用用户函数，由其检查退出请求并清理自身资源后返回。 */
    portENTER_CRITICAL(&task->lock);
    if (task->state == TASK_STATE_CREATED) {
        task->state = TASK_STATE_RUNNING;
    }
    portEXIT_CRITICAL(&task->lock);

    /* 执行用户任务函数 */
    if (task->func != NULL) {
        task->func(task);
    }

    /* 用户函数返回，标记任务退出 */
    portENTER_CRITICAL(&task->lock);
    task->state = TASK_STATE_STOPPED;
    portEXIT_CRITICAL(&task->lock);

    /*
     * 通知所有等待者：任务已经结束
     * 该事件位具有持久性，不会被等待者消费。
     */
    xEventGroupSetBits(task->event, TASK_EVENT_STOPPED);

    /* 删除当前 FreeRTOS 任务 */
    vTaskDelete(NULL);
}

/*
 * 创建任务
 */
TaskContext_t *Task_Create(const char *name,
                           uint16_t stack_depth,
                           UBaseType_t priority,
                           TaskFunc_t func,
                           void *arg)
{
    TaskContext_t *task = NULL;

    if (func == NULL || stack_depth == 0) {
        return NULL;
    }

    task = (TaskContext_t *)pvPortMalloc(sizeof(TaskContext_t));
    if (task == NULL) {
        return NULL;
    }

    memset(task, 0, sizeof(TaskContext_t));

    task->func = func;
    task->arg = arg;
    task->state = TASK_STATE_CREATED;
    task->request_stop = false;
    /* 在启动任务前初始化对象独立的双核状态锁。 */
    task->lock = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;

    /* 创建退出事件组 */
    task->event = xEventGroupCreate();
    if (task->event == NULL) {
        vPortFree(task);
        return NULL;
    }

    /* 创建 FreeRTOS 任务 */
    BaseType_t ret = xTaskCreate(
        Task_Entry,
        name,
        stack_depth,
        task,
        priority,
        &task->task
    );

    if (ret != pdPASS) {
        vEventGroupDelete(task->event);
        vPortFree(task);
        return NULL;
    }

    return task;
}

/*
 * 请求任务退出，不阻塞
 */
bool Task_RequestStop(TaskContext_t *task)
{
    if (task == NULL) {
        return false;
    }

    bool ret = false;

    portENTER_CRITICAL(&task->lock);

    /* CREATED 阶段也允许请求停止，避免刚创建就停止时丢失请求。 */
    if (task->state == TASK_STATE_CREATED || task->state == TASK_STATE_RUNNING) {
        task->state = TASK_STATE_STOPPING;
        ret = true;
    } else if (task->state == TASK_STATE_STOPPING) {
        /* 已经请求过退出 */
        ret = true;
    } else if (task->state == TASK_STATE_STOPPED) {
        /* 任务已经退出 */
        ret = true;
    }
    task->request_stop = true;

    portEXIT_CRITICAL(&task->lock);

    return ret;
}

/*
 * 等待任务退出
 */
bool Task_Join(TaskContext_t *task, uint32_t timeout)
{
    if (task == NULL) {
        return false;
    }

    EventBits_t bits = xEventGroupWaitBits(
        task->event,
        TASK_EVENT_STOPPED,
        pdFALSE,        /* 不清除事件位 */
        pdTRUE,         /* 等待指定的全部事件位 */
        pdMS_TO_TICKS(timeout)
    );

    return ((bits & TASK_EVENT_STOPPED) != 0);
}

/*
 * 请求退出并阻塞等待
 */
bool Task_Stop(TaskContext_t *task, uint32_t timeout)
{
    if (task == NULL) {
        return false;
    }

    if (!Task_RequestStop(task)) {
        return false;
    }

    return Task_Join(task, timeout);
}

/*
 * 判断是否收到退出请求
 */
bool Task_ShouldStop(TaskContext_t *task)
{
    if (task == NULL) {
        return true;
    }

    bool ret;

    portENTER_CRITICAL(&task->lock);
    ret = task->request_stop;
    portEXIT_CRITICAL(&task->lock);

    return ret;
}

/*
 * 判断任务是否正在运行
 */
bool Task_IsRunning(TaskContext_t *task)
{
    if (task == NULL) {
        return false;
    }

    bool ret;

    portENTER_CRITICAL(&task->lock);
    ret = (task->state == TASK_STATE_RUNNING ||
           task->state == TASK_STATE_STOPPING);
    portEXIT_CRITICAL(&task->lock);

    return ret;
}

/*
 * 获取任务状态
 */
TaskState_t Task_GetState(TaskContext_t *task)
{
    if (task == NULL) {
        return TASK_STATE_STOPPED;
    }

    TaskState_t state;

    portENTER_CRITICAL(&task->lock);
    state = task->state;
    portEXIT_CRITICAL(&task->lock);

    return state;
}

/*
 * 获取原生任务句柄
 */
TaskHandle_t Task_GetHandle(TaskContext_t *task)
{
    if (task == NULL) {
        return NULL;
    }

    return task->task;
}

/*
 * 释放任务管理对象
 */
bool Task_Destroy(TaskContext_t *task)
{
    if (task == NULL) {
        return false;
    }

    /* STOPPED 早于退出事件发布，单看状态可能过早释放 event。
     * 持久退出事件是管理对象可回收的依据；未发布时立即拒绝销毁。
     * 调用方必须保证没有其他 API 调用或 Join 等待者，也不能重复销毁。 */
    if (!Task_Join(task, 0)) {
        return false;
    }

    vEventGroupDelete(task->event);
    vPortFree(task);

    return true;
}
