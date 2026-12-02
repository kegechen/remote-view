#!/usr/bin/env python3
"""rv-server：远程查看 / 控制的设备端服务。

- HTTP 提供 index.html，WebSocket /ws 推送 rv-cap 编出的 H.264，浏览器用 WebCodecs 解码。
- 两种采集后端，每次浏览器连上时重新判断屏幕上是什么（注销 / 登录之后刷新页面就能接着看）：
    x11：X11 会话（Kylin、UOS 等）。rv-cap-x11 用 MIT-SHM 读屏；键鼠用 XTEST 注入，不需要额外权限。
    wlr：treeland（deepin 25 + Mali，比如 L540）。rv-cap-wlr 用 wlr-screencopy + dmabuf；
         键鼠经 /dev/uinput 注入（内核层输入，锁屏 / 登录界面也收得到，用户要在 input 组）。
- 默认只监听 127.0.0.1，在 Windows 上经 SSH 隧道访问；WebCodecs 只在 localhost / HTTPS 下可用。
- 同一时间只服务一个浏览器窗口，新窗口连上会把旧的踢掉。
- 文件上传：页面把本机文件（可以是文件夹）POST 到 /upload，写进设备的“下载”目录（--upload-dir 可改）。
  走的是和画面同一条 SSH 通道，不另外开端口；--view-only 时不收文件。
- 只用 Python 标准库（3.7+），HTTP / WebSocket / X11 协议都是自己实现的：
  各发行版自带的 websockets 版本差得太多（Kylin V10 是 8.1，deepin 25 是 15），也不一定装了 python-xlib。
"""
import argparse
import asyncio
import base64
import errno
import fcntl
import hashlib
import json
import os
import re
import shutil
import signal
import socket
import stat
import struct
import subprocess
import sys
import time
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))

# 退出码（rv-go.ps1 里有对应的常量）
EXIT_NOPERM = 3       # 屏幕在 treeland 登录界面，但没权限连（rv-go.ps1 会请求授权）
EXIT_NONE = 4         # 现在没有能采集的画面（在登录界面、别的用户登录着、正在注销……）
EXIT_UNSUPPORTED = 5  # 这种桌面不支持（比如不是 treeland 的 Wayland 合成器）


def log(*a):
    # SSH 断开后 stderr 可能已经写不进去，日志丢了也不能影响退出流程
    try:
        print(time.strftime('%H:%M:%S'), 'rv-server:', *a, file=sys.stderr, flush=True)
    except (OSError, ValueError):
        pass


def me():
    return os.environ.get('USER') or str(os.getuid())


# ---------------------------------------------------------------------------
# 最小的 X11 客户端：只够连接认证、查扩展、发 XTEST 假输入

class XError(Exception):
    def __init__(self, kind, msg):
        super().__init__(msg)
        self.kind = kind  # 'nosock'：连不上 socket；'auth'：认证被拒；'proto'：其他


def _pad4(b):
    return b + b'\0' * (-len(b) % 4)


def parse_display(display):
    """':0'、':0.0'、'unix:0' → '0'；网络上的 DISPLAY（localhost:10.0 之类）返回 None。"""
    m = re.match(r'^(?:unix)?:(\d+)(?:\.\d+)?$', display or '')
    return m.group(1) if m else None


def read_xauth(path, num):
    """从 Xauthority 文件里找显示号 num 的 MIT-MAGIC-COOKIE-1，返回 (name, data) 或 None。"""
    try:
        with open(path, 'rb') as f:
            data = f.read()
    except OSError:
        return None
    host = socket.gethostname().encode()
    i, fallback = 0, None
    while i + 2 <= len(data):
        family = struct.unpack_from('>H', data, i)[0]
        i += 2
        fields = []
        for _ in range(4):  # address、display number、name、data，各自前面是 2 字节长度
            if i + 2 > len(data):
                return fallback
            n = struct.unpack_from('>H', data, i)[0]
            fields.append(data[i + 2:i + 2 + n])
            i += 2 + n
        addr, dnum, name, cookie = fields
        if name != b'MIT-MAGIC-COOKIE-1' or (dnum and dnum != num.encode()):
            continue
        if family == 65535 or (family == 256 and addr == host):  # FamilyWild / FamilyLocal
            return name, cookie
        if fallback is None and family == 256:  # 登录后改过主机名时 address 对不上，凑合用
            fallback = (name, cookie)
    return fallback


