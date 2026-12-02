# rv-go.ps1：在 Windows 上一键远程查看 / 控制 Linux 桌面（说明见 README.md）
#   支持 X11 桌面（Kylin、UOS、deepin 20 等）和 deepin 25 的 treeland（比如 L540）。
#
# 用法（在 PowerShell 里，或者双击 rv-go.cmd）：
#   .\rv-go.ps1                              列出连过的设备选一个，或者输入新地址
#   .\rv-go.ps1 192.168.1.100                连过的记得用户名；新设备会问
#   .\rv-go.ps1 user@192.168.1.100 --fps 15  地址后面的参数原样传给服务端（--size、--crf、--encoder、--backend 等）
#   .\rv-go.ps1 user@192.168.1.101 --revoke  （treeland）撤销登录界面的访问授权后退出
# 本机端口默认 8765，被占用就自动往后找；也可以先设 $env:RV_PORT。设了 $env:RV_NO_BROWSER 就不自动开浏览器。
#
# 做的事：
#   0. 检查 SSH 免密登录。没配过的，问一次设备的登录密码，把本机公钥加到设备上（本机没有密钥就先生成）
#   1. 比对本机 device\ 和设备上 ~/.local/share/remote-view 的文件（sha256），没有或不一致就打包复制过去
#   2. 在设备上跑 setup.sh：判断桌面是 X11 还是 treeland、补依赖、编译 rv-cap。
#      缺头文件先不用 sudo 下载开发包解到本目录；还缺（比如没装 gcc）才请你输入 sudo 密码，用 apt 安装缺的包
#   3. 看屏幕上现在是什么。treeland 注销后的登录界面要 sudo 授权（ACL，重启后失效），X11 的登录界面看不了
#   4. 在设备上启动服务端，本机开一个转发代理，就绪后用默认浏览器打开 http://localhost:端口
# 浏览器到设备的连接不用 ssh -L 端口转发：有的系统（Kylin V10 安全基线）sshd 配了 PermitOpen none，
# 端口转发全被拒。所以本机代理每接到一个浏览器连接，就借一个 ssh 会话在设备上跑 rv-bridge.py，
# 经它的标准输入输出转到服务端的 Unix socket（只有登录用户能连）。总会提前开好一个，打开页面不用等 SSH 握手。
#
# 密码只经 ssh 的标准输入交给设备上的 sudo -S，不进命令行、不落盘、不留在脚本变量里。
# 关闭窗口或按 Ctrl+C 停止。不在交互终端里运行时（输入输出被重定向），会自己开一个新的 PowerShell 窗口来跑。
#
# 本文件必须存成带 BOM 的 UTF-8：Windows PowerShell 5.1 把无 BOM 的文件当 GBK 读，中文会乱、甚至语法出错。

$ErrorActionPreference = 'Continue'
$Here = $PSScriptRoot
$DeviceDir = Join-Path $Here 'device'
$RemoteDir = '.local/share/remote-view'
$Files = @('Makefile', 'rv-enc.c', 'rv-enc.h', 'venc-va.c', 'venc-va.h', 'cap-x11.c', 'cap-wlr.c', 'gpu-conv.c', 'gpu-conv.h',
           'fetch-dev.sh', 'setup.sh', 'run.sh', 'rv-server.py', 'rv-bridge.py', 'index.html',
           'protocols/wlr-screencopy-unstable-v1.xml', 'protocols/linux-dmabuf-unstable-v1.xml')
$ConfDir = Join-Path $env:LOCALAPPDATA 'remote-view'
$HistFile = Join-Path $ConfDir 'targets.txt'

# 和 rv-server.py 里的退出码对应
$EXIT_NOPERM = 3
$EXIT_NONE = 4
$EXIT_UNSUPPORTED = 5

# 用 root 执行的脚本：经 sh -c '...' 传过去，所以里面不能有单引号、双引号和反斜杠。
# 先输出 RV-ROOT，用来区分“sudo 没通过”和“脚本本身失败”。$SUDO_USER 是 ssh 登录的用户。
$GrantScript = 'set -e; echo RV-ROOT; u=${SUDO_USER:?}; d=/run/treeland; [ -d $d ] || exit 4; n=0; ' +
               'for s in $d/wayland-[0-9]; do [ -S $s ] || continue; setfacl -m u:${u}:rw $s; n=$((n+1)); done; ' +
               '[ $n -gt 0 ] || exit 5; setfacl -m u:${u}:x $d; echo RV-OK'
