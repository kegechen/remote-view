# remote-view：在 Windows 浏览器里远程查看 / 控制 Linux 桌面

给一个 IP，Windows 这边自动 SSH 过去、复制文件、编译、启动服务，然后用浏览器看设备的屏幕，并且可以用键鼠控制。
设备上不用装任何服务，也不开新端口，所有流量走 SSH。

| 桌面 | 采集方式 | 键鼠 | 实测设备 |
|---|---|---|---|
| X11（Kylin V10、UOS、deepin 20 等） | MIT-SHM 读屏（`XShmGetImage`）+ XFixes 光标 | XTEST（不行就 uinput） | Kylin V10 SP1，D2000，3840×2160 |
| deepin 25 treeland（Wayland） | wlr-screencopy + **dmabuf**，GPU 缩放 / 转换颜色 | uinput | L540（Mali-G78），2160×1440 |

X11 没有 dmabuf 截屏协议，只能让 X 服务器把整屏拷到共享内存里，所以 X11 后端不是 dmabuf。

H.264 编码：设备有显卡 VA-API 驱动就用**显卡硬件编码**（Kylin 上的 AMD RX550 实测，CPU 占用减半以上），
开不了（比如 L540 的 Mali 没有 VA-API 驱动）自动退回 x264，浏览器那边不用管。

## 用法

Windows 上（要有 OpenSSH 客户端；Win10/11 自带）：

```
rv-go.cmd                                双击也行：列出连过的设备选一个，或输入新地址
rv-go.cmd 192.168.1.100                  新设备会问用户名
rv-go.cmd user@192.168.1.100 --fps 15    地址后面的参数原样传给服务端
```

第一次连某台设备时：

1. 还不能免密登录的，输一次设备的登录密码，把本机公钥加到设备上（本机没有密钥会先生成一个 ed25519）。
2. 把 `device/` 复制到设备的 `~/.local/share/remote-view/`（之后按 sha256 比对，变了才复制）。
3. 在设备上编译采集程序。缺头文件先用 `apt-get download` 把开发包解到 `deps/`，**不用 sudo、不装到系统里**；
   只有缺 gcc、make、运行库这类非装不可的，才会请你输入 sudo 密码 `apt-get install`。
4. 启动服务端，就绪后自动用默认浏览器打开 `http://localhost:8765`（要用 Chrome / Edge，靠 WebCodecs 解码）。

关闭窗口或 Ctrl+C 停止，设备上的服务端会跟着退出。

环境变量：`RV_PORT` 换本机端口（默认 8765，占用时自动往后找）；`RV_NO_BROWSER=1` 不自动开浏览器。

服务端常用参数（`python3 device/rv-server.py -h` 看全部）：

| 参数 | 说明 |
|---|---|
| `--size 1920x1080` / `--size 1440x` | 编码尺寸。默认原尺寸，超过 2560×1600（比如 4K）的自动减半 |
| `--fps 30` | 最大帧率，画面不变时不出帧 |
| `--crf 23` | 画质，越小越清晰、码率越高。x264 用它当 crf；显卡编码用固定量化 crf−3（清晰度相当） |
| `--encoder auto\|x264\|va` | 编码器。默认 auto：VA-API 能开就用显卡，不能就 x264；`va` 开不了直接报错 |
| `--view-only` | 只看不控，也不收上传的文件 |
| `--upload-dir DIR` | 上传的文件放哪。默认是桌面环境的“下载”目录（读 `~/.config/user-dirs.dirs`，Kylin 是 `~/下载`，deepin / UOS 是 `~/Downloads`），没有就用 `~/Downloads` |
| `--backend x11\|wlr` | 不自动判断，指定采集后端 |
| `--no-cursor` | 画面里不叠加远端光标 |

页面上：勾掉“控制”只看；“锁屏”发 Super+L（deepin、UOS、Kylin 默认都是这个快捷键）；“刷新”请求关键帧；
“截屏”直接下载当前画面的 PNG；“录屏”开始计时，点击结束直接把收到的 H.264 码流封装为 MP4 下载（不二次编码）；
“全屏”时会锁定键盘，Alt+Tab、Win 键之类也发给设备。

### 把本机的文件传到设备

**把文件或文件夹直接拖进页面**，或者点工具栏的“上传”选文件。文件会放到设备的“下载”目录（鼠标悬停在“上传”上能看到具体路径），
右下角显示进度、速度，能点 × 取消。

- 文件夹会保留目录层级（空文件夹不传）；一次拖多个也行，按顺序一个一个传。
- **不会覆盖**设备上已有的文件，重名的自动改成 `a (1).txt`、`a (2).txt`……，传完时会提示有几个被改名。
- 先写成隐藏的临时文件（`.rv-xxxx.part`），收完 `fsync` 再改成正式名字，所以传到一半断线、取消，设备上不会留下残缺的文件；保留本机文件的修改时间。
- 设备磁盘剩余空间不够（文件大小 + 64 MB 余量）会在开传前就拒绝。
- `--view-only` 时按钮是灰的，服务端也不收。

