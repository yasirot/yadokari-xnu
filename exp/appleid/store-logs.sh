#!/bin/sh
# App Store のダウンロードとインストールの記録 (直近 30 分)、install.log、カーネルの記録 (Sandbox の断りは dmesg にだけ出る)
o=/Volumes/AP/out
mkdir -p "$o"
log show --last 30m --style compact --info --predicate 'process IN {"appstoreagent","storedownloadd","installd","system_installd","installcoordinationd","appstored","storeassetd","storekitagent","App Store","appstorecomponentsd","storeuid","fairplayd","adid","akd"} OR subsystem BEGINSWITH "com.apple.appstore" OR subsystem BEGINSWITH "com.apple.AppStore" OR subsystem BEGINSWITH "com.apple.commerce" OR subsystem BEGINSWITH "com.apple.PackageKit" OR subsystem BEGINSWITH "com.apple.installd" OR subsystem BEGINSWITH "com.apple.InstallCoordination" OR subsystem BEGINSWITH "com.apple.MobileInstallation"' > "$o/store.txt" 2>&1
log show --last 30m --style compact --predicate 'messageType == fault OR messageType == error' > "$o/errors.txt" 2>&1
cp /var/log/install.log "$o/install.log" 2>/dev/null
ls -la /Applications > "$o/apps.txt" 2>&1
echo "store: $(wc -l < "$o/store.txt") 行、errors: $(wc -l < "$o/errors.txt") 行"
echo "dmesg を取るので、ログインのパスワードを入れてください"
sudo dmesg > "$o/dmesg.txt" 2>&1
echo "済み"