$RevokeScript = 'echo RV-ROOT; u=${SUDO_USER:?}; for f in /run/treeland /run/treeland/wayland-[0-9]; do ' +
                '[ -e $f ] && setfacl -x u:${u} $f; done; echo RV-OK'

function Say($msg, $color = 'Gray') { Write-Host $msg -ForegroundColor $color }
function Step($msg) { Write-Host ''; Write-Host $msg -ForegroundColor Cyan }
function Fail($msg) { Write-Host $msg -ForegroundColor Red }
function SayIndented($text, $color = 'DarkGray') {
	foreach ($l in ("$text" -split "`n")) { if ($l.Trim()) { Say "    $($l.TrimEnd())" $color } }
}

# ---- 连过的设备 ----
function Get-History {
	if (-not (Test-Path -LiteralPath $HistFile)) { return @() }
	return @(Get-Content -LiteralPath $HistFile -Encoding UTF8 | Where-Object { $_ -match '^[^@\s]+@\S+$' })
}
function Save-History([string]$t) {
	if (-not (Test-Path -LiteralPath $ConfDir)) { New-Item -ItemType Directory -Path $ConfDir -Force | Out-Null }
	$list = @($t) + @(Get-History | Where-Object { $_ -ne $t }) | Select-Object -First 10
	Set-Content -LiteralPath $HistFile -Value $list -Encoding UTF8
}

# ---- 参数 ----
$rest = @($args)
$spawned = $false
if ($rest.Count -gt 0 -and $rest[0] -eq '--spawned') {
	$spawned = $true
	$rest = @($rest | Select-Object -Skip 1)
}
$Target = ''
if ($rest.Count -gt 0 -and -not "$($rest[0])".StartsWith('-')) {
	$Target = "$($rest[0])"
	$rest = @($rest | Select-Object -Skip 1)
}
$Revoke = $rest -contains '--revoke'
$ServerArgs = @($rest | Where-Object { "$_" -ne '--revoke' } | ForEach-Object { "$_" })
$Backend = ''
for ($i = 0; $i -lt $ServerArgs.Count; $i++) {
	if ($ServerArgs[$i] -eq '--backend' -and $i + 1 -lt $ServerArgs.Count) { $Backend = $ServerArgs[$i + 1] }
	elseif ($ServerArgs[$i] -like '--backend=*') { $Backend = $ServerArgs[$i].Substring(10) }
}
if ($Backend -eq 'auto') { $Backend = '' }

# ---- 不是交互终端就换个新窗口跑：ssh -t 需要真终端，输出和密码输入也要让人看得见 ----
if (-not $spawned -and ([Console]::IsInputRedirected -or [Console]::IsOutputRedirected)) {
	$argList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$PSCommandPath`"", '--spawned') +
	           @($args | ForEach-Object { "`"$_`"" })
	Start-Process powershell.exe -ArgumentList $argList
	# 输出被重定向时按控制台代码页（GBK）编码，Git Bash 之类按 UTF-8 读会乱码
	[Console]::OutputEncoding = New-Object Text.UTF8Encoding $false
	Write-Output '当前不是交互终端，已在新的 PowerShell 窗口里启动远程查看，请看那个窗口。'
	exit 0
}

# ---- 本机代理：浏览器的每个 TCP 连接 ↔ 一个 ssh 会话里的 rv-bridge.py（见文件开头的说明） ----
$ProxySrc = @'
using System;
using System.Diagnostics;
using System.Net;
using System.Net.Sockets;
using System.Threading;

public class RvProxy {
    private readonly string ssh, args;
    private TcpListener listener;
    private Process warm;
    private readonly object mu = new object();
    private volatile bool stopping;
    public volatile string LastError = "";
    public int Connections;

    public RvProxy(string ssh, string args) { this.ssh = ssh; this.args = args; }

    public void Start(int port) {
        listener = new TcpListener(IPAddress.Loopback, port);
        listener.Start();
        Thread t = new Thread(AcceptLoop);
        t.IsBackground = true;
        t.Start();
        ThreadPool.QueueUserWorkItem(delegate { Prewarm(); });
    }

    private Process Spawn() {
        ProcessStartInfo psi = new ProcessStartInfo(ssh, args);
        psi.UseShellExecute = false;
        psi.CreateNoWindow = true;
        psi.RedirectStandardInput = true;
        psi.RedirectStandardOutput = true;
        psi.RedirectStandardError = true;
        Process p = Process.Start(psi);
        p.ErrorDataReceived += delegate(object s, DataReceivedEventArgs e) {
            if (!String.IsNullOrEmpty(e.Data)) LastError = e.Data;
        };
        p.BeginErrorReadLine();
        return p;
    }

