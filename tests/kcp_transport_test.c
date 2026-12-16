/* 真实 KCP 双端仿真：丢包、重排、重复、输出失败及应用背压，不依赖射频硬件。 */
#include <assert.h>
#include <stdio.h>
#include "../common/kcp_transport.h"
typedef struct { int to, length; unsigned due; char data[SERIAL_KCP_MTU]; } datagram;
static datagram wire[4096];
static unsigned count, clock_ms, outputs;
static ikcpcb *ends[2];
static int output(const char *data, int length, ikcpcb *kcp, void *user)
{
    int from = (int)(uintptr_t)user;
    (void)kcp;
    ++outputs;
    if (outputs % 7 == 0) return -1; /* 本地发送失败，KCP 仍需重传。 */
    if (outputs % 5 == 0) return 0;  /* 网络丢包。 */
    assert(length <= SERIAL_KCP_MTU);
    for (int copies = outputs % 11 == 0 ? 2 : 1; copies; --copies) {
        assert(count < 4096);
        datagram *d = &wire[count++];
        d->to = 1 - from; d->length = length;
        d->due = clock_ms + (outputs % 3) * 10;
        memcpy(d->data, data, length);
    }
    return 0;
}
int main(void)
{
    ends[0] = serial_kcp_create((void *)0, output);
    ends[1] = serial_kcp_create((void *)1, output);
    assert(ends[0] && ends[1]);
    unsigned sent[2] = {0}, received[2] = {0};
    unsigned char message[SERIAL_KCP_MESSAGE_MAX], result[SERIAL_KCP_MESSAGE_MAX];
    for (clock_ms = 0; clock_ms < 120000; clock_ms += 10) {
        for (int side = 0; side < 2; ++side) {
            while (sent[side] < 200) {
                size_t length = sent[side] % 2 ? sizeof(message) : 64;
                memset(message, (int)(sent[side] & 255), length);
                message[1] = (unsigned char)side; message[2] = 0; message[3] = '\r'; message[4] = '\n';
                if (!serial_kcp_send(ends[side], message, length)) break;
                ++sent[side];
            }
            assert(ikcp_waitsnd(ends[side]) <= SERIAL_KCP_PENDING_MAX);
            ikcp_update(ends[side], clock_ms);
        }
        for (unsigned i = 0; i < count;) {
            if (wire[i].due > clock_ms) { ++i; continue; }
            assert(ikcp_input(ends[wire[i].to], wire[i].data, wire[i].length) == 0);
            wire[i] = wire[--count]; /* 交换删除额外制造乱序。 */
        }
        /* 暂停消费 2 秒，模拟 USB/UART 队列满；恢复后全部按序交付且没有重复。 */
        if (clock_ms < 2000) continue;
        for (int side = 0; side < 2; ++side) {
            int length;
            while ((length = ikcp_recv(ends[side], (char *)result, sizeof(result))) >= 0) {
                assert(received[side] < 200);
                assert(length == (received[side] % 2 ? 1024 : 64));
                assert(result[0] == (received[side] & 255));
                assert(result[1] == 1 - side && result[2] == 0 && result[3] == '\r' && result[4] == '\n');
                for (int j = 5; j < length; ++j) assert(result[j] == (received[side] & 255));
                ++received[side];
            }
        }
        if (received[0] == 200 && received[1] == 200 &&
            !ikcp_waitsnd(ends[0]) && !ikcp_waitsnd(ends[1])) break;
    }
    assert(received[0] == 200 && received[1] == 200 && clock_ms < 120000);
    ikcp_release(ends[0]); ikcp_release(ends[1]);
    puts("KCP bidirectional loss/reorder/duplicate/backpressure tests passed");
    return 0;
}
