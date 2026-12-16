#ifndef KCP_TRANSPORT_H
#define KCP_TRANSPORT_H
#include "../receive/main/ikcp.h"
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
/* 两端单链路固定会话号；不兼容旧裸 UDP。会话不持久化，任一端重启需两端重建链路。 */
#define SERIAL_KCP_CONV 0x53455231U
#define SERIAL_KCP_MTU 1200 /* UDP 负载上限，包含 24 字节 KCP 头。 */
#define SERIAL_KCP_MESSAGE_MAX 1024 /* 应用消息最大值，小于 MSS，避免分片分配失败造成部分提交。 */
#define SERIAL_KCP_INTERVAL_MS 10 /* 无应用流量时仍需定期 update，处理 ACK、重传和窗口探测。 */
#define SERIAL_KCP_PENDING_MAX 32 /* 未确认段数上限，限制断网时 KCP 发送内存增长。 */

/* 调用者必须用同一把锁串行化所有 KCP API、输出回调及 socket 关闭。
 * 禁止在输出回调重新取得同一把锁。所有缓冲均由 KCP 自身复制。 */
static inline ikcpcb *serial_kcp_create(void *user,
    int (*output)(const char *, int, ikcpcb *, void *))
{
    ikcpcb *kcp = ikcp_create(SERIAL_KCP_CONV, user);
    if (!kcp) return NULL;
    if (ikcp_setmtu(kcp, SERIAL_KCP_MTU) != 0) {
        ikcp_release(kcp); return NULL;
    }
    ikcp_setoutput(kcp, output);
    ikcp_wndsize(kcp, 32, 128);
    ikcp_nodelay(kcp, 1, SERIAL_KCP_INTERVAL_MS, 2, 0);
    kcp->stream = 0;
    return kcp;
}
static inline bool serial_kcp_send(ikcpcb *kcp, const void *data, size_t length)
{
    if (!kcp || !data || !length || length > SERIAL_KCP_MESSAGE_MAX ||
        ikcp_waitsnd(kcp) >= SERIAL_KCP_PENDING_MAX) return false;
    /* 用户提供版本成功返回字节数；兼容常见旧版返回 0 的约定。 */
    int rc = ikcp_send(kcp, (const char *)data, (int)length);
    return rc == 0 || rc == (int)length;
}
#endif
