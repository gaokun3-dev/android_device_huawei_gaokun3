#!/usr/bin/env python3
"""让DSP自行从共享环形缓冲读取扬声器与有线耳机的播放数据（AudioReach拉取模式）。

就地修改gaokun3的音频拓扑：将"MultiMedia1 Playback"（hw:0,0，有线耳机；模块实例0x6001）与
"MultiMedia2 Playback"（hw:0,1，扬声器；模块实例0x6010）流图的共享内存端点均由
WR_SHARED_MEM_EP（0x07001000）改为SH_MEM_PULL_MODE（0x07001006），各改一个字节。写入模式下内核每次交给DSP
一个period，DSP要排着两个以上才不断音；拉取模式下DSP每1 ms自行从环形缓冲读取，配合1 ms period步长可使用
更短的HAL播放块（device.mk设out_latency_ms=2，out_period_count.0.0与0.1各设4个2 ms period，环形缓冲8 ms）。
DisplayPort前端（MultiMedia5/6）保持写入模式不变。

拉取模式需要内核带linux-patches:patches/audio/0015-0018（在触发时启动流图、每毫秒一级水位等），2 ms块长
另需linux-patches:patches/audio/0019（1 ms period步长）。缺少0015-0018时，每次开始播放都会连续欠载重启数秒，
欠载后还会重复播放环形缓冲里的旧数据。

输入为linux-firmware 466e500d的拓扑（含DisplayPort图，原始写入模式或此前仅扬声器改为拉取模式的版本均可），
可以在micarray/tplg-four-channel-capture.py之前或之后运行：两个脚本改的是不同的字节，互相认得对方的结果。

用法：tplg-speaker-pull-mode.py vendor/huawei/gaokun3/proprietary/vendor/firmware/qcom/sc8280xp/HUAWEI/gaokun3/audioreach-tplg.bin
可重复运行；两路均已是拉取模式的文件不做改动。
"""
import hashlib
import os
import struct
import sys

# （说明，可接受输入sha256元组，目标双路拉取sha256）：linux-firmware 466e500d的四路/两路采集拓扑。
KNOWN = (
    (
        "四路采集",
        (
            "c92a816229e2edcbe5e4b873a01bbd3ef88c6a147ff8e7b214c641bbc8917095",
            "8dc7d888fcaa3294c9e34376e3d55f1b5fc3f4f314aab5fccb05885ac62be103",
        ),
        "071b385d55b89e9a6b7e5138a2d383a3dce3510493f086eac02dd2b4d85a9e0e",
    ),
    (
        "两路采集",
        (
            "373447400aeb19df45591cd3ad52fa58bf898e6bb05892d46ecf15c9f18fd9a6",
            "72552a5cba7034efb67ddd44f222f02caf2a169b183daa2b6c8562e9ef1b5b50",
        ),
        "ab49002fdede081a8c2f40af958220b0a68570a880dfd25e91bcddd74d3bd5b5",
    ),
)
# 各端点的vendor tuple：AR_TKN_U32_MODULE_INSTANCE_ID（201）后紧接AR_TKN_U32_MODULE_ID（200）。
WR_SHARED_MEM_EP = 0x07001000
SH_MEM_PULL_MODE = 0x07001006
ENDPOINTS = (
    ("MultiMedia1 Playback", 0x6001),
    ("MultiMedia2 Playback", 0x6010),
)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    path = sys.argv[1]
    try:
        with open(path, "rb") as f:
            data = bytearray(f.read())
    except OSError as e:
        sys.exit(f"{path}：无法读取（{e.strerror}）")
    digest = hashlib.sha256(data).hexdigest()
    for what, sources, pull in KNOWN:
        if digest == pull:
            print(f"{path}：MultiMedia1与MultiMedia2均已是拉取模式（{what}）")
            return
        if digest in sources:
            break
    else:
        sys.exit(f"{path}：不是linux-firmware 466e500d的拓扑（sha256 {digest}），详见firmware/README.md")
    changed = []
    for name, inst_id in ENDPOINTS:
        pat_write = struct.pack("<IIII", 201, inst_id, 200, WR_SHARED_MEM_EP)
        pat_pull = struct.pack("<IIII", 201, inst_id, 200, SH_MEM_PULL_MODE)
        offset = data.find(pat_write)
        if offset >= 0:
            if data.find(pat_write, offset + 1) >= 0 or data.find(pat_pull) >= 0:
                sys.exit(f"{path}：{name}端点匹配异常")
            data[offset + 12:offset + 16] = struct.pack("<I", SH_MEM_PULL_MODE)
            changed.append(name)
        else:
            p_off = data.find(pat_pull)
            if p_off < 0 or data.find(pat_pull, p_off + 1) >= 0:
                sys.exit(f"{path}：未找到唯一的{name}端点")
    got = hashlib.sha256(data).hexdigest()
    if not changed or got != pull:
        sys.exit(f"{path}：修改后校验值不符（预期 {pull}，实际 {got}）")
    tmp = path + ".tmp"
    try:
        with open(tmp, "wb") as f:
            f.write(data)
        os.replace(tmp, path)
    except OSError as e:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        sys.exit(f"{path}：无法写入（{e.strerror}）")
    print(f"{path}：{'、'.join(changed)}已改为拉取模式（{what}，sha256 {pull}）")


if __name__ == "__main__":
    main()
