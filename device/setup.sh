#!/bin/sh
# 在设备上准备 rv-cap：判断用哪个采集后端、检查依赖、编译。rv-go.ps1 每次连接都会跑，编好了就很快。
# 尽量不用 sudo：缺头文件先试 fetch-dev.sh（apt-get download 到 deps/，不安装）。
#
# 用法：setup.sh [x11|wlr]    不给就按当前桌面自动选（rv-server.py --which）
# 最后一行输出给 rv-go.ps1 看：
#   RV-SETUP ok <后端>              可以用了
#   RV-SETUP need <后端> <包...>    缺东西，要 sudo apt-get install 这些包
#   RV-SETUP fail <后端>            其他失败，原因见上面的输出
# 退出码：0 可以用，10 缺包，1 其他失败
HERE=$(cd "$(dirname "$0")" && pwd)
cd "$HERE" || exit 1

backend=$1
if [ -z "$backend" ]; then
	backend=$(python3 rv-server.py --which 2>/dev/null)
fi
case $backend in
x11 | wlr) ;;
*)
	echo "不认识的采集后端：'$backend'（只能是 x11 或 wlr）"
	echo "RV-SETUP fail ?"
	exit 1
	;;
esac

has() { command -v "$1" >/dev/null 2>&1; }
TRIPLET=$(gcc -dumpmachine 2>/dev/null)
[ -n "$TRIPLET" ] || TRIPLET="$(uname -m)-linux-gnu"
# 头文件：系统里或者 deps 里有就行
hdr() {
	for h in "$@"; do
		[ -e "/usr/include/$h" ] || [ -e "/usr/include/$TRIPLET/$h" ] ||
			[ -e "deps/root/usr/include/$h" ] || [ -e "deps/root/usr/include/$TRIPLET/$h" ] || return 1
	done
}
# 运行库
lib() {
	for l in "$@"; do
		found=
		for d in "/usr/lib/$TRIPLET" "/lib/$TRIPLET" /usr/lib64 /usr/lib; do
			[ -e "$d/$l" ] && found=1 && break
		done
		[ -n "$found" ] || return 1
	done
}
need=
want() { need="$need $*"; }

# ---- Python（rv-server.py 只用标准库，要 3.7+） ----
if ! python3 -c 'import sys; sys.exit(sys.version_info < (3, 7))' 2>/dev/null; then
	echo "rv-server.py 要 Python 3.7 以上，现在是：$(python3 -V 2>&1)"
	want python3
fi

# ---- 编译工具 ----
has gcc || want gcc
has make || want make
hdr stdio.h sys/shm.h || want libc6-dev

# ---- x264 ----
# 运行库要有；头文件没有时 make 会自己去取（fetch-dev.sh libx264-dev），版本对不上 make 会报
x264so=$(ls /usr/lib/"$TRIPLET"/libx264.so.* /usr/lib64/libx264.so.* /usr/lib/libx264.so.* 2>/dev/null | head -n 1)
if [ -z "$x264so" ]; then
	want libx264-dev
elif ! hdr x264.h; then
	sh fetch-dev.sh libx264-dev || want libx264-dev
fi

# ---- 后端各自的依赖 ----
if [ "$backend" = x11 ]; then
	lib libX11.so.6 libXext.so.6 libXfixes.so.3 || want libx11-6 libxext6 libxfixes3
	HDRS="X11/Xlib.h X11/X.h X11/extensions/XShm.h X11/extensions/shm.h X11/extensions/Xfixes.h X11/extensions/xfixeswire.h"
	if ! hdr $HDRS; then
		# 新发行版 xproto 头文件合成了 x11proto-dev，老的拆成 x11proto-*-dev，都试一下
		sh fetch-dev.sh libx11-dev libxext-dev libxfixes-dev x11proto-dev \
			x11proto-core-dev x11proto-xext-dev x11proto-fixes-dev
		hdr $HDRS || want libx11-dev libxext-dev libxfixes-dev
	fi
else
	lib libwayland-client.so.0 libdrm.so.2 || want libwayland-client0 libdrm2
	HDRS="wayland-client.h xf86drm.h libdrm/drm_fourcc.h"
	if ! hdr $HDRS || ! { has wayland-scanner || [ -x deps/root/usr/bin/wayland-scanner ]; }; then
		sh fetch-dev.sh libwayland-dev libwayland-bin libdrm-dev
		hdr $HDRS || want libwayland-dev libdrm-dev
		has wayland-scanner || [ -x deps/root/usr/bin/wayland-scanner ] || want libwayland-bin
	fi
fi

# ---- VA-API 硬件编码（可选，缺了照样用 x264，不算缺包） ----
# 有显卡渲染节点和 libva 运行库、只差头文件时，免 sudo 取一下头文件（只试一次，取不到下次不再试，免得每次连接都等 apt）
if ls /dev/dri/renderD* >/dev/null 2>&1 && lib libva.so.2 libva-drm.so.2; then
	if ! hdr va/va.h va/va_drm.h && [ ! -e deps/.libva-tried ]; then
		sh fetch-dev.sh libva-dev >/dev/null 2>&1 || true
		mkdir -p deps && : >deps/.libva-tried
	fi
	vadrv=
	for f in /usr/lib/"$TRIPLET"/dri/*_drv_video.so /usr/lib64/dri/*_drv_video.so /usr/lib/dri/*_drv_video.so; do
		[ -e "$f" ] && vadrv=1 && break
	done
	if [ -z "$vadrv" ]; then
		echo "VA-API：没找到显卡的 VA-API 驱动（*_drv_video.so），用 x264"
	elif hdr va/va.h va/va_drm.h; then
		echo "VA-API：可以编进去，运行时能开就用显卡硬件编码"
	else
		echo "VA-API：缺 libva-dev 头文件，只用 x264（想用显卡编码就 sudo apt-get install libva-dev）"
	fi
fi

if [ -n "$need" ]; then
	# 去重
	need=$(echo $need | tr ' ' '\n' | awk '!seen[$0]++' | tr '\n' ' ')
	echo "缺少：$need"
	echo "RV-SETUP need $backend $need"
	exit 10
fi

# ---- 编译 ----
if ! make -s "rv-cap-$backend"; then
	echo "RV-SETUP fail $backend"
	exit 1
fi
chmod +x run.sh 2>/dev/null
echo "RV-SETUP ok $backend"
