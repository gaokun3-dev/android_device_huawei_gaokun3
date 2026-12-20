#!/usr/bin/env python3
"""Let the built-in microphone PCM open with four channels.

Rewrites the gaokun3 audio topology in place: the capabilities of "MultiMedia4 Capture"
(hw:0,3) go from channels_max 2 to 4, one byte. The topology this machine uses is the
ThinkPad X13s one, byte for byte; these versions are known:

- linux-firmware 466e500d (first in release 20261124),
  qcom/sc8280xp/LENOVO/21BX/audioreach-tplg.bin = audioreach-topology d6bb205
  SC8280XP-LENOVO-X13S.m4. It has the DisplayPort graphs (MultiMedia5 -> DISPLAY_PORT_RX_0,
  MultiMedia6 -> DISPLAY_PORT_RX_1) that DisplayPort audio needs.
- audioreach-topology fe7d4c4, prebuilt/qcom/sc8280xp/LENOVO/21BX/audioreach-tplg.bin,
  without DisplayPort graphs.

The 466e500d topology after audio/tplg-speaker-pull-mode.py (speaker, or speaker + headphones, in pull mode) is known
too: the two scripts change different bytes and run in either order.

In the source the byte is the max-channels argument of STREAM_SG_PCM_ADD for
FRONTEND_DAI_MULTIMEDIA4, i.e. channels_max of SectionPCMCapabilities."MultiMedia4 Capture".

Usage: tplg-four-channel-capture.py vendor/huawei/gaokun3/proprietary/vendor/firmware/qcom/sc8280xp/HUAWEI/gaokun3/audioreach-tplg.bin
Runs once; a file that already allows four channels is left alone.
"""
import hashlib
import os
import sys

# (sha256 with two channels, sha256 with four channels, offset of the byte, description)
KNOWN = (
    ("373447400aeb19df45591cd3ad52fa58bf898e6bb05892d46ecf15c9f18fd9a6",
     "c92a816229e2edcbe5e4b873a01bbd3ef88c6a147ff8e7b214c641bbc8917095",
     26392, "linux-firmware 466e500d, with DisplayPort"),
    ("ee911c748deadc0191af50074b26ad177c8a2e78ff00e9578504b71d5d27b08a",
     "8f5f040b181eab482576b8c48c2bd5d55d8c9b4dfc364bc7f067fc07e3e10765",
     19056, "audioreach-topology fe7d4c4, without DisplayPort"),
    ("72552a5cba7034efb67ddd44f222f02caf2a169b183daa2b6c8562e9ef1b5b50",
     "8dc7d888fcaa3294c9e34376e3d55f1b5fc3f4f314aab5fccb05885ac62be103",
     26392, "linux-firmware 466e500d, with DisplayPort, speaker in pull mode"),
    ("ab49002fdede081a8c2f40af958220b0a68570a880dfd25e91bcddd74d3bd5b5",
     "071b385d55b89e9a6b7e5138a2d383a3dce3510493f086eac02dd2b4d85a9e0e",
     26392, "linux-firmware 466e500d, with DisplayPort, speaker and headphones in pull mode"),
)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    path = sys.argv[1]
    data = bytearray(open(path, "rb").read())
    digest = hashlib.sha256(data).hexdigest()
    for two, four, offset, what in KNOWN:
        if digest == four:
            print(f"{path}: already four channels ({what})")
            return
        if digest == two and data[offset] == 2:
            break
    else:
        sys.exit(f"{path}: not a topology this script knows (sha256 {digest})")
    data[offset] = 4
    assert hashlib.sha256(data).hexdigest() == four
    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, path)
    print(f"{path}: MultiMedia4 Capture now allows four channels ({what}, sha256 {four})")


if __name__ == "__main__":
    main()
