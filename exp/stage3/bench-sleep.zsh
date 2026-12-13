#!/bin/zsh
# 何もせず 120 秒待つ (12-13。macOS 全体が動いている間に、ホストで別の測り (exp/e16-cptest など) をするため)
sleep 120
echo done > /Volumes/ydk/done.txt
sync
