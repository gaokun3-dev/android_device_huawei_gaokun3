// 找 ESP 的测试驱动：用真的 EspSlot.cpp（路径被 run.sh 换成测试目录、mount 换成 espshim.h 的桩）挂一次 ESP，
// 打印找到的设备（挂载点符号链接指向哪里）。
#include <limits.h>
#include <stdio.h>
#include <unistd.h>

#include "EspSlot.h"

int main() {
    gaokun3::MountedEsp esp(true);
    char target[PATH_MAX] = "";
    ssize_t n = esp.ok() ? readlink(gaokun3::kEspRoot, target, sizeof(target) - 1) : -1;
    if (n > 0) target[n] = 0;
    printf("ok=%d dev=%s\n", esp.ok() ? 1 : 0, n > 0 ? target : "-");
    return 0;
}
