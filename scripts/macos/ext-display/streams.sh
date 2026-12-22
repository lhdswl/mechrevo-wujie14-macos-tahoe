#!/bin/bash
# streams.sh: tell the DMUB firmware which display pipes carry a stream (GPINT 8, IDLE_OPT_NOTIFY_STREAM_MASK).
# bit 0 = panel (pipe 0), bit 1 = HDMI (pipe 1), bit 2 = USB-C DP#1 (pipe 2), bit 3 = USB-C DP#2 (pipe 3).
P=/Users/Shared/gpu/phxctl/phxctl
r() { $P regs $1 | awk '/^0x/{print $2}'; }
m=$(( 1 | ($(r 0x5081) & 1) << 1 | ($(r 0x5101) & 1) << 2 | ($(r 0x5181) & 1) << 3 ))
$P wreg 0x36b8 $(printf 0x%x $(( 0x10080000 | m ))) >/dev/null