**为什么不用 scp / rsync**：rsync 在 Windows 上没有，设备上也不一定装；scp 是命令行工具，而且新版 OpenSSH 的 scp 默认走 sftp 子系统，
有的安全基线会把它关掉。这里直接复用页面和设备之间那条通道（见下面“工作原理”）：上传是对设备上 rv-server 的 `POST /upload`，
和画面一样经 `rv-bridge.py` 走 ssh 的标准输入输出，不需要新端口、新密码、新依赖。上传用单独的连接（背后是单独的 ssh 会话），
不占用传画面的那条；一批文件复用同一个连接，不用每个文件重新握手。速度取决于本机到设备的链路，ssh 本身的吞吐就是上限
（Wi-Fi 下和画面共用带宽，传大文件时画面可能变卡）。

## 工作原理

```
浏览器 ──TCP──> rv-go.ps1 里的本机代理 ──ssh 会话──> rv-bridge.py ──Unix socket──> rv-server.py ──> rv-cap-x11 / rv-cap-wlr
         (localhost:8765)        每个连接一个 ssh exec      (stdin/stdout)      (~/.local/share/remote-view/rv.sock)
```

- **为什么不用 `ssh -L`**：Kylin V10 的安全基线在 sshd 里配了 `PermitOpen none`，所有本地转发都被拒，
  转到 TCP 端口和 Unix socket 都不行（OpenSSH 8.2 的 streamlocal 转发也受它管）。
  所以本机起一个小代理，浏览器每连一次就开一个 `ssh 设备 python3 rv-bridge.py rv.sock`，
  经标准输入输出接到服务端。总会提前开好一个 ssh 等着，打开页面不用等握手。
- 服务端只监听 `0600` 的 Unix socket，同机的其他用户连不上。页面只接受 `localhost` 来源的 WebSocket；
  上传接口还要求 `Host` 头也是本机的名字（防 DNS 重绑定，别人的网页借浏览器往设备写文件），文件名里的 `..`、
  指向上传目录外面的符号链接一律拒绝。
- `rv-cap-*` 采集 + 编码，H.264（Constrained Baseline、无 B 帧；显卡 VA-API 或 x264 ultrafast/zerolatency）经 stdout 交给 `rv-server.py`，
  再经 WebSocket 发给浏览器；浏览器用 WebCodecs 解码画到 canvas，键鼠事件发回来注入。
- `rv-server.py` 只用 Python 标准库（3.7+），WebSocket 是自己实现的（Kylin 自带的 websockets 8.1 太老）。

### 采集后端

- **x11**（`cap-x11.c`）：MIT-SHM 双缓冲读整屏，和上一帧逐字节比较判断画面变没变（ukui-kwin 下 X Damage
  每帧都报整屏变化，没法用）。画面静止时降到每秒读 5 次；浏览器那边一有键鼠操作（服务端发 `a`）立刻恢复全速。
  X 认证依次试 `$XAUTHORITY`、`~/.Xauthority`、gdm/lightdm 的路径、扫描用户进程环境变量里的 `XAUTHORITY`、无认证。
- **wlr**（`cap-wlr.c`）：treeland 的 wlr-screencopy 拷到 dmabuf，Mali GPU 上缩放并转成 I420。
  能看 treeland 的锁屏；注销后的登录界面要 sudo 给 `/run/treeland` 加 ACL（rv-go 会提示，重启失效，`--revoke` 撤销）。
- 公共部分（`rv-enc.c`）：参数、颜色转换（NEON、BT.709 limited）、编码线程、输出协议。
  4K 源默认减半时走专门的 2×2 平均路径。

### 显卡硬件编码（`venc-va.c`）

- 编译：设备上有 `va/va_drm.h`（系统里或 `deps/`）和 `libva.so.2`、`libva-drm.so.2` 才编进去（`-DHAVE_VAAPI`），
  否则只有 x264。有渲染节点和 libva 运行库、只缺头文件时，setup.sh 免 sudo 取一次 `libva-dev`
  （取过会留 `deps/.libva-tried`，以后不再试；装了 libva-dev 想重试就删掉它）。
- 运行：依次试 `/dev/dri/renderD128…`（`RV_VA_DEVICE` 可指定），要能编 Constrained Baseline 才用；
  I420 转 NV12 后 `vaPutImage` 上传，1 个参考帧、固定量化。日志里会写用的哪个驱动、qp 多少。