    private static void Kill(Process p) {
        try { if (!p.HasExited) p.Kill(); } catch { }
        try { p.Dispose(); } catch { }
    }

    // 提前开好一个 ssh 等着，下一个浏览器连接直接用
    private void Prewarm() {
        lock (mu) { if (stopping || (warm != null && !warm.HasExited)) return; }
        Process p;
        try { p = Spawn(); } catch (Exception e) { LastError = e.Message; return; }
        lock (mu) {
            if (stopping || (warm != null && !warm.HasExited)) { Kill(p); return; }
            warm = p;
        }
    }

    private Process Take() {
        Process p;
        lock (mu) { p = warm; warm = null; }
        if (p == null || p.HasExited) {
            if (p != null) p.Dispose();
            p = Spawn();
        }
        ThreadPool.QueueUserWorkItem(delegate { Prewarm(); });
        return p;
    }

    private void AcceptLoop() {
        while (!stopping) {
            TcpClient c;
            try { c = listener.AcceptTcpClient(); } catch { break; }
            ThreadPool.QueueUserWorkItem(delegate { Serve(c); });
        }
    }

    private void Serve(TcpClient c) {
        Process p = null;
        Interlocked.Increment(ref Connections);
        try {
            c.NoDelay = true;
            p = Take();
            NetworkStream ns = c.GetStream();
            System.IO.Stream stdin = p.StandardInput.BaseStream;
            System.IO.Stream stdout = p.StandardOutput.BaseStream;
            Thread up = new Thread(delegate() {
                byte[] buf = new byte[65536];
                try {
                    int n;
                    while ((n = ns.Read(buf, 0, buf.Length)) > 0) {
                        stdin.Write(buf, 0, n);
                        stdin.Flush();  // 管道有缓冲，不 flush 鼠标消息会攒着
                    }
                } catch { }
                try { stdin.Close(); } catch { }
            });
            up.IsBackground = true;
            up.Start();
            byte[] buf2 = new byte[262144];
            int m;
            while ((m = stdout.Read(buf2, 0, buf2.Length)) > 0) ns.Write(buf2, 0, m);
        } catch { }
        finally {
            try { c.Close(); } catch { }
            if (p != null) {
                try { if (!p.WaitForExit(3000)) p.Kill(); } catch { }
                try { p.Dispose(); } catch { }
            }
        }
    }

    public void Stop() {
        stopping = true;
        try { listener.Stop(); } catch { }
        lock (mu) { if (warm != null) { Kill(warm); warm = null; } }
    }
}
'@

# 在设备上用 sudo 以 root 执行 $Script。密码从 SecureString 里取出来只写进 ssh 的标准输入，
# 由设备上的 sudo -S 读走；用完立刻清掉明文。返回退出码、是否进了 root、是否成功、输出和 stderr。
function Invoke-Sudo([Security.SecureString]$Password, [string]$Script) {
	$si = New-Object Diagnostics.ProcessStartInfo $ssh
	$si.Arguments = "-o BatchMode=yes -o ConnectTimeout=8 -o LogLevel=ERROR $Target `"sudo -S -p '' -- sh -c '$Script'`""
	$si.UseShellExecute = $false
	$si.RedirectStandardInput = $true
	$si.RedirectStandardOutput = $true
	$si.RedirectStandardError = $true
	$si.StandardOutputEncoding = [Text.Encoding]::UTF8
	$si.StandardErrorEncoding = [Text.Encoding]::UTF8
	$p = [Diagnostics.Process]::Start($si)
	$outTask = $p.StandardOutput.ReadToEndAsync()
	$errTask = $p.StandardError.ReadToEndAsync()
	$bytes = $null
	$bstr = [IntPtr]::Zero
	try {
		$bstr = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($Password)
		$bytes = [Text.Encoding]::UTF8.GetBytes([Runtime.InteropServices.Marshal]::PtrToStringBSTR($bstr) + "`n")
		$p.StandardInput.BaseStream.Write($bytes, 0, $bytes.Length)
	} catch {
		# ssh 已经退出（连不上）时写管道会失败，结果看退出码
	} finally {
		if ($bstr -ne [IntPtr]::Zero) { [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($bstr) }
		if ($bytes) { [Array]::Clear($bytes, 0, $bytes.Length) }
		# 无论如何都要关掉 ssh 的输入，否则远端 sudo 一直等密码、这里永远等不到退出
		try { $p.StandardInput.Close() } catch { }
	}
	$p.WaitForExit()
	$out = $outTask.Result
	@{
		Code = $p.ExitCode
		Root = $out -match 'RV-ROOT'
		Ok   = $out -match 'RV-OK'
		Out  = ($out -replace "`r", '').Trim()
		Err  = ($errTask.Result -replace "`r", '').Trim()
	}
}

