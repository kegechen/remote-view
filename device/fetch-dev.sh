#!/bin/sh
# 不用 sudo 补开发包：apt-get download 下 .deb，dpkg -x 解到 deps/root（不安装、不碰系统目录）。
# 只用里面的头文件和 wayland-scanner 这类工具；链接用系统里已有的运行库（Makefile 按 soname 链接）。
# 用法：fetch-dev.sh 包名...
#   不同发行版包名不一样，可以多给几个候选，下载失败的跳过；一个都没取到时退出 1。
cd "$(dirname "$0")" || exit 1
mkdir -p deps/dl deps/root || exit 1
cd deps/dl || exit 1
got=0
for p in "$@"; do
	rm -f ./*.deb
	if apt-get download "$p" >/dev/null 2>&1; then
		for f in ./*.deb; do
			[ -e "$f" ] || continue
			if dpkg -x "$f" ../root; then
				got=1
				echo "  已取开发包 $p（只解到 $(cd .. && pwd)/root，不安装）"
			fi
		done
	fi
done
rm -f ./*.deb
[ "$got" = 1 ]
