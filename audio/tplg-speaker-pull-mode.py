#!/usr/bin/env python3
"""让DSP自行从共享环形缓冲读取扬声器的播放数据（AudioReach拉取模式）。

就地修改gaokun3的音频拓扑：将"MultiMedia2 Playback"（hw:0,1，扬声器；模块实例0x6010）流图的共享内存端点
由WR_SHARED_MEM_EP（0x07001000）改为SH_MEM_PULL_MODE（0x07001006），只改一个字节。写入模式下内核每次交给DSP
一个period，DSP要排着两个以上才不断音；拉取模式下DSP每1 ms自行从环形缓冲读取，扬声器只需两个5 ms的period
（device.mk的ro.vendor.audio.primary.out_period_count.0.1）。

拉取模式需要内核带linux-patches:patches/audio/0015-0018（在触发时启动流图、每毫秒一级水位等）。缺少这些补丁时，
扬声器每次开始播放都会连续欠载重启数秒，欠载后还会重复播放环形缓冲里的旧数据。

输入为linux-firmware 466e500d的拓扑（含DisplayPort图），可以在micarray/tplg-four-channel-capture.py之前或之后运行：
两个脚本改的是不同的字节，互相认得对方的结果。

用法：tplg-speaker-pull-mode.py vendor/huawei/gaokun3/proprietary/vendor/firmware/qcom/sc8280xp/HUAWEI/gaokun3/audioreach-tplg.bin
可重复运行；已是拉取模式的文件不做改动。
"""
import hashlib
import os
import struct
import sys

# （修改前sha256，修改后sha256，说明）：linux-firmware 466e500d的拓扑，内置麦克风为四路或两路采集。
KNOWN = (
    ("c92a816229e2edcbe5e4b873a01bbd3ef88c6a147ff8e7b214c641bbc8917095",
     "8dc7d888fcaa3294c9e34376e3d55f1b5fc3f4f314aab5fccb05885ac62be103", "四路采集"),
    ("373447400aeb19df45591cd3ad52fa58bf898e6bb05892d46ecf15c9f18fd9a6",
     "72552a5cba7034efb67ddd44f222f02caf2a169b183daa2b6c8562e9ef1b5b50", "两路采集"),
)
# 该模块的vendor tuple：AR_TKN_U32_MODULE_INSTANCE_ID（201）= 0x6010，
# 其后为AR_TKN_U32_MODULE_ID（200）= WR_SHARED_MEM_EP。
PATTERN = struct.pack("<IIII", 201, 0x6010, 200, 0x07001000)
SH_MEM_PULL_MODE = 0x07001006


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    path = sys.argv[1]
    try:
        data = bytearray(open(path, "rb").read())
    except OSError as e:
        sys.exit(f"{path}：无法读取（{e.strerror}）")
    digest = hashlib.sha256(data).hexdigest()
    for write, pull, what in KNOWN:
        if digest == pull:
            print(f"{path}：扬声器已是拉取模式（{what}）")
            return
        if digest == write:
            break
    else:
        sys.exit(f"{path}：不是linux-firmware 466e500d的拓扑（sha256 {digest}），详见firmware/README.md")
    offset = data.find(PATTERN)
    assert offset >= 0 and data.find(PATTERN, offset + 1) < 0
    data[offset + 12:offset + 16] = struct.pack("<I", SH_MEM_PULL_MODE)
    assert hashlib.sha256(data).hexdigest() == pull
    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, path)
    print(f"{path}：MultiMedia2 Playback已改为拉取模式（{what}，sha256 {pull}）")


if __name__ == "__main__":
    main()
