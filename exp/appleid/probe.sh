#!/bin/sh
# Apple Account の下調べ: NVRAM の MLB と ROM (値は出さず長さだけ)、en0 の内蔵の印、Apple のサーバーにつながるか
out="/Volumes/AP/out/probe.txt"
mkdir -p /Volumes/AP/out
exec > "$out" 2>&1
G=4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14
for v in MLB ROM; do
	o=$(nvram "$G:$v" 2>&1)
	if [ $? -eq 0 ]; then
		val=$(printf %s "$o" | cut -f2-)
		echo "nvram $v: ある (表したもので ${#val} 文字)"
	else
		echo "nvram $v: 無い ($o)"
	fi
done
echo "--- 機種"
sysctl -n hw.model
ioreg -rd1 -c IOPlatformExpertDevice | grep -E '"(board-id|model)"' | sed 's/<.*>/<...>/'
echo "serial の長さ: $(ioreg -rd1 -c IOPlatformExpertDevice | awk -F'"' '/IOPlatformSerialNumber/{print length($4)}')"
echo "platform UUID の長さ: $(ioreg -rd1 -c IOPlatformExpertDevice | awk -F'"' '/IOPlatformUUID/{print length($4)}')"
echo "--- VMM (sh から、akd の名前で)"
sysctl kern.hv_vmm_present
cp /usr/sbin/sysctl /tmp/akd && /tmp/akd kern.hv_vmm_present; /tmp/akd -n machdep.cpu.features | tr ' ' '\n' | grep -c VMM; rm -f /tmp/akd
echo "--- en0"
ioreg -rc IOEthernetInterface -k IOBuiltin | grep -E 'IOBuiltin|IOPrimaryInterface|BSD Name'
echo "--- Apple のサーバー"
for u in https://appleid.apple.com https://gsa.apple.com/grandslam/GsService2 https://setup.icloud.com/configurations/init; do
	echo "$u -> $(curl -s -o /dev/null -m 15 -w '%{http_code}' "$u")"
done
echo "--- 150 秒後に akd などの記録を書く"
nohup sh /Volumes/AP/logs.sh 150 >/dev/null 2>&1 &
[ -f /Volumes/AP/focus-logs.sh ] && nohup sh /Volumes/AP/focus-logs.sh 150 >/dev/null 2>&1 &
echo "--- Apple Account の画面を開く"
open 'x-apple.systempreferences:com.apple.systempreferences.AppleIDSettings'
echo "open: $?"