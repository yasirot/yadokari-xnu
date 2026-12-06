# migcom を Linux でビルドするための互換ヘッダ

XNU の Mach のヘッダ (osfmk/mach) は、Apple の libc のヘッダ (sys/cdefs.h の Apple の拡張、Availability.h、
TargetConditionals.h、os/base.h など) を読む。glibc に無いものだけを、migcom のビルドに要る範囲で用意する。
中身は空にするか、glibc のヘッダに回すだけにする。tools/wsl/build-mig.sh が include の道の先頭に置く。