# 问密码并用 sudo 执行，密码不对最多再问两次。$What 是给人看的动作名。
function Request-Sudo([string]$Script, [string]$What) {
	for ($try = 1; $try -le 3; $try++) {
		$pw = Read-Host -AsSecureString "  输入 $Target 的 sudo 密码（直接回车放弃）"
		if ($pw.Length -eq 0) {
			Say '  已放弃。' Yellow
			return $false
		}
		Say "  正在$What ..." DarkGray
		$r = Invoke-Sudo $pw $Script
		$pw.Dispose()
		if ($r.Ok) { return $true }
		if (-not $r.Root) {
			if ($r.Code -eq 255) {
				Fail "  SSH 连接失败："
				SayIndented $r.Err
				return $false
			}
			Fail "  sudo 没通过（密码不对，或者 $User 没有 sudo 权限）："
			# 只给了一行密码，sudo 再读时遇到 EOF 会多报一句“没有提供密码”，不是真的没传
			SayIndented (($r.Err -split "`n" | Where-Object { $_ -notmatch 'no password was provided|没有提供密码' }) -join "`n")
			# deepin 的 pam_deepin_authentication 连续输错会锁账户，提示里带剩余次数
			if ($r.Err -match '还可以尝试\s*(\d+)\s*次' -and [int]$Matches[1] -le 1) {
				Fail '  再错一次设备账户就会被锁定，不再尝试。确认密码后重新运行。'
				return $false
			}
			continue
		}
		Fail "  ${What}失败（退出码 $($r.Code)）："
		SayIndented ((@($r.Out -split "`n") | Select-Object -Last 15) -join "`n")
		SayIndented $r.Err
		return $false
	}
	Fail '  连续 3 次没通过，不再尝试。'
	return $false
}

function Grant-Greeter {
	Say "  要用 sudo 给 $User 加 ACL：/run/treeland 可进入、里面的 Wayland socket 可读写。" Yellow
	Say '  不改用户组、不改服务配置；treeland 重启（比如重启机器）后自动失效，也可以用 --revoke 撤销。' Yellow
	Say '  密码只经 SSH 交给设备上的 sudo，不保存、不进命令行。deepin 连续输错几次会锁账户，提示里有剩余次数。' DarkGray
	if (Request-Sudo $GrantScript '授权') {
		Say '  已授权。' Green
		return $true
	}
	return $false
}