class XConn:
    def __init__(self, display, xauth):
        num = parse_display(display)
        if num is None:
            raise XError('nosock', f'只支持本机的 DISPLAY（:0 这种），不支持 {display}')
        self.display = display
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM | socket.SOCK_CLOEXEC)
        self.sock.settimeout(3)
        err = None
        for addr in ('\0/tmp/.X11-unix/X' + num, '/tmp/.X11-unix/X' + num):  # 先试抽象 socket
            try:
                self.sock.connect(addr)
                break
            except OSError as e:
                err = e
        else:
            self.sock.close()
            raise XError('nosock', f'连不上 X 服务器 {display}：{err}')
        try:
            self._setup(read_xauth(xauth, num) if xauth else None)
        except BaseException:
            self.sock.close()
            raise
        self.dead = False
        self.loop = None

    def _recv(self, n):
        b = b''
        while len(b) < n:
            try:
                c = self.sock.recv(n - len(b))
            except OSError as e:
                raise XError('proto', f'读 X 服务器失败：{e}')
            if not c:
                raise XError('proto', 'X 服务器断开了连接')
            b += c
        return b

    def _setup(self, auth):
        name, data = auth or (b'', b'')
        # 小端（'l'），协议 11.0
        self.sock.sendall(struct.pack('<BxHHHHxx', 0x6c, 11, 0, len(name), len(data)) + _pad4(name) + _pad4(data))
        status, reason_len, _, _, length = struct.unpack('<BBHHH', self._recv(8))
        body = self._recv(length * 4)
        if status != 1:
            reason = body[:reason_len].decode(errors='replace').strip() if status == 0 else body.decode(errors='replace').strip('\0 ')
            raise XError('auth', f'X 服务器 {self.display} 拒绝连接：{reason or "（没说原因）"}')
        vendor_len = struct.unpack_from('<H', body, 16)[0]
        n_formats = body[21]
        off = 32 + vendor_len + (-vendor_len % 4) + 8 * n_formats
        self.root = struct.unpack_from('<I', body, off)[0]
        self.width, self.height = struct.unpack_from('<HH', body, off + 20)

    def query_extension(self, ext):
        """返回扩展的 major opcode，没有这个扩展返回 None。只在 attach 之前用（同步读回复）。"""
        n = len(ext)
        self.sock.sendall(struct.pack('<BxHHxx', 98, 2 + (n + 3) // 4, n) + _pad4(ext))
        while True:
            r = self._recv(32)
            if r[0] == 1:
                extra = struct.unpack_from('<I', r, 4)[0]
                if extra:
                    self._recv(extra * 4)
                return r[9] if r[8] else None
            if r[0] == 0:
                raise XError('proto', f'QueryExtension 出错（错误码 {r[1]}）')
            if r[0] & 0x7f == 35:  # GenericEvent 后面还有数据
                self._recv(struct.unpack_from('<I', r, 4)[0] * 4)

    def attach(self, loop):
        """转成非阻塞，由事件循环读走（丢掉）X 服务器发来的错误、事件，免得堆在 socket 里。"""
        self.sock.setblocking(False)
        self.loop = loop
        loop.add_reader(self.sock.fileno(), self._drain)

    def _drain(self):
        try:
            if self.sock.recv(65536):
                return
        except (BlockingIOError, InterruptedError):
            return
        except OSError:
            pass
        self._mark_dead()

    def _mark_dead(self):
        if not self.dead:
            self.dead = True
            log(f'和 X 服务器 {self.display} 的连接断了（注销了？），键鼠注入停止')
        if self.loop is not None:
            self.loop.remove_reader(self.sock.fileno())
            self.loop = None

    def send(self, data):
        if self.dead:
            return
        try:
            self.sock.send(data)
        except OSError:
            self._mark_dead()

    def close(self):
        if self.loop is not None:
            self.loop.remove_reader(self.sock.fileno())
            self.loop = None
        self.dead = True
        self.sock.close()


def x_probe(display, xauth):
    """能连上返回 (w, h)，否则抛 XError。"""
    x = XConn(display, xauth)
    try:
        return x.width, x.height
    finally:
        x.close()


# ---------------------------------------------------------------------------
# 找要采集的画面

class Target:
    def __init__(self, backend, desc, env, display=None, xauth=None):
        self.backend = backend  # 'x11' / 'wlr'
        self.desc = desc        # 给人看的说明
        self.env = env          # 启动 rv-cap 时加的环境变量
        self.display = display
        self.xauth = xauth


def runtime_dir():
    return os.environ.get('XDG_RUNTIME_DIR') or f'/run/user/{os.getuid()}'


# treeland：用户会话（桌面、锁屏）的 socket 在用户自己的 XDG_RUNTIME_DIR 下。注销以后屏幕上是登录界面（greeter），
# 由 treeland.service 以 dde 用户运行的 treeland 自己画，它的 socket 在 /run/treeland 下，
# 这个目录是 dde:dde 0700，别的用户连不上。rv-go.ps1 会请用户输入 sudo 密码，
# 用 ACL 只给当前用户开 /run/treeland 的 x 和 socket 的 rw；treeland 重启时目录会重建，ACL 随之失效。
GREETER_DIR = '/run/treeland'


def socket_state(path):
    """'ok'：能连上；'noperm'：没权限；None：不存在或没人监听。"""
    try:
        st = os.stat(path)
    except PermissionError:
        return 'noperm'
    except OSError:
        return None
    if not stat.S_ISSOCK(st.st_mode):
        return None
    # 真连一下：注销后可能留下没人监听的旧 socket；连上马上断开，对合成器没有副作用
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM | socket.SOCK_CLOEXEC)
    s.settimeout(1)
    try:
        s.connect(path)
        return 'ok'
    except PermissionError:
        return 'noperm'
    except OSError:
        return None
    finally:
        s.close()


def find_treeland():
    """返回 (Target 或 None, 原因)。原因：'noperm' 在登录界面但没权限；'none' 没找到。"""
    env = os.environ.get('WAYLAND_DISPLAY')
    if env:  # 手动指定了就只用它
        p = env if env.startswith('/') else os.path.join(runtime_dir(), env)
        return Target('wlr', f'Wayland {p}（手动指定）', {'WAYLAND_DISPLAY': p}), None
    for n in ('treeland.socket', 'wayland-0', 'wayland-1'):
        p = os.path.join(runtime_dir(), n)
        if socket_state(p) == 'ok':
            return Target('wlr', '用户会话（桌面 / 锁屏）', {'WAYLAND_DISPLAY': p}), None
    noperm = False
    for n in ('wayland-0', 'wayland-1'):
        p = os.path.join(GREETER_DIR, n)
        st = socket_state(p)
        if st == 'ok':
            return Target('wlr', '登录界面（greeter）', {'WAYLAND_DISPLAY': p}), None
        noperm = noperm or st == 'noperm'
    return None, ('noperm' if noperm else 'none')


def my_sessions():
    """loginctl 里当前用户的本地图形会话：[{Type, Display, Active, State, ...}]，活动的排前面。"""
    try:
        out = subprocess.run(['loginctl', 'list-sessions', '--no-legend'], stdout=subprocess.PIPE,
                             stderr=subprocess.DEVNULL, timeout=5, universal_newlines=True).stdout
    except (OSError, subprocess.SubprocessError):
        return []
    ids = [f[0] for f in (l.split() for l in out.splitlines()) if len(f) >= 2 and f[1] == str(os.getuid())]
    if not ids:
        return []
    try:
        out = subprocess.run(['loginctl', 'show-session', *ids, '-p', 'Id', '-p', 'Type', '-p', 'Display',
                              '-p', 'Active', '-p', 'State', '-p', 'Remote', '-p', 'Desktop'],
                             stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=5,
                             universal_newlines=True).stdout
    except (OSError, subprocess.SubprocessError):
        return []
    sessions = []
    for block in out.strip().split('\n\n'):
        p = dict(l.split('=', 1) for l in block.splitlines() if '=' in l)
        if p.get('Remote') != 'yes' and p.get('Type') in ('x11', 'wayland'):
            sessions.append(p)
    sessions.sort(key=lambda p: (p.get('Active') != 'yes', p.get('State') != 'active'))
    return sessions


def scan_xauth(num):
    """当前用户进程的环境变量里，DISPLAY 是 :num 的那些 XAUTHORITY（去重，按出现顺序）。"""
    uid, found = os.getuid(), []
    for pid in os.listdir('/proc'):
        if not pid.isdigit():
            continue
        try:
            if os.stat(f'/proc/{pid}').st_uid != uid:
                continue
            with open(f'/proc/{pid}/environ', 'rb') as f:
                raw = f.read()
        except OSError:
            continue
        env = dict(kv.partition(b'=')[::2] for kv in raw.split(b'\0'))
        d, a = env.get(b'DISPLAY'), env.get(b'XAUTHORITY')
        if d and a and parse_display(d.decode(errors='replace')) == num:
            a = a.decode(errors='replace')
            if a not in found:
                found.append(a)
    return found


def scan_xauth_subprocess(num):
    # 放到子进程里扫：Kylin 的 KySec 进程保护会把读过 /proc/*/environ 的进程标成受保护，
    # 之后连同一个用户从别的 SSH 会话都 kill 不掉它。服务端是常驻进程，不能让它沾上
    try:
        r = subprocess.run([sys.executable, os.path.abspath(__file__), '--scan-xauth', num],
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=10, universal_newlines=True)
    except (OSError, subprocess.SubprocessError):
        return []
    return [l for l in r.stdout.splitlines() if l]


def try_x11(d, num, desktop):
    """试着连 X 服务器 d，返回 (Target, None) 或 (None, 失败类型 'nosock' / 'auth' / 'proto')。"""
    def attempt(auth):
        w, h = x_probe(d, auth)
        desc = f'X11 {d}，{w}×{h}' + (f'，{desktop}' if desktop else '')
        env = {'DISPLAY': d}
        if auth:
            env['XAUTHORITY'] = auth
        return Target('x11', desc, env, d, auth)

    # Xauthority：手动指定的、各家显示管理器的常见位置；都不行再到会话进程的环境变量里找；最后试不认证（xhost 放行的）
    common = [x for x in (os.environ.get('XAUTHORITY'), os.path.expanduser('~/.Xauthority'),
                          f'{runtime_dir()}/gdm/Xauthority', f'/run/lightdm/{me()}/xauthority') if x]
    tried, kind = set(), None
    for group in (common, None, [None]):
        if group is None:
            group = scan_xauth_subprocess(num)
        for a in group:
            if a is not None and (a in tried or not os.path.exists(a)):
                continue
            tried.add(a)
            try:
                return attempt(a), None
            except XError as e:
                kind = e.kind if kind != 'auth' else kind
                if e.kind == 'nosock':
                    return None, 'nosock'  # 连 socket 都连不上，换 Xauthority 也没用
    return None, kind


def find_x11():
    """返回 (Target 或 None, 原因)。原因：'nox' 有 X 服务器但不是自己的会话；'xauth' 认证不过；
    'wayland' 是别的 Wayland 桌面；'none' 没有 X。"""
    cands = []  # 要试的 (DISPLAY, 桌面名)，按优先级
    env_d = os.environ.get('DISPLAY')
    if parse_display(env_d) is not None:  # 手动指定（ssh -X 给的 localhost:10.0 这种不算）
        cands.append((env_d, ''))
    wayland_active = False
    sessions = my_sessions()
    for s in sessions:
        if s.get('Type') == 'x11' and s.get('Display'):
            cands.append((s['Display'], s.get('Desktop', '')))
        elif s.get('Type') == 'wayland' and s.get('Active') == 'yes':
            wayland_active = True
    if not sessions and not shutil.which('loginctl'):
        # 没有 systemd-logind：只能挨个试本机的 X 服务器
        try:
            cands += [(':' + n[1:], '') for n in sorted(os.listdir('/tmp/.X11-unix')) if re.match(r'^X\d+$', n)]
        except OSError:
            pass
    seen, auth_failed = set(), False
    for d, desktop in cands:
        num = parse_display(d)
        if num in seen:
            continue
        seen.add(num)
        t, kind = try_x11(d, num, desktop)
        if t is not None:
            return t, None
        auth_failed = auth_failed or kind == 'auth'
    if wayland_active:
        return None, 'wayland'
    if auth_failed:
        return None, 'xauth'
    try:
        if any(n.startswith('X') for n in os.listdir('/tmp/.X11-unix')):
            return None, 'nox'
    except OSError:
        pass
    return None, 'none'


def detect(backend='auto'):
    """返回 (Target 或 None, 后端, 原因)。没找到时“后端”是猜的，用来决定编哪个 rv-cap。"""
    if backend in ('auto', 'wlr'):
        t, why = find_treeland()
        if t is not None or backend == 'wlr' or why == 'noperm':
            return t, 'wlr', why
    t, why = find_x11()
    if t is not None:
        return t, 'x11', None
    if backend == 'auto' and (shutil.which('treeland') or os.path.exists('/usr/bin/treeland')):
        return None, 'wlr', 'none'
    return None, 'x11', why


def no_display_msg(backend, why):
    u = me()
    if why == 'noperm':
        return (f'屏幕现在是登录界面（greeter），它的 treeland socket 在 {GREETER_DIR} 下，只有 dde 用户能连。'
                f'用 rv-go.ps1 启动会提示输入 sudo 密码自动授权；手动授权：'
                f'sudo setfacl -m u:{u}:x {GREETER_DIR}; sudo setfacl -m u:{u}:rw {GREETER_DIR}/wayland-0')
    if why == 'nox':
        return (f'屏幕上不是 {u} 的 X11 桌面（在登录界面，或者别的用户登录着）。'
                f'X11 下看不了登录界面：在设备上登录 {u} 之后这里会自动连上')
    if why == 'xauth':
        return f'找到了 {u} 的 X11 会话，但 X 服务器不让连（找不到能用的 Xauthority）'
    if why == 'wayland':
        return f'{u} 现在是 Wayland 会话，但不是 treeland：这种 Wayland 桌面还不支持，请在登录界面换成 X11 会话'
    if backend == 'wlr':
        return (f'找不到正在运行的 treeland：{runtime_dir()} 和 {GREETER_DIR} 下都没有能连上的 Wayland socket'
                '（正在注销 / 重启？）')
    return f'找不到 {u} 的图形会话（没登录桌面？正在注销？）'


# ---------------------------------------------------------------------------
# 键鼠注入

# 浏览器 KeyboardEvent.code → Linux keycode（input-event-codes.h）；X11 的 keycode 是它 + 8
CODE2KEY = {
    'Escape': 1, 'Digit1': 2, 'Digit2': 3, 'Digit3': 4, 'Digit4': 5, 'Digit5': 6, 'Digit6': 7,
    'Digit7': 8, 'Digit8': 9, 'Digit9': 10, 'Digit0': 11, 'Minus': 12, 'Equal': 13, 'Backspace': 14,
    'Tab': 15, 'KeyQ': 16, 'KeyW': 17, 'KeyE': 18, 'KeyR': 19, 'KeyT': 20, 'KeyY': 21, 'KeyU': 22,
    'KeyI': 23, 'KeyO': 24, 'KeyP': 25, 'BracketLeft': 26, 'BracketRight': 27, 'Enter': 28,
    'ControlLeft': 29, 'KeyA': 30, 'KeyS': 31, 'KeyD': 32, 'KeyF': 33, 'KeyG': 34, 'KeyH': 35,
    'KeyJ': 36, 'KeyK': 37, 'KeyL': 38, 'Semicolon': 39, 'Quote': 40, 'Backquote': 41,
    'ShiftLeft': 42, 'Backslash': 43, 'KeyZ': 44, 'KeyX': 45, 'KeyC': 46, 'KeyV': 47, 'KeyB': 48,
    'KeyN': 49, 'KeyM': 50, 'Comma': 51, 'Period': 52, 'Slash': 53, 'ShiftRight': 54,
    'NumpadMultiply': 55, 'AltLeft': 56, 'Space': 57, 'CapsLock': 58,
    'F1': 59, 'F2': 60, 'F3': 61, 'F4': 62, 'F5': 63, 'F6': 64, 'F7': 65, 'F8': 66, 'F9': 67,
    'F10': 68, 'NumLock': 69, 'ScrollLock': 70, 'Numpad7': 71, 'Numpad8': 72, 'Numpad9': 73,
    'NumpadSubtract': 74, 'Numpad4': 75, 'Numpad5': 76, 'Numpad6': 77, 'NumpadAdd': 78,
    'Numpad1': 79, 'Numpad2': 80, 'Numpad3': 81, 'Numpad0': 82, 'NumpadDecimal': 83,
    'IntlBackslash': 86, 'F11': 87, 'F12': 88, 'IntlRo': 89, 'Convert': 92, 'KanaMode': 93,
    'NonConvert': 94, 'NumpadEnter': 96, 'ControlRight': 97, 'NumpadDivide': 98,
    'PrintScreen': 99, 'AltRight': 100, 'Home': 102, 'ArrowUp': 103, 'PageUp': 104,
    'ArrowLeft': 105, 'ArrowRight': 106, 'End': 107, 'ArrowDown': 108, 'PageDown': 109,
    'Insert': 110, 'Delete': 111, 'AudioVolumeMute': 113, 'AudioVolumeDown': 114,
    'AudioVolumeUp': 115, 'Power': 116, 'NumpadEqual': 117, 'Pause': 119, 'NumpadComma': 121,
    'Lang1': 122, 'Lang2': 123, 'IntlYen': 124, 'MetaLeft': 125, 'MetaRight': 126,
    'ContextMenu': 127,
    'F13': 183, 'F14': 184, 'F15': 185, 'F16': 186, 'F17': 187, 'F18': 188, 'F19': 189,
    'F20': 190, 'F21': 191, 'F22': 192, 'F23': 193, 'F24': 194,
}
BUTTON_NAMES = (0, 1, 2, 3, 4)  # 浏览器 MouseEvent.button：左、中、右、后退、前进

# uinput
UI_SET_EVBIT = 0x40045564
UI_SET_KEYBIT = 0x40045565
UI_SET_RELBIT = 0x40045566
UI_SET_ABSBIT = 0x40045567
UI_DEV_CREATE = 0x5501
UI_DEV_DESTROY = 0x5502
EV_SYN, EV_KEY, EV_REL, EV_ABS = 0, 1, 2, 3
REL_HWHEEL, REL_WHEEL, REL_WHEEL_HI_RES, REL_HWHEEL_HI_RES = 6, 8, 11, 12
ABS_X, ABS_Y = 0, 1
ABS_MAX = 32767
BUS_VIRTUAL = 0x06
UINPUT_BTN = {0: 0x110, 1: 0x112, 2: 0x111, 3: 0x113, 4: 0x114}  # BTN_LEFT/MIDDLE/RIGHT/SIDE/EXTRA
# struct input_event：timeval(2×long) + type u16 + code u16 + value s32；时间戳由内核填
EVENT_FMT = '<qqHHi' if struct.calcsize('P') == 8 else '<llHHi'


class UInputDev:
    def __init__(self, name, product, keys=(), rels=(), abs_axes=()):
        self.fd = os.open('/dev/uinput', os.O_WRONLY | os.O_NONBLOCK | os.O_CLOEXEC)
        try:
            for ev, bit, codes in ((EV_KEY, UI_SET_KEYBIT, keys), (EV_REL, UI_SET_RELBIT, rels),
                                   (EV_ABS, UI_SET_ABSBIT, abs_axes)):
                if codes:
                    fcntl.ioctl(self.fd, UI_SET_EVBIT, ev)
                    for c in codes:
                        fcntl.ioctl(self.fd, bit, c)
            absmax = [0] * 64
            for a in abs_axes:
                absmax[a] = ABS_MAX
            # struct uinput_user_dev：name[80] + input_id(4×u16) + ff_effects_max + absmax/absmin/absfuzz/absflat[64]
            dev = struct.pack('<80s4HI64i64i64i64i', name.encode(), BUS_VIRTUAL, 0x1209, product, 1, 0,
                              *absmax, *([0] * 64), *([0] * 64), *([0] * 64))
            os.write(self.fd, dev)
            fcntl.ioctl(self.fd, UI_DEV_CREATE)
        except OSError:
            os.close(self.fd)
            raise

    def emit(self, events):
        data = b''.join(struct.pack(EVENT_FMT, 0, 0, t, c, v) for t, c, v in events)
        os.write(self.fd, data + struct.pack(EVENT_FMT, 0, 0, EV_SYN, 0, 0))

    def close(self):
        try:
            fcntl.ioctl(self.fd, UI_DEV_DESTROY)
        finally:
            os.close(self.fd)


class UInputBackend:
    """内核层虚拟键盘 + 绝对坐标指针。整个服务端共用一套（每个页面重建设备会让桌面反复识别新设备）。"""
    name = 'uinput'

    def __init__(self):
        self.kbd = UInputDev('rv-keyboard', 0x5201, keys=range(1, 249))
        try:
            self.ptr = UInputDev('rv-pointer', 0x5202, keys=UINPUT_BTN.values(),
                                 rels=(REL_WHEEL, REL_HWHEEL, REL_WHEEL_HI_RES, REL_HWHEEL_HI_RES),
                                 abs_axes=(ABS_X, ABS_Y))
        except OSError:
            self.kbd.close()
            raise

    def move(self, x, y):
        self.ptr.emit([(EV_ABS, ABS_X, round(x * ABS_MAX)), (EV_ABS, ABS_Y, round(y * ABS_MAX))])

    def button(self, b, down):
        self.ptr.emit([(EV_KEY, UINPUT_BTN[b], 1 if down else 0)])

    def wheel(self, v, h, nv, nh):
        # 高精度滚轮 120 = 一格；同时补发传统滚轮的格数，和真实鼠标一致
        ev = []
        for hi, lo, val, notches in ((REL_WHEEL_HI_RES, REL_WHEEL, v, nv), (REL_HWHEEL_HI_RES, REL_HWHEEL, h, nh)):
            if val:
                ev.append((EV_REL, hi, val))
            if notches:
                ev.append((EV_REL, lo, notches))
        if ev:
            self.ptr.emit(ev)

    def key(self, k, down):
        self.kbd.emit([(EV_KEY, k, 1 if down else 0)])

    def close(self):
        self.kbd.close()
        self.ptr.close()


class XTestBackend:
    """X11 的 XTEST 扩展注入：普通 X 客户端就能用，不需要 input 组。每个页面连一次 X。"""
    name = 'XTEST'
    BTN = {0: 1, 1: 2, 2: 3, 3: 8, 4: 9}  # 左、中、右、后退、前进

    def __init__(self, display, xauth, loop):
        self.x = XConn(display, xauth)
        try:
            self.op = self.x.query_extension(b'XTEST')
        except BaseException:
            self.x.close()
            raise
        if self.op is None:
            self.x.close()
            raise XError('proto', 'X 服务器没有 XTEST 扩展')
        self.x.attach(loop)

    def _fake(self, typ, detail, x=0, y=0):
        # xXTestFakeInputReq，36 字节：type、detail、time、root（0 = 当前屏幕）、rootX、rootY
        self.x.send(struct.pack('<BBHBBxxIIxxxxxxxxhhxxxxxxxB', self.op, 2, 9, typ, detail, 0, 0, x, y, 0))

    def move(self, x, y):
        self._fake(6, 0, round(x * (self.x.width - 1)), round(y * (self.x.height - 1)))  # MotionNotify，绝对坐标

    def button(self, b, down):
        self._fake(4 if down else 5, self.BTN[b])

    def wheel(self, v, h, nv, nh):
        # X11 的滚轮是按钮 4/5（上 / 下）、6/7（左 / 右），一格按一下
        for n, pos_btn, neg_btn in ((nv, 4, 5), (nh, 7, 6)):
            btn = pos_btn if n > 0 else neg_btn
            for _ in range(min(abs(n), 20)):
                self._fake(4, btn)
                self._fake(5, btn)

    def key(self, k, down):
        self._fake(2 if down else 3, k + 8)

    def close(self):
        self.x.close()


class InputSession:
    """一个页面的键鼠状态：按着的键、鼠标键、滚轮余数。页面断开时把按着的都松开。"""

    def __init__(self, backend):
        self.be = backend
        self.keys = set()
        self.btns = set()
        self.wheel_rest = [0, 0]

    def handle(self, m):
        t = m.get('t')
        if t == 'm':
            self.be.move(min(max(float(m['x']), 0.0), 1.0), min(max(float(m['y']), 0.0), 1.0))
        elif t == 'b':
            b = m.get('b')
            if b not in BUTTON_NAMES:
                return
            down = bool(m.get('d'))
            (self.btns.add if down else self.btns.discard)(b)
            self.be.button(b, down)
        elif t == 'w':
            vals = [max(-1200, min(1200, int(m.get('v', 0)))), max(-1200, min(1200, int(m.get('h', 0))))]
            notches = [0, 0]
            for i in (0, 1):
                self.wheel_rest[i] += vals[i]
                notches[i] = int(self.wheel_rest[i] / 120)
                self.wheel_rest[i] -= notches[i] * 120
            if vals[0] or vals[1]:
                self.be.wheel(vals[0], vals[1], notches[0], notches[1])
        elif t == 'k':
            k = CODE2KEY.get(m.get('c'))
            if k is None:
                return
            down = bool(m.get('d'))
            (self.keys.add if down else self.keys.discard)(k)
            self.be.key(k, down)
        elif t == 'release':
            self.release_all()

    def release_all(self):
        try:
            for k in self.keys:
                self.be.key(k, False)
            for b in self.btns:
                self.be.button(b, False)
        except (OSError, XError) as e:
            log('松开按键失败：', e)
        self.keys.clear()
        self.btns.clear()


# ---------------------------------------------------------------------------
# WebSocket（RFC 6455，只实现这里用得上的）

WS_GUID = b'258EAFA5-E914-47DA-95CA-C5AB0DC85B11'
WS_MAX_MSG = 1 << 16  # 浏览器发来的都是很短的 JSON


def _unmask(data, mask):
    n = len(data)
    m = (mask * (n // 4 + 1))[:n]
    return (int.from_bytes(data, 'little') ^ int.from_bytes(m, 'little')).to_bytes(n, 'little')


class WebSocket:
    def __init__(self, reader, writer):
        self.r, self.w = reader, writer
        peer = writer.get_extra_info('peername')
        # TCP 是 (地址, 端口)；Unix socket 的对端没有名字（经 rv-bridge 来的）
        self.peer = f'{peer[0]}:{peer[1]}' if isinstance(peer, tuple) else 'Unix socket'
        self.closing = False  # 已经发过 close 帧
        self.done = False     # TCP 已关

    def _frame(self, op, data):
        n = len(data)
        if n < 126:
            hdr = struct.pack('>BB', 0x80 | op, n)
        elif n < 65536:
            hdr = struct.pack('>BBH', 0x80 | op, 126, n)
        else:
            hdr = struct.pack('>BBQ', 0x80 | op, 127, n)
        # 两次 write 之间没有 await，别的协程插不进来，帧不会交错
        self.w.write(hdr)
        self.w.write(data)

    async def send(self, data):
        """str 发文本帧，bytes 发二进制帧。缓冲区满时等对方读走（对 rv-cap 形成背压）。"""
        if self.closing or self.done:
            return
        self._frame(1, data.encode()) if isinstance(data, str) else self._frame(2, data)
        try:
            await self.w.drain()
        except (ConnectionError, OSError):
            self.abort()

    async def ping(self):
        if not (self.closing or self.done):
            self._frame(9, b'')
            try:
                await self.w.drain()
            except (ConnectionError, OSError):
                self.abort()

    async def close(self, code=1000, reason=''):
        """发 close 帧，等对方回 close（recv 那边收到就关 TCP），2 秒没回就直接关。"""
        if self.closing or self.done:
            return
        self.closing = True
        try:
            self._frame(8, struct.pack('>H', code) + reason.encode()[:120])
            await self.w.drain()
        except (ConnectionError, OSError):
            self.abort()
            return
        asyncio.get_running_loop().call_later(2, self.abort)

    def abort(self):
        if not self.done:
            self.done = True
            try:
                self.w.close()
            except Exception:
                pass

    async def recv(self):
        """返回下一条消息（str / bytes）；连接关了返回 None。"""
        parts, kind = [], None
        while True:
            try:
                b0, b1 = await self.r.readexactly(2)
                n = b1 & 0x7f
                if n == 126:
                    n = struct.unpack('>H', await self.r.readexactly(2))[0]
                elif n == 127:
                    n = struct.unpack('>Q', await self.r.readexactly(8))[0]
                if not b1 & 0x80 or n > WS_MAX_MSG:  # 浏览器发的帧必须带掩码；也不该这么大
                    await self.close(1002 if not b1 & 0x80 else 1009)
                    self.abort()
                    return None
                mask = await self.r.readexactly(4)
                data = _unmask(await self.r.readexactly(n), mask) if n else b''
            except (asyncio.IncompleteReadError, ConnectionError, OSError):
                self.abort()
                return None
            op = b0 & 0x0f
            if op == 8:  # close：对方先发的就原样回一个
                if not self.closing:
                    self.closing = True
                    try:
                        self._frame(8, data[:2])
                        await self.w.drain()
                    except (ConnectionError, OSError):
                        pass
                self.abort()
                return None
            if op == 9:  # ping
                if not self.closing:
                    self._frame(10, data)
                continue
            if op == 10:  # pong
                continue
            if op in (1, 2):
                parts, kind = [data], op
            elif op == 0 and kind is not None:
                parts.append(data)
                if sum(map(len, parts)) > WS_MAX_MSG:
                    await self.close(1009)
                    self.abort()
                    return None
            else:
                continue
            if b0 & 0x80:
                msg = b''.join(parts)
                if kind == 1:
                    return msg.decode(errors='replace')
                return msg


def local_origin(origin):
    # 只接受本机页面发起的 WebSocket，防止别的网站借浏览器连 localhost 注入输入
    if origin is None:
        return True
    for host in ('localhost', '127.0.0.1', '[::1]'):
        if origin == f'http://{host}' or origin.startswith(f'http://{host}:'):
            return True
    return False


def local_host(host):
    # Host 头也要是本机的名字：别人的域名解析到 127.0.0.1（DNS 重绑定）之后，页面和 localhost 就同源了，
    # Origin 检查拦不住它读 GET，所以上传接口两样都查
    return bool(host) and re.match(r'^(localhost|127\.0\.0\.1|\[::1\])(:\d+)?$', host, re.I) is not None


# ---------------------------------------------------------------------------
# 文件上传：浏览器把本机的文件 POST 过来，写进设备的下载目录

UPLOAD_MARGIN = 64 << 20  # 磁盘剩余空间要比文件多出这么多才收，免得把设备盘写满
UPLOAD_CHUNK = 1 << 18
UPLOAD_DRAIN = 16 << 20   # 拒绝上传时，最多把这么多请求体读掉再关连接（直接关的话浏览器收不到拒绝的原因）

HTTP_TEXT = {200: 'OK', 400: 'Bad Request', 403: 'Forbidden', 409: 'Conflict', 411: 'Length Required',
             500: 'Internal Server Error', 507: 'Insufficient Storage'}


class UploadError(Exception):
    def __init__(self, code, msg):
        super().__init__(msg)
        self.code = code


def default_upload_dir():
    """XDG 的“下载”目录（Kylin 上是 ~/下载，deepin / UOS 是 ~/Downloads），读不到就用 ~/Downloads。"""
    home = os.path.expanduser('~')
    conf = os.path.join(os.environ.get('XDG_CONFIG_HOME') or os.path.join(home, '.config'), 'user-dirs.dirs')
    try:
        with open(conf, encoding='utf-8', errors='surrogateescape') as f:
            for line in f:
                m = re.match(r'\s*XDG_DOWNLOAD_DIR\s*=\s*"(.*)"\s*$', line)
                if m:
                    d = m.group(1).replace('$HOME', home)
                    # 设成 $HOME 本身表示这个目录被禁用了
                    if os.path.isabs(d) and os.path.normpath(d) != os.path.normpath(home):
                        return d
    except OSError:
        pass
    return os.path.join(home, 'Downloads')


def split_upload_name(raw):
    """浏览器给的相对路径（百分号编码，/ 分隔，文件夹里的文件带目录）→ 各段。不合法抛 UploadError。"""
    try:
        name = urllib.parse.unquote(raw, errors='strict')
    except UnicodeDecodeError:
        raise UploadError(400, '文件名不是合法的 UTF-8')
    parts = [p for p in name.split('/') if p]  # 开头的 / 和重复的 // 去掉
    if not parts or len(parts) > 32:
        raise UploadError(400, '文件名是空的，或者目录层数太多')
    for p in parts:
        if p in ('.', '..') or '\0' in p or len(p.encode()) > 255:
            raise UploadError(400, f'不能用这个文件名：{p[:60]!r}')
    return parts


class UploadFile:
    """一个正在上传的文件：先写进目标目录里的隐藏临时文件，收完再改成正式名字。
    已有的同名文件、目录都不覆盖，重名的加 " (1)"。方法会阻塞，要放到线程池里调。"""

    def __init__(self, root, parts, mtime):
        self.root = root      # 上传目录
        self.parts = parts    # 相对路径的各段，最后一段是文件名
        self.mtime = mtime    # 秒，None 表示不设
        self.parent = None
        self.tmp = None
        self.fd = None

    def open(self, size):
        os.makedirs(self.root, exist_ok=True)
        root = os.path.realpath(self.root)
        parent = os.path.join(root, *self.parts[:-1])
        try:
            os.makedirs(parent, exist_ok=True)
        except (FileExistsError, NotADirectoryError):
            raise UploadError(409, '上传目录里已经有同名的文件挡在文件夹的位置上了')
        parent = os.path.realpath(parent)
        if parent != root and not parent.startswith(root + os.sep):
            raise UploadError(403, '路径经过指向上传目录外面的符号链接，不收')
        st = os.statvfs(parent)
        free = st.f_bavail * st.f_frsize
        if size + UPLOAD_MARGIN > free:
            raise UploadError(507, f'设备磁盘空间不够：剩 {free >> 20} MB，要 {size >> 20} MB'
                                   f'（另外要留 {UPLOAD_MARGIN >> 20} MB 余量）')
        self.parent = parent
        self.tmp = os.path.join(parent, f'.rv-{os.urandom(4).hex()}.part')
        self.fd = os.open(self.tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_CLOEXEC, 0o666)

    def write(self, data):
        mv = memoryview(data)
        while mv:
            mv = mv[os.write(self.fd, mv):]

    def commit(self):
        """收完了：落盘、设修改时间、改成正式名字，返回最终路径。"""
        os.fsync(self.fd)
        os.close(self.fd)
        self.fd = None
        if self.mtime is not None:
            try:
                os.utime(self.tmp, (self.mtime, self.mtime))
            except OSError:
                pass
        base = self.parts[-1]
        stem, ext = os.path.splitext(base)
        for n in range(10000):
            final = os.path.join(self.parent, base if n == 0 else f'{stem} ({n}){ext}')
            try:
                os.link(self.tmp, final)  # 目标已存在会报 FileExistsError，不会覆盖
            except FileExistsError:
                continue
            except OSError:  # 文件系统不支持硬链接：先看一眼再改名
                if os.path.lexists(final):
                    continue
                os.rename(self.tmp, final)
                self.tmp = None
                return final
            os.unlink(self.tmp)
            self.tmp = None
            return final
        raise UploadError(409, '同名文件太多了')

    def abort(self):
        """没收完（连接断了、写盘出错）：关掉并删掉临时文件。"""
        if self.fd is not None:
            try:
                os.close(self.fd)
            except OSError:
                pass
            self.fd = None
        if self.tmp is not None:
            try:
                os.unlink(self.tmp)
            except OSError:
                pass
            self.tmp = None


# ---------------------------------------------------------------------------
# 服务端

class Server:
    def __init__(self, args):
        self.args = args
        self.current = None
        self.stop = None
        self.exit_code = 0
        self.uinput = None
        self.uinput_err = None
        self.host = socket.gethostname()
        self.upload_ok = not args.view_only
        self.upload_dir = os.path.abspath(os.path.expanduser(args.upload_dir)) if args.upload_dir \
            else default_upload_dir()
        with open(os.path.join(HERE, 'index.html'), 'rb') as f:
            self.index = f.read()

    def quit(self, code=0):
        self.exit_code = code
        if self.stop is not None and not self.stop.done():
            self.stop.set_result(None)

    def cap_cmd(self, backend):
        a = self.args
        cmd = [os.path.join(HERE, 'rv-cap-' + backend), '-r', str(a.fps), '-q', str(a.crf), '-t', str(a.threads),
               '-E', a.encoder]
        if a.size:
            w, _, h = a.size.partition('x')
            if w:
                cmd += ['-w', w]
            if h:
                cmd += ['-h', h]
        if a.no_cursor:
            cmd.append('-n')
        if a.cpu:
            cmd.append('-C')
        return cmd

    def get_uinput(self):
        if self.uinput is None and self.uinput_err is None:
            try:
                self.uinput = UInputBackend()
            except OSError as e:
                self.uinput_err = f'建 uinput 设备失败（{e}），用户要在 input 组'
                log(self.uinput_err)
        return self.uinput

    def open_input(self, target):
        """返回 (InputSession 或 None, 说明)。X11 用 XTEST，不行再试 uinput；treeland 只能 uinput。"""
        if self.args.view_only:
            return None, '服务端以 --view-only 启动，只能看'
        if target.backend == 'x11':
            try:
                be = XTestBackend(target.display, target.xauth, asyncio.get_running_loop())
                return InputSession(be), 'XTEST'
            except XError as e:
                log(f'XTEST 不能用（{e}），改用 uinput')
        be = self.get_uinput()
        if be is None:
            return None, self.uinput_err
        return InputSession(be), 'uinput'

    # ---- HTTP ----
    async def on_conn(self, reader, writer):
        try:
            timeout = 10  # 第一个请求要在 10 秒内发过来
            while True:
                try:
                    head = await asyncio.wait_for(reader.readuntil(b'\r\n\r\n'), timeout)
                except (asyncio.TimeoutError, asyncio.IncompleteReadError, asyncio.LimitOverrunError,
                        ConnectionError, OSError):
                    return
                timeout = 60  # 上传成功的连接留着给下一个文件用（每个连接背后是一个 ssh 会话，握手要时间）
                lines = head.decode('latin-1').split('\r\n')
                parts = lines[0].split(' ')
                if len(parts) < 2:
                    return
                method, path = parts[0], parts[1].split('?')[0]
                hdrs = {}
                for l in lines[1:]:
                    k, sep, v = l.partition(':')
                    if sep:
                        hdrs[k.strip().lower()] = v.strip()
                keep = False
                if path == '/ws':
                    await self.on_ws(reader, writer, hdrs)
                elif path == '/upload' and method == 'POST':
                    keep = await self.on_upload(reader, writer, hdrs)
                elif path == '/upload/info' and method == 'GET':
                    self.on_upload_info(writer, hdrs)
                elif method not in ('GET', 'HEAD'):
                    self.respond(writer, 405, 'Method Not Allowed')
                elif path in ('/', '/index.html'):
                    self.respond(writer, 200, 'OK', self.index, 'text/html; charset=utf-8', head_only=method == 'HEAD')
                elif path == '/favicon.ico':
                    self.respond(writer, 204, 'No Content')
                else:
                    self.respond(writer, 404, 'Not Found', b'Not Found\n')
                try:
                    await writer.drain()
                except (ConnectionError, OSError):
                    return
                if not keep:
                    return
        except asyncio.CancelledError:
            raise  # 服务端退出时被取消；Python 3.7 里它是 Exception 的子类，别当成请求出错
        except Exception as e:
            log('处理请求出错：', repr(e))
        finally:
            writer.close()

    @staticmethod
    def respond(writer, code, text, body=b'', ctype='text/plain; charset=utf-8', head_only=False, keep=False):
        writer.write((f'HTTP/1.1 {code} {text}\r\nContent-Type: {ctype}\r\nContent-Length: {len(body)}\r\n'
                      f'Cache-Control: no-store\r\nConnection: {"keep-alive" if keep else "close"}\r\n\r\n').encode())
        if not head_only:
            writer.write(body)

    @staticmethod
    def respond_json(writer, code, obj, keep=False):
        Server.respond(writer, code, HTTP_TEXT.get(code, 'Error'), json.dumps(obj, ensure_ascii=False).encode(),
                       'application/json; charset=utf-8', keep=keep)

    # ---- 文件上传 ----
    NO_UPLOAD = '服务端以 --view-only 启动，不收文件'
    NOT_LOCAL = '只接受本机页面发来的文件'

    @staticmethod
    def upload_from_local(hdrs):
        if local_host(hdrs.get('host')) and local_origin(hdrs.get('origin')):
            return True
        log('拒绝非本机来源的上传请求：', hdrs.get('host'), hdrs.get('origin'))
        return False

    def on_upload_info(self, writer, hdrs):
        """GET /upload/info：页面上传前用来看能不能传、传到哪、剩多少空间。"""
        if not self.upload_from_local(hdrs):
            self.respond_json(writer, 403, {'ok': False, 'error': self.NOT_LOCAL})
            return
        d = self.upload_dir
        while not os.path.exists(d) and os.path.dirname(d) != d:  # 目录还没建的话看它最近的上一级
            d = os.path.dirname(d)
        try:
            st = os.statvfs(d)
            free = st.f_bavail * st.f_frsize
        except OSError:
            free = None
        self.respond_json(writer, 200, {'ok': True, 'enabled': self.upload_ok, 'reason': '' if self.upload_ok else self.NO_UPLOAD,
                                        'dir': self.upload_dir, 'free': free, 'margin': UPLOAD_MARGIN})

    async def upload_fail(self, reader, writer, code, msg, rest):
        """回错误。请求体还有 rest 字节没读：浏览器还在发，直接关连接它会收不到这条回复，所以先读掉一部分。
        返回 False（这个连接不能再用了）。"""
        log(f'拒绝上传（{code}）：{msg}')
        self.respond_json(writer, code, {'ok': False, 'error': msg})
        budget = min(rest, UPLOAD_DRAIN)
        try:
            await writer.drain()
            while budget > 0:
                chunk = await asyncio.wait_for(reader.read(min(budget, 1 << 16)), 5)
                if not chunk:
                    break
                budget -= len(chunk)
        except (asyncio.TimeoutError, ConnectionError, OSError):
            pass
        return False

    async def on_upload(self, reader, writer, hdrs):
        """POST /upload：请求体是文件内容，X-Rv-Name 是百分号编码的相对路径，X-Rv-Mtime 是修改时间（毫秒）。
        返回这个连接还能不能接着用。"""
        loop = asyncio.get_running_loop()
        try:
            length = int(hdrs.get('content-length', ''))
        except ValueError:
            length = -1
        if length < 0:
            return await self.upload_fail(reader, writer, 411, '需要 Content-Length（不支持分块上传）', 0)
        if not self.upload_from_local(hdrs):
            return await self.upload_fail(reader, writer, 403, self.NOT_LOCAL, length)
        if not self.upload_ok:
            return await self.upload_fail(reader, writer, 403, self.NO_UPLOAD, length)
        mtime = None
        try:
            ms = float(hdrs.get('x-rv-mtime', ''))
            if 0 < ms < 32503680000000:  # 到 3000 年
                mtime = ms / 1000
        except ValueError:
            pass
        try:
            parts = split_upload_name(hdrs.get('x-rv-name', ''))
        except UploadError as e:
            return await self.upload_fail(reader, writer, e.code, str(e), length)
        up = UploadFile(self.upload_dir, parts, mtime)
        rel = '/'.join(parts)
        t0 = time.monotonic()
        try:
            try:
                await loop.run_in_executor(None, up.open, length)
            except UploadError as e:
                return await self.upload_fail(reader, writer, e.code, str(e), length)
            except OSError as e:
                code = 400 if e.errno == errno.ENAMETOOLONG else 500
                return await self.upload_fail(reader, writer, code, f'设备上创建文件失败：{e.strerror}', length)
            remaining = length
            while remaining:
                try:
                    chunk = await asyncio.wait_for(reader.read(min(UPLOAD_CHUNK, remaining)), 60)
                except (asyncio.TimeoutError, ConnectionError, OSError):
                    chunk = b''
                if not chunk:
                    log(f'上传中断：{rel}（还差 {remaining} 字节）')
                    return False
                try:
                    await loop.run_in_executor(None, up.write, chunk)
                except OSError as e:
                    return await self.upload_fail(reader, writer, 500, f'写入设备失败：{e.strerror}', remaining - len(chunk))
                remaining -= len(chunk)
            try:
                final = await loop.run_in_executor(None, up.commit)
            except UploadError as e:
                return await self.upload_fail(reader, writer, e.code, str(e), 0)
            except OSError as e:
                return await self.upload_fail(reader, writer, 500, f'保存文件失败：{e.strerror}', 0)
        finally:
            up.abort()  # 成功时什么都不剩，没成功的删掉临时文件
        dt = max(time.monotonic() - t0, 1e-3)
        log(f'收到文件 {rel}（{length} 字节，{length / dt / 1e6:.1f} MB/s）→ {final}')
        self.respond_json(writer, 200, {'ok': True, 'path': final, 'size': length}, keep=True)
        return True

    async def on_ws(self, reader, writer, hdrs):
        key = hdrs.get('sec-websocket-key')
        if hdrs.get('upgrade', '').lower() != 'websocket' or not key:
            self.respond(writer, 400, 'Bad Request', b'WebSocket only\n')
            return
        if not local_origin(hdrs.get('origin')):
            log('拒绝非本机来源的连接：', hdrs.get('origin'))
            self.respond(writer, 403, 'Forbidden', b'Forbidden\n')
            return
        accept = base64.b64encode(hashlib.sha1(key.encode() + WS_GUID).digest()).decode()
        writer.write(('HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
                      f'Sec-WebSocket-Accept: {accept}\r\n\r\n').encode())
        ws = WebSocket(reader, writer)
        try:
            await self.session(ws)
        finally:
            ws.abort()

    # ---- 一个页面 ----
    async def session(self, ws):
        old, self.current = self.current, ws
        if old is not None:
            log('新窗口连上，断开旧窗口')
            await old.close(4000, 'replaced')
        peer = ws.peer
        try:
            await self._session(ws, peer)
        finally:
            if self.current is ws:
                self.current = None

    async def notice(self, ws, msg, sticky=True):
        await ws.send(json.dumps({'type': 'notice', 'msg': msg, 'sticky': sticky}, ensure_ascii=False))

    async def _session(self, ws, peer):
        target, backend, why = detect(self.args.backend)
        if target is None:
            log(f'浏览器连上（{peer}），但', no_display_msg(backend, why))
            if why == 'noperm':
                # 用户会话没了、回到了登录界面。退出让 rv-go.ps1 请求授权后重启服务端，浏览器会自己重连
                msg = '设备回到了登录界面，需要重新授权：到 rv-go 窗口输入设备的 sudo 密码，授权后这里会自动连上'
            else:
                msg = no_display_msg(backend, why) + '。这里每隔几秒自动重试'
            await self.notice(ws, msg)
            await ws.close(4002, why or 'none')
            if why == 'noperm':
                self.quit(EXIT_NOPERM)
            return
        cmd = self.cap_cmd(target.backend)
        if not os.path.exists(cmd[0]):
            msg = f'设备上还没编好 {os.path.basename(cmd[0])}（现在的画面是{target.desc}），先在设备上运行 {HERE}/setup.sh'
            log(msg)
            await self.notice(ws, msg)
            await ws.close(4003, 'no rv-cap')
            return

        inp, inp_desc = self.open_input(target)
        log(f'浏览器连上（{peer}），采集{target.desc}；键鼠：{inp_desc if inp else "不能控制（" + inp_desc + "）"}')
        log('启动', ' '.join(cmd))
        proc = await asyncio.create_subprocess_exec(*cmd, stdin=asyncio.subprocess.PIPE,
                                                    stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE,
                                                    env=dict(os.environ, **target.env))
        await ws.send(json.dumps({'type': 'hello', 'host': self.host, 'user': me(), 'backend': target.backend,
                                  'desc': target.desc, 'control': inp is not None, 'input': inp_desc},
                                 ensure_ascii=False))
        if inp is None:
            await self.notice(ws, f'只能看不能控制：{inp_desc}', sticky=False)

        last_err = ['']

        async def errs():
            # rv-cap 的日志转到这里的输出，最后一行留着：它异常退出时告诉页面原因
            while True:
                line = await proc.stderr.readline()
                if not line:
                    return
                s = line.decode(errors='replace').rstrip()
                if s:
                    last_err[0] = s
                    log('  ' + s)

        async def pump():
            try:
                while True:
                    hdr = await proc.stdout.readexactly(8)
                    typ, flags, _, length = struct.unpack('>BBHI', hdr)
                    data = await proc.stdout.readexactly(length)
                    if typ == 3:
                        # 等亮屏之类的状态：每个 rv-cap 进程对每种状态只发一次；画面出来（config）时页面会清掉
                        await self.notice(ws, data.decode(errors='replace').strip(), sticky=bool(flags & 1))
                    elif typ == 1:
                        await ws.send(data.decode())
                    elif typ == 2:
                        # send() 在缓冲区满时会等，rv-cap 随之阻塞在写管道上，自然限速
                        await ws.send(bytes([flags]) + data)
            except asyncio.IncompleteReadError:
                code = await proc.wait()
                await err_task
                log(f'rv-cap 退出（{code}）')
                if code == EXIT_UNSUPPORTED:
                    await self.notice(ws, '这个桌面不支持采集：' + (last_err[0] or '缺 wlr-screencopy 等协议'))
                elif code != 0 and not ws.closing:
                    await self.notice(ws, f'采集程序退出了（{code}）：{last_err[0]}。稍后自动重试')
                await ws.close(4001, f'rv-cap exit {code}')

        async def keepalive():
            while True:
                await asyncio.sleep(20)
                await ws.ping()

        err_task = asyncio.ensure_future(errs())
        pump_task = asyncio.ensure_future(pump())
        ka_task = asyncio.ensure_future(keepalive())
        is_x11 = target.backend == 'x11'
        last_act = 0.0
        try:
            while True:
                msg = await ws.recv()
                if msg is None:
                    break
                if not isinstance(msg, str):
                    continue
                try:
                    m = json.loads(msg)
                except ValueError:
                    continue
                if not isinstance(m, dict):
                    continue
                t = m.get('t')
                if t == 'kf':
                    self.to_cap(proc, b'k')
                    continue
                if inp is None:
                    continue
                if is_x11 and t != 'release':
                    # 告诉 rv-cap-x11 有操作，从低频读屏切回全速（最多 0.2 秒说一次）
                    now = time.monotonic()
                    if now - last_act > 0.2:
                        last_act = now
                        self.to_cap(proc, b'a')
                try:
                    inp.handle(m)
                except (OSError, XError, ValueError, KeyError, TypeError) as e:
                    log('注入输入失败：', e)
        finally:
            if inp is not None:
                inp.release_all()
                if isinstance(inp.be, XTestBackend):
                    inp.be.close()
            ka_task.cancel()
            pump_task.cancel()
            if proc.returncode is None:
                try:
                    proc.stdin.close()
                except Exception:
                    pass
                try:
                    await asyncio.wait_for(proc.wait(), 3)
                except asyncio.TimeoutError:
                    proc.kill()
                    await proc.wait()
            try:
                await asyncio.wait_for(err_task, 1)
            except (asyncio.TimeoutError, asyncio.CancelledError):
                err_task.cancel()
            log(f'浏览器断开（{peer}）')

    @staticmethod
    def to_cap(proc, b):
        if proc.returncode is None:
            try:
                proc.stdin.write(b)
            except (ConnectionError, OSError, RuntimeError):
                pass

    async def run(self):
        a = self.args
        loop = asyncio.get_running_loop()
        stop = self.stop = loop.create_future()
        for s in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
            loop.add_signal_handler(s, self.quit)
        # ssh 没分配终端时断线收不到 SIGHUP，只会看到 stdin（管道 / 套接字）EOF，这时也退出
        mode = os.fstat(0).st_mode
        if stat.S_ISFIFO(mode) or stat.S_ISSOCK(mode):
            def on_stdin():
                try:
                    data = os.read(0, 4096)
                except OSError:
                    data = b''
                if not data:
                    loop.remove_reader(0)
                    self.quit()
                    log('标准输入关闭（SSH 断开？），退出')
            loop.add_reader(0, on_stdin)
        try:
            if a.unix:
                # Unix socket 只有自己能连（0600），同机的其他用户连不上。rv-go.ps1 用这种方式：
                # 有的系统 sshd 配了 PermitOpen none，ssh -L 转发（转到 TCP 端口或 Unix socket 都算）被拒，
                # 它就借 ssh 会话跑 rv-bridge.py，经标准输入输出接到这个 socket
                if os.path.exists(a.unix) and socket_state(a.unix) != 'ok':
                    os.unlink(a.unix)
                old_umask = os.umask(0o177)
                try:
                    server = await asyncio.start_unix_server(self.on_conn, a.unix)
                finally:
                    os.umask(old_umask)
                where = a.unix
            else:
                server = await asyncio.start_server(self.on_conn, a.listen, a.port, reuse_address=True)
                where = f'{a.listen}:{a.port}'
        except OSError as e:
            log(f'监听 {a.unix or f"{a.listen}:{a.port}"} 失败：{e}')
            return 1
        target, backend, why = detect(a.backend)
        log(f'监听 {where}；当前画面：' + (target.desc if target else no_display_msg(backend, why)))
        log('文件上传到 ' + self.upload_dir if self.upload_ok else '--view-only：不收上传的文件')
        if a.unix:
            log('浏览器经 Windows 上的 rv-go.ps1 连过来（每个连接一个 ssh 会话跑 rv-bridge.py）')
        else:
            log(f'Windows 上执行：ssh -N -L 8765:127.0.0.1:{a.port} {me()}@<本机 IP>，'
                '然后用 Chrome/Edge 打开 http://localhost:8765')
        if not a.unix and a.listen not in ('127.0.0.1', 'localhost', '::1'):
            log('警告：监听的不是本机回环地址，同网段的人都能连上并控制这台机器')
        try:
            await stop
        finally:
            server.close()
            if a.unix:
                try:
                    os.unlink(a.unix)
                except OSError:
                    pass
            if self.current is not None:
                await self.current.close(1001, 'server stop')
            await asyncio.sleep(0.2)
            if self.uinput is not None:
                self.uinput.close()
        return self.exit_code


def main():
    p = argparse.ArgumentParser(description='远程查看 / 控制服务端（X11 / treeland）')
    p.add_argument('--listen', default='127.0.0.1', help='监听地址（默认 127.0.0.1，经 SSH 隧道访问）')
    p.add_argument('--port', type=int, default=8765)
    p.add_argument('--unix', metavar='PATH', help='改为监听这个 Unix socket（只有自己能连，rv-go.ps1 用这个）')
    p.add_argument('--backend', choices=('auto', 'x11', 'wlr'), default='auto',
                   help='采集后端：x11（MIT-SHM）、wlr（treeland + dmabuf）；默认自动判断')
    p.add_argument('--size', default='', help='编码尺寸，如 1920x1080、1440x（按比例）；默认原尺寸，超过 2560×1600 的减半')
    p.add_argument('--fps', type=int, default=30, help='最大帧率（画面不变时不出帧）')
    p.add_argument('--crf', type=int, default=23,
                   help='画质，越小越清晰、码率越高（x264 的 crf；VA-API 硬件编码用固定量化 crf-3，清晰度相当）')
    p.add_argument('--encoder', choices=('auto', 'x264', 'va'), default='auto',
                   help='H.264 编码器：va（显卡 VA-API 硬件编码）、x264（CPU）；默认有 VA-API 就用，开不了退回 x264')
    p.add_argument('--threads', type=int, default=4)
    p.add_argument('--no-cursor', action='store_true', help='画面里不叠加远端光标')
    p.add_argument('--cpu', action='store_true', help='（treeland）缩放和颜色转换不用 GPU')
    p.add_argument('--view-only', action='store_true', help='只能看，不接受键鼠，也不收上传的文件')
    p.add_argument('--upload-dir', metavar='DIR',
                   help='页面上传的文件放在这里（默认是桌面环境的“下载”目录，没有就用 ~/Downloads）')
    p.add_argument('--probe', action='store_true',
                   help=f'只检查现在能不能采集就退出：0 能，{EXIT_NOPERM} 在 treeland 登录界面但没权限，'
                        f'{EXIT_NONE} 现在没有能采集的画面，{EXIT_UNSUPPORTED} 不支持这种桌面')
    p.add_argument('--which', action='store_true', help='输出该用哪个采集后端（x11 / wlr）就退出，给 setup.sh 用')
    p.add_argument('--scan-xauth', metavar='N', help=argparse.SUPPRESS)  # 内部用，见 scan_xauth_subprocess
    args = p.parse_args()

    if args.scan_xauth:
        for a in scan_xauth(args.scan_xauth):
            print(a)
        return

    if args.which or args.probe:
        target, backend, why = detect(args.backend)
        if args.which:
            print(backend)
            return
        if target is None:
            print(no_display_msg(backend, why))
            sys.exit(EXIT_NOPERM if why == 'noperm' else EXIT_UNSUPPORTED if why == 'wayland' else EXIT_NONE)
        cap = os.path.join(HERE, 'rv-cap-' + target.backend)
        if os.path.exists(cap):
            r = subprocess.run([cap, '-c'], env=dict(os.environ, **target.env), stdout=subprocess.DEVNULL,
                               stderr=subprocess.PIPE, universal_newlines=True)
            if r.returncode != 0:
                print(f'{target.desc}：采集检查没通过：{r.stderr.strip()}')
                sys.exit(EXIT_UNSUPPORTED if r.returncode == EXIT_UNSUPPORTED else EXIT_NONE)
        print(f'能采集：{target.desc}')
        return

    if not os.path.exists(os.path.join(HERE, 'index.html')):
        sys.exit('找不到 index.html，rv-server.py 要和它放在一起')
    sys.exit(asyncio.run(Server(args).run()))


if __name__ == '__main__':
    main()
