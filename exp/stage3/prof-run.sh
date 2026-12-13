cd /Volumes/ydk
exec >/Volumes/ydk/run-log.txt 2>&1
echo start; date
open -g -a Safari
i=0
while [ ! -f /Volumes/ydk/prof-Safari.addrs ] && [ $i -lt 60 ]; do sleep 1; i=$((i+1)); done
sleep 2
pid=$(pgrep -x Safari)
echo pid $pid; wc -l /Volumes/ydk/prof-Safari.addrs
atos -p $pid -f /Volumes/ydk/prof-Safari.addrs > /Volumes/ydk/prof-Safari.syms
echo atos-exit $?
date