- 流水线：最多 2 帧同时在显卡上编（Mesa 的 VCE 有两个编码实例能并行），提交完马上把图还给采集线程。
- **SPS 补 VUI**：Mesa 20 的 VCE 写的 SPS 没有 VUI，Chrome 的解码器不知道没有重排序，会扣着前几帧不出图，
  画面静止时就一直黑屏。所以每个 IDR 都把 SPS 换成补了 VUI 的版本（`max_num_reorder_frames=0`、BT.709 limited）；
  驱动自己写了 VUI 的原样保留。

### 文件

| 文件 | 作用 |
|---|---|
| `rv-go.ps1` / `rv-go.cmd` | Windows 一键入口（ps1 必须是带 BOM 的 UTF-8，cmd 只能是 ASCII） |
| `device/setup.sh` | 判断后端、检查依赖、编译；最后一行 `RV-SETUP ok\|need\|fail` 给 rv-go 看 |
| `device/fetch-dev.sh` | 免 sudo 取开发包：`apt-get download` + `dpkg -x` 到 `deps/root` |
| `device/run.sh` | 设备上启动服务端（先跑 setup.sh、清掉残留的服务端） |
| `device/rv-server.py` | HTTP + WebSocket 服务端、桌面探测、键鼠注入（XTEST / uinput）、文件上传（`/upload`） |
| `device/rv-bridge.py` | 标准输入输出 ↔ Unix socket |
| `device/rv-enc.c` `rv-enc.h` | 编码公共部分 |
| `device/venc-va.c` `venc-va.h` | VA-API 显卡 H.264 编码（`make va-bench` 编出单独的测速程序） |
| `device/cap-x11.c` / `cap-wlr.c` `gpu-conv.c` | 两个采集后端 |
| `device/index.html` | 浏览器页面 |

## 性能（实测）

Kylin V10，飞腾 D2000 + AMD RX550（Mesa 20.0.8），3840×2160 → 1920×1080 编码：

- 画面一直在变时约 20 帧/秒，瓶颈是 X 服务器读 4K 整屏（读屏 12～34 ms、比较 4.5～11 ms），换编码器帧率不变。
- 同样的动态画面，显卡编码 rv-cap 约 54% CPU，x264 约 140% CPU。
- 显卡编码每帧：转 NV12 + 上传 5.8 ms、提交 0.3 ms、等硬件出码流约 35 ms（硬件本身的速度，显卡空闲多久都一样）；
  单独测速最快约 34 帧/秒。
- 画质：同一组桌面帧上逐像素对比，qp 20 的清晰度和 x264 crf 23 相当，码流约为 x264 的一半；
  qp 26 时码流只有 x264 的 1/3，但文字和细节明显发糊。
- 画面静止时不出帧，带宽接近 0。

L540，treeland 2160×1440：约 23～30 帧/秒，GPU 转换，x264 编码（Mali 没有 VA-API 驱动）。

## 已知限制和坑

- **X11 看不了登录界面**（lightdm 的 X 服务器是另一个用户的，没有它的认证）。锁屏能不能看取决于锁屏程序，Kylin 上还没测。
- X11 下有人在本地用 Wayland 会话时（loginctl 里 active 的是 wayland），X11 后端不会去抓后台的 X 画面，会报不支持。
- **Kylin 的 KySec 进程保护**：一个进程只要读过别的进程的 `/proc/<pid>/environ`，就会被标记成受保护，
  之后从别的 SSH 会话 `kill` 它会报“不允许的操作”。所以扫描 XAUTHORITY 放在子进程里做，服务端自己不读。
  真遇到杀不掉的残留进程：`loginctl kill-session <会话号> --signal=SIGKILL`（`terminate-session` 没用）。
- 设备 sshd 必须允许执行命令（`ssh 设备 命令`）；不需要端口转发、X11 转发。
- Mesa 20 的 radeonsi 不支持 `vaDeriveImage`，每次连接日志里会有一行“改用 vaPutImage”，正常。
- 显卡编码的编码预设是 Mesa 写死的（运动搜索范围等），VA-API 调不了；要更清晰就调小 `--crf`。
- 本机强行结束 rv-go（不是关窗口 / Ctrl+C）时，Kylin 的 sshd 没开 ClientAlive，可能察觉不到断线，
  服务端会挂着；下次连接时 run.sh 会先把它清掉。
- 首次输 sudo 密码时注意：deepin 的 `pam_deepin_authentication` 连续输错会锁账户，rv-go 剩 1 次时会停下不再试。
- Windows PowerShell 5.1 的坑：脚本要 BOM；传不了空字符串参数（生成密钥用 ProcessStartInfo）；
  管道会把二进制当文本改坏（上传时自己把 tar 的输出接到 ssh 的输入）。

## 手动用法（sshd 允许端口转发时）

```
ssh -t -L 8765:127.0.0.1:8765 user@设备 ~/.local/share/remote-view/run.sh
```

然后打开 `http://localhost:8765`。
