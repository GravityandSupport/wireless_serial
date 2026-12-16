"""在 Visual Studio 开发者终端运行：python tests/run_receiver_udp_queue_test.py。
测试使用临时空平台头和 C 内的受控后端编译真实 receiver_udp.c，不修改生产代码。
"""
import shutil
import subprocess
import tempfile
from pathlib import Path


def main():
    compiler = shutil.which("cl")
    if not compiler:
        raise SystemExit("请在提供 cl 的 Visual Studio 开发者终端运行此测试")
    source = Path(__file__).resolve().with_name("receiver_udp_queue_test.c")
    headers = ["esp_err.h", "fcntl.h", "pthread.h", "sys/select.h", "unistd.h",
               "lwip/inet.h", "lwip/sockets.h", "freertos/FreeRTOS.h", "freertos/task.h",
               "freertos/queue.h", "esp_log.h", "esp_netif.h", "esp_vfs_eventfd.h", "esp_timer.h"]
    with tempfile.TemporaryDirectory(prefix="receiver-queue-test-") as directory:
        work = Path(directory)
        for header in headers:
            path = work / header
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("#pragma once\n", encoding="utf-8")
        executable = work / "queue_test.exe"
        subprocess.run([compiler, "/nologo", "/utf-8", "/std:c11", "/I" + str(work),
                        str(source), "/Fo" + str(work / "queue_test.obj"),
                        "/Fe" + str(executable)], check=True, cwd=work)
        subprocess.run([str(executable)], check=True, timeout=10)


if __name__ == "__main__":
    main()
