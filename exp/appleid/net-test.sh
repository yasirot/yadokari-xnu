#!/bin/sh
# ネットワークだけの速さ (curl は TCP。Safari の QUIC と JavaScript を外して測る)
o=/Volumes/AP/out/net.txt
: > "$o"
for u in https://www.apple.com/ https://www.google.com/ https://ja.wikipedia.org/wiki/Mac https://www.yahoo.co.jp/ https://speed.cloudflare.com/__down?bytes=10000000; do
	curl -s -o /dev/null -m 60 -w "%{http_code} 名前 %{time_namelookup}s 接続 %{time_connect}s TLS %{time_appconnect}s 最初 %{time_starttransfer}s 全部 %{time_total}s %{size_download}B %{speed_download}B/s  $u\n" "$u" >> "$o" 2>&1
done
echo 済み >> "$o"