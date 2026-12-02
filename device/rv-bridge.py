#!/usr/bin/env python3
"""rv-bridge：把标准输入 / 输出接到 rv-server 的 Unix socket 上。

有的系统（比如 Kylin V10 的安全基线）sshd 配了 PermitOpen none，ssh -L 端口转发（转到 TCP 端口或
Unix socket 都算）一律被拒。rv-go.ps1 就改成在 Windows 本机起一个小代理：浏览器每连一次，
就借一个 ssh 会话运行本程序，经它的标准输入输出跟 rv-server 说话，效果和端口转发一样。
rv-go.ps1 会提前开好一个等着（省掉 SSH 握手的时间），所以这里先等标准输入来了数据再去连服务端，
免得空等的连接占着服务端（它对迟迟不发请求的连接 10 秒就断）。

用法：rv-bridge.py <rv-server 的 Unix socket 路径>
"""
import os
import socket
import sys
import threading


def write_all(fd, b):
    while b:
        n = os.write(fd, b)
        b = b[n:]


def main():
    path = sys.argv[1]
    first = os.read(0, 65536)
    if not first:
        return 0
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        s.connect(path)
    except OSError as e:
        print(f'rv-bridge：连不上 {path}：{e}（rv-server 没在运行？）', file=sys.stderr)
        return 1
    s.sendall(first)

    def upstream():
        try:
            while True:
                b = os.read(0, 65536)
                if not b:
                    break
                s.sendall(b)
        except OSError:
            pass
        try:
            s.shutdown(socket.SHUT_WR)  # 浏览器那头关了：告诉服务端，等它把剩下的发完再退
        except OSError:
            pass

    threading.Thread(target=upstream, daemon=True).start()
    try:
        while True:
            b = s.recv(1 << 18)
            if not b:
                break
            write_all(1, b)
    except OSError:
        pass
    return 0


if __name__ == '__main__':
    sys.exit(main())
