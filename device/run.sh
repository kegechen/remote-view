#!/bin/sh
# 在设备上启动远程查看服务。一般由 Windows 上的 rv-go.ps1 拉起（--unix，经 rv-bridge.py 访问）。
# 也可以手动（默认只监听 127.0.0.1，sshd 允许端口转发时）：
#   ssh -t -L 8765:127.0.0.1:8765 <用户>@<设备 IP> ~/.local/share/remote-view/run.sh
# 然后用 Chrome/Edge 打开 http://localhost:8765 ；断开 SSH 服务就停。
# 参数原样传给 rv-server.py，例如 --size 1280x --fps 20 --backend x11
# 退出码：3 屏幕在 treeland 登录界面但没权限连（rv-go.ps1 会请求授权后重启）。
HERE=$(cd "$(dirname "$0")" && pwd)

export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"

# 指定了 --backend 就编那个，否则 setup.sh 自己判断
backend=
prev=
for a in "$@"; do
	[ "$prev" = --backend ] && backend=$a
	case $a in --backend=*) backend=${a#--backend=} ;; esac
	prev=$a
done
[ "$backend" = auto ] && backend=

# 编过了就很快；没编、缺依赖时把原因打出来
if ! out=$(sh "$HERE/setup.sh" $backend 2>&1); then
	echo "$out"
	exit 1
fi

# 上次没退干净的服务端（比如 SSH 断线后还挂着）先停掉，免得占着端口
if pkill -u "$(id -u)" -f "python3 $HERE/[r]v-server.py"; then
	sleep 1
fi
exec python3 "$HERE/rv-server.py" "$@"