# 免密检查：返回 'ok'、'auth'（要密码）或 'network'，原始输出放在 $script:SshTestOut
function Test-Ssh {
	$script:SshTestOut = (& $ssh -o BatchMode=yes -o ConnectTimeout=8 -o LogLevel=ERROR -o StrictHostKeyChecking=accept-new `
	                        $Target 'echo RV-SSH-OK' 2>&1 | Out-String)
	if ($script:SshTestOut -match '(?m)^RV-SSH-OK\s*$') { return 'ok' }
	if ($script:SshTestOut -match 'Permission denied|publickey|keyboard-interactive|password') { return 'auth' }
	return 'network'
}

# 用密码登录一次，把本机公钥加到设备的 ~/.ssh/authorized_keys
function Enable-KeyAuth {
	$sshDir = Join-Path $env:USERPROFILE '.ssh'
	if (-not (Test-Path $sshDir)) { New-Item -ItemType Directory -Path $sshDir -Force | Out-Null }
	$pubFile = @('id_ed25519.pub', 'id_ecdsa.pub', 'id_rsa.pub') | ForEach-Object { Join-Path $sshDir $_ } |
	           Where-Object { Test-Path $_ } | Select-Object -First 1
	if (-not $pubFile) {
		Say '  本机还没有 SSH 密钥，生成一个 ed25519 密钥（不设口令）...'
		$key = Join-Path $sshDir 'id_ed25519'
		$kg = Join-Path (Split-Path $ssh) 'ssh-keygen.exe'
		if (-not (Test-Path $kg)) { $kg = 'ssh-keygen.exe' }
		# PowerShell 5.1 调外部程序时传不了空字符串参数（-N ""），用 ProcessStartInfo 自己拼命令行
		$psi = New-Object Diagnostics.ProcessStartInfo $kg
		$psi.Arguments = "-t ed25519 -q -N `"`" -f `"$key`""
		$psi.UseShellExecute = $false
		$psi.CreateNoWindow = $true
		$kp = [Diagnostics.Process]::Start($psi)
		if (-not $kp.WaitForExit(15000)) { try { $kp.Kill() } catch { } }
		$pubFile = "$key.pub"
		if (-not (Test-Path $pubFile)) {
			Fail '  生成密钥失败。'
			return $false
		}
	}
	$pub = (Get-Content -LiteralPath $pubFile -Raw).Trim()
	if ($pub -match "'") {
		Fail "  公钥 $pubFile 里有单引号，不能自动添加，请手动加到设备的 ~/.ssh/authorized_keys。"
		return $false
	}
	Say "  用本机公钥 $pubFile。下面输入一次 $Target 的登录密码（之后就不用了）："
	$cmd = "umask 077; mkdir -p ~/.ssh; touch ~/.ssh/authorized_keys; " +
	       "grep -qxF '$pub' ~/.ssh/authorized_keys || echo '$pub' >> ~/.ssh/authorized_keys"
	& $ssh -o ConnectTimeout=8 -o LogLevel=ERROR -o StrictHostKeyChecking=accept-new -o PubkeyAuthentication=no `
	       -o PreferredAuthentications=keyboard-interactive,password $Target $cmd
	if ($LASTEXITCODE -ne 0) {
		Fail '  密码登录或写入公钥失败（密码不对？设备的 sshd 不允许密码登录时，要手动把公钥加进去）。'
		return $false
	}
	return $true
}

$exitCode = 1
$prevEnc = [Console]::OutputEncoding
# 设备端日志是 UTF-8，控制台默认 GBK 会乱码
[Console]::OutputEncoding = New-Object Text.UTF8Encoding $false
$proxy = $null
$probe = $null
try {
	$ssh = Get-Command ssh -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
	if (-not $ssh) {
		Fail '找不到 ssh。到“设置 → 系统 → 可选功能”里添加“OpenSSH 客户端”后再试。'
		exit 1
	}
	$ssh = $ssh.Source
	# LogLevel=ERROR：不显示 sshd 的登录横幅（Kylin 每次都打一行）和 OpenSSH 10 的“非抗量子密钥交换”警告，
	# 认证失败、连不上之类的错误照样显示
	$SshOpts = @('-o', 'BatchMode=yes', '-o', 'ConnectTimeout=8', '-o', 'LogLevel=ERROR',
	             '-o', 'ServerAliveInterval=15', '-o', 'ServerAliveCountMax=3')

	foreach ($f in $Files) {
		if (-not (Test-Path -LiteralPath (Join-Path $DeviceDir $f))) {
			Fail "本机缺文件 device\$f：rv-go.ps1 要和 device 目录放在一起。"
			exit 1
		}
	}

	# ---- 设备地址 ----
	$hist = @(Get-History)
	if (-not $Target) {
		Say '==== 远程查看 ====' Green
		if ($hist.Count) {
			Say '连过的设备：'
			for ($i = 0; $i -lt $hist.Count; $i++) { Say ("  [{0}] {1}" -f ($i + 1), $hist[$i]) }
			$ans = (Read-Host '选序号（直接回车选 1），或者输入新地址 [用户@]IP').Trim()
			if (-not $ans) { $ans = '1' }
			if ($ans -match '^\d+$' -and [int]$ans -ge 1 -and [int]$ans -le $hist.Count) { $Target = $hist[[int]$ans - 1] }
			else { $Target = $ans }
		} else {
			$Target = (Read-Host '输入设备地址 [用户@]IP').Trim()
		}
		if (-not $Target) { Fail '没有输入地址。'; exit 1 }
	}
	if ($Target -notmatch '@') {
		$known = $hist | Where-Object { $_ -like "*@$Target" } | Select-Object -First 1
		if ($known) {
			$Target = $known
		} else {
			$u = (Read-Host "登录 $Target 用的用户名").Trim()
			if (-not $u) { Fail '没有输入用户名。'; exit 1 }
			$Target = "$u@$Target"
		}
	}
	$User = $Target.Split('@')[0]
	$Host.UI.RawUI.WindowTitle = "远程查看 - $Target"

	$base = 8765
	if ($env:RV_PORT) { $base = [int]$env:RV_PORT }
	$LocalPort = $null
	foreach ($p in $base..($base + 20)) {
		try {
			$l = New-Object Net.Sockets.TcpListener ([Net.IPAddress]::Loopback), $p
			$l.Start(); $l.Stop()
			$LocalPort = $p
			break
		} catch { }
	}
	if (-not $LocalPort) {
		Fail "本机端口 $base 到 $($base + 20) 都被占用了，设 `$env:RV_PORT 换一段再试。"
		exit 1
	}
	$Url = "http://localhost:$LocalPort"

	Say '==== 远程查看 ====' Green
	Say "设备：$Target    本机地址：$Url"
	if ($LocalPort -ne $base) { Say "（本机 $base 端口被占用，改用 $LocalPort）" Yellow }
	if ($ServerArgs.Count) { Say "服务端参数：$($ServerArgs -join ' ')" }

	# ---- 0. SSH 免密 ----
	Step '[0/4] 检查 SSH 免密登录 ...'
	$t0 = Get-Date
	$st = Test-Ssh
	if ($st -eq 'auth') {
		Say '  还不能免密登录，配置一下（只要一次）。' Yellow
		if (-not (Enable-KeyAuth)) { exit 1 }
		$st = Test-Ssh
		if ($st -ne 'ok') {
			Fail '  公钥加上了，但免密登录还是不行：'
			SayIndented $script:SshTestOut
			Say '  （本机私钥有口令的话，先 ssh-add 加进 ssh-agent；或者设备 sshd 不认这种密钥）'
			exit 1
		}
	} elseif ($st -ne 'ok') {
		Fail "  连不上 $Target："
		SayIndented $script:SshTestOut
		if ($script:SshTestOut -match 'REMOTE HOST IDENTIFICATION HAS CHANGED|Host key verification failed') {
			Say "  设备的主机密钥变了（重装过系统？）。确认没问题的话执行 ssh-keygen -R $($Target.Split('@')[1]) 后重试。"
		} else {
			Say '  请确认：设备开机了、IP 没变、和这台电脑网络互通、开着 SSH 服务。'
		}
		exit 1
	}
	Say ("  SSH 免密登录正常（{0:N1} 秒）" -f ((Get-Date) - $t0).TotalSeconds)
	Save-History $Target

	if ($Revoke) {
		Step '撤销登录界面的访问授权 ...'
		if (Request-Sudo $RevokeScript '撤销') {
			Say "  已撤销，$User 又连不上登录界面的 treeland 了。" Green
			$exitCode = 0
		}
		exit $exitCode
	}

	# ---- 1. 检查 / 复制 ----
	Step "[1/4] 检查设备上的 ~/$RemoteDir ..."
	$remoteOut = & $ssh @SshOpts $Target "cd ~/$RemoteDir 2>/dev/null && sha256sum $($Files -join ' ') 2>/dev/null; exit 0"
	if ($LASTEXITCODE -ne 0) {
		Fail "连不上 $Target（ssh 退出码 $LASTEXITCODE）。"
		exit 1
	}
	$remote = @{}
	foreach ($line in @($remoteOut)) {
		if ("$line" -match '^([0-9a-f]{64})\s+\*?(\S+)$') { $remote[$Matches[2]] = $Matches[1] }
	}
	$sha = [Security.Cryptography.SHA256]::Create()
	$missing = @(); $changed = @()
	foreach ($f in $Files) {
		$s = [IO.File]::OpenRead((Join-Path $DeviceDir $f))
		try { $h = -join ($sha.ComputeHash($s) | ForEach-Object { $_.ToString('x2') }) } finally { $s.Dispose() }
		if (-not $remote.ContainsKey($f)) { $missing += $f } elseif ($remote[$f] -ne $h) { $changed += $f }
	}
	if ($missing.Count -eq 0 -and $changed.Count -eq 0) {
		Say '  设备上已是最新版本，不用复制。' Green
	} else {
		if ($remote.Count -eq 0) {
			Say "  设备上还没装，复制过去 ..." Yellow
		} else {
			Say "  和本机不一致：$((@($missing) + @($changed)) -join ', ')" Yellow
			Say '  复制过去 ...' Yellow
		}
		$t0 = Get-Date
		# PowerShell 5.1 的管道会把二进制数据当文本改坏，这里自己把 tar 的输出接到 ssh 的输入
		$tarExe = Join-Path $env:SystemRoot 'System32\tar.exe'
		if (-not (Test-Path $tarExe)) { $tarExe = 'tar' }
		$ti = New-Object Diagnostics.ProcessStartInfo $tarExe
		$ti.Arguments = '-czf - ' + ($Files -join ' ')
		$ti.WorkingDirectory = $DeviceDir
		$ti.UseShellExecute = $false
		$ti.RedirectStandardOutput = $true
		$si = New-Object Diagnostics.ProcessStartInfo $ssh
		# -m：解出的文件用当前时间，保证 make 会重新编译
		$si.Arguments = "-o BatchMode=yes -o ConnectTimeout=8 -o LogLevel=ERROR $Target `"mkdir -p ~/$RemoteDir && tar -xmzf - -C ~/$RemoteDir`""
		$si.UseShellExecute = $false
		$si.RedirectStandardInput = $true
		$tp = [Diagnostics.Process]::Start($ti)
		$sp = [Diagnostics.Process]::Start($si)
		$counter = New-Object IO.MemoryStream
		$tp.StandardOutput.BaseStream.CopyTo($counter)
		$bytes = $counter.Length
		$counter.Position = 0
		$counter.CopyTo($sp.StandardInput.BaseStream)
		$sp.StandardInput.Close()
		$tp.WaitForExit(); $sp.WaitForExit()
		if ($tp.ExitCode -ne 0 -or $sp.ExitCode -ne 0) {
			Fail "复制失败（tar 退出码 $($tp.ExitCode)，ssh 退出码 $($sp.ExitCode)）。"
			exit 1
		}
		Say ("  已复制 {0} 个文件（压缩后 {1:N0} KB，{2:N1} 秒）。" -f $Files.Count, ($bytes / 1KB), ((Get-Date) - $t0).TotalSeconds) Green
	}

	# ---- 2. 依赖、编译 ----
	Step '[2/4] 在设备上准备采集程序（判断桌面、补依赖、编译；首次约半分钟）...'
	for ($round = 1; $round -le 2; $round++) {
		$setup = $null
		& $ssh @SshOpts $Target "sh ~/$RemoteDir/setup.sh $Backend" | ForEach-Object {
			if ("$_" -match '^RV-SETUP (\S+) (\S+)\s*(.*)$') {
				$setup = @{ State = $Matches[1]; Backend = $Matches[2]; Pkgs = $Matches[3].Trim() }
			} elseif ("$_".Trim()) {
				Say "  $_" DarkGray
			}
		}
		if (-not $setup) {
			Fail "  setup.sh 没有正常结束（ssh 退出码 $LASTEXITCODE）。"
			exit 1
		}
		if ($setup.State -eq 'ok') {
			$what = if ($setup.Backend -eq 'x11') { 'X11（MIT-SHM 读屏）' } else { 'treeland（wlr-screencopy + dmabuf）' }
			Say "  采集后端：$what，已就绪。" Green
			break
		}
		if ($setup.State -eq 'need' -and $round -eq 1) {
			Say "  设备上缺这些包，要用 sudo 安装：$($setup.Pkgs)" Yellow
			Say '  （只装这几个包，不改别的配置；密码只经 SSH 交给设备上的 sudo，不保存。）' DarkGray
			$pkgs = $setup.Pkgs
			if ($pkgs -notmatch '^[A-Za-z0-9.+\- ]+$') { Fail "  包名不对劲：$pkgs"; exit 1 }
			$installScript = "echo RV-ROOT; export DEBIAN_FRONTEND=noninteractive; apt-get install -y $pkgs && echo RV-OK"
			if (-not (Request-Sudo $installScript '安装（可能要一两分钟）')) { exit 1 }
			Say '  装好了，重新检查 ...' Green
			continue
		}
		Fail '  采集程序没准备好，原因见上面的输出。'
		exit 1
	}

	# ---- 3. 屏幕上是什么、要不要授权 ----
	Step '[3/4] 看设备屏幕上现在是什么 ...'
	$probeCmd = "python3 ~/$RemoteDir/rv-server.py --probe"
	if ($Backend) { $probeCmd += " --backend $Backend" }
	& $ssh @SshOpts $Target $probeCmd | ForEach-Object { Say "  $_" }
	$code = $LASTEXITCODE
	if ($code -eq $EXIT_NOPERM) {
		if (-not (Grant-Greeter)) { exit 1 }
		& $ssh @SshOpts $Target $probeCmd | ForEach-Object { Say "  $_" }
		$code = $LASTEXITCODE
	}
	if ($code -eq $EXIT_NONE) {
		Say '  现在没有能看的画面，服务端照样启动，画面出来后浏览器页面会自动连上。' Yellow
	} elseif ($code -eq $EXIT_UNSUPPORTED) {
		Fail '  这种桌面暂不支持，见上面的说明。'
		exit 1
	} elseif ($code -ne 0) {
		Fail "  检查失败（退出码 $code），见上面的输出。"
		exit 1
	}

	# ---- 4. 启动服务端和本机代理，就绪后开浏览器 ----
	Step '[4/4] 启动服务端；就绪后自动打开浏览器 ...'
	if (-not ('RvProxy' -as [type])) { Add-Type -TypeDefinition $ProxySrc -Language CSharp }
	$sock = "~/$RemoteDir/rv.sock"
	$bridgeArgs = "-o BatchMode=yes -o ConnectTimeout=8 -o LogLevel=ERROR -o ServerAliveInterval=15 -o ServerAliveCountMax=3 " +
	              "$Target `"python3 ~/$RemoteDir/rv-bridge.py $sock`""
	$proxy = New-Object RvProxy $ssh, $bridgeArgs
	$proxy.Start($LocalPort)

	# 服务端没起来时连接会被断开，所以要等 HTTP 真的有响应
	$probe = [PowerShell]::Create()
	[void]$probe.AddScript({
		param($url, $noBrowser, $proxy)
		for ($i = 0; $i -lt 120; $i++) {
			try {
				$q = [Net.WebRequest]::Create("$url/")
				$q.Proxy = $null
				$q.Timeout = 8000
				$q.GetResponse().Close()
				if ($noBrowser) {
					[Console]::WriteLine("`r`n>>> 服务已就绪：$url （设了 RV_NO_BROWSER，不自动打开浏览器）`r`n")
				} else {
					[Console]::WriteLine("`r`n>>> 服务已就绪，已用默认浏览器打开 $url （没弹出来就手动打开，要用 Chrome / Edge）`r`n")
					[void][Diagnostics.Process]::Start($url)
				}
				return
			} catch {
				[Threading.Thread]::Sleep(1500)
			}
		}
		$last = $proxy.LastError
		if ($last) { $last = "；转发最后的报错：$last" }
		[Console]::WriteLine("`r`n>>> 等了 3 分钟服务还没就绪，看上面设备端的输出$last`r`n")
	}).AddArgument($Url).AddArgument([bool]$env:RV_NO_BROWSER).AddArgument($proxy)
	$probeHandle = $probe.BeginInvoke()

	Say '---- 下面是设备端的输出；关闭本窗口或按 Ctrl+C 停止 ----' DarkGray
	$remoteCmd = "sh ~/$RemoteDir/run.sh --unix $sock"
	if ($ServerArgs.Count) { $remoteCmd += ' ' + ($ServerArgs -join ' ') }
	while ($true) {
		# -tt：强制分配终端。有终端时断线服务端能收到 SIGHUP 退出，没终端只能靠 stdin 关闭来判断
		& $ssh @SshOpts -tt $Target $remoteCmd
		$exitCode = $LASTEXITCODE
		if ($exitCode -ne $EXIT_NOPERM) { break }
		# 用户会话没了、屏幕回到 treeland 登录界面，而且 treeland 重启过（授权跟着没了）
		Write-Host ''
		Say '设备回到了登录界面，要重新授权才能接着看（浏览器页面不用关，授权后会自己重连）。' Yellow
		if (-not (Grant-Greeter)) { break }
		Say '---- 重启服务端 ----' DarkGray
	}

	Write-Host ''
	if ($exitCode -eq 0) {
		Say '服务端已停止。' Green
	} elseif ($exitCode -eq $EXIT_NOPERM) {
		Fail '没有授权，服务端已停止。'
	} elseif ($exitCode -eq 255) {
		Fail '服务端异常退出：SSH 连接断开（见上面 ssh 的报错）。'
	} else {
		Fail "服务端异常退出（退出码 $exitCode），原因见上面设备端的输出。"
	}
} finally {
	if ($probe) {
		try { $probe.Stop() } catch { }
		$probe.Dispose()
	}
	if ($proxy) { $proxy.Stop() }
	[Console]::OutputEncoding = $prevEnc
	if ($spawned) { Read-Host '按回车关闭窗口' | Out-Null }
}
exit $exitCode
