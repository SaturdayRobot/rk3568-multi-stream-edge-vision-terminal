# 采集一次 Windows 摄像头，编码一次，并发布为 5 路独立 RTSP 网络摄像头
# Windows PowerShell 5.1 使用方法：
#   powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\start_all_cameras.ps1
# 指定其他摄像头：
#   .\start_all_cameras.ps1 -DeviceName "USB Camera"

param(
    [string]$DeviceName = "Integrated Camera",
    [string]$RtspServerAddress = "127.0.0.1",
    [int]$RtspPort = 8555,
    [string[]]$StreamNames = @("camera1", "camera2", "camera3", "camera4", "camera5"),
    [int]$RestartDelaySeconds = 2
)

$ErrorActionPreference = "Stop"
$ffmpeg = "C:\Users\Saturday\AppData\Local\Microsoft\WinGet\Packages\Gyan.FFmpeg_Microsoft.Winget.Source_8wekyb3d8bbwe\ffmpeg-8.1.2-full_build\bin\ffmpeg.exe"

if (-not (Test-Path -LiteralPath $ffmpeg -PathType Leaf)) {
    throw "FFmpeg 不存在：$ffmpeg"
}
if ([string]::IsNullOrWhiteSpace($DeviceName) -or $DeviceName.Contains('"')) {
    throw "摄像头名称不能为空，也不能包含双引号。"
}
if ($RtspPort -lt 1 -or $RtspPort -gt 65535) {
    throw "RTSP 端口必须在 1 到 65535 之间。"
}
if ($RestartDelaySeconds -lt 1 -or $RestartDelaySeconds -gt 60) {
    throw "FFmpeg 重启等待时间必须在 1 到 60 秒之间。"
}
if ($StreamNames.Count -eq 0) {
    throw "至少需要配置一个 RTSP 流名称。"
}
foreach ($streamName in $StreamNames) {
    if ([string]::IsNullOrWhiteSpace($streamName) -or
        $streamName -notmatch '^[A-Za-z0-9_-]+$') {
        throw "RTSP 流名称只能包含字母、数字、下划线和连字符：$streamName"
    }
}

$rtspServerReady = Test-NetConnection -ComputerName $RtspServerAddress `
    -Port $RtspPort -InformationLevel Quiet -WarningAction SilentlyContinue
if (-not $rtspServerReady) {
    throw "无法连接 RTSP 服务器 ${RtspServerAddress}:$RtspPort。请先运行 C:\Tools\MediaMTX\start_mediamtx.cmd"
}

# tee 复用同一个 H.264 编码输出。每个 RTSP publisher 使用独立 FIFO，
# 单路发布失败不会阻塞其他路，MediaMTX 重启后会每秒尝试重新发布。
$teeOutputs = foreach ($streamName in $StreamNames) {
    "[onfail=ignore:f=rtsp:rtsp_transport=tcp]rtsp://${RtspServerAddress}:${RtspPort}/${streamName}"
}
$teeTarget = $teeOutputs -join "|"

# Start-Process 会把 ArgumentList 拼成一个 Windows 命令行；包含空格的 dshow
# 输入名称必须显式保留双引号，否则 "Integrated Camera" 会被截成 "Integrated"。
$quotedCameraInput = '"video=' + $DeviceName + '"'
$arguments = @(
    "-nostdin", "-hide_banner", "-loglevel", "warning",
    # YUYV 720p30 每帧约1.76MB。4M只保留约2帧采集缓冲，编码跟不上时丢旧，
    # 不让DirectShow把短时拥塞累积成数百毫秒固定延迟。
    "-fflags", "nobuffer", "-flags", "low_delay",
    "-f", "dshow", "-rtbufsize", "4M", "-framerate", "30", "-video_size", "1280x720",
    "-i", $quotedCameraInput,
    "-an",
    # 摄像头已经以30fps协商输入，这里只转换编码所需像素格式，不再做帧率滤镜。
    "-vf", "format=yuv420p",
    "-map", "0:v:0",
    "-c:v", "libx264", "-pix_fmt", "yuv420p", "-profile:v", "high", "-level:v", "3.1",
    # 720p30 工业相机仿真使用 4Mbps 足以覆盖细节，同时将板端五路同步 IDR
    # 的网络/VPU 突发减半；最终 2x3 合成流仍保持独立的 12Mbps。
    "-preset", "veryfast", "-tune", "zerolatency", "-b:v", "4M", "-maxrate", "4M", "-bufsize", "1M",
    "-g", "30", "-keyint_min", "30", "-sc_threshold", "0", "-bf", "0", "-refs", "1",
    "-x264-params", "repeat-headers=1",
    "-f", "tee",
    "-use_fifo", "1",
    "-fifo_options", "attempt_recovery=1:recover_any_error=1:recovery_wait_time=1:drop_pkts_on_overflow=1:queue_size=4:restart_with_keyframe=1",
    $teeTarget
)

Write-Host "=========================================="
Write-Host "  单摄像头采集/编码 -> 5 路 RTSP 摄像头"
Write-Host "=========================================="
Write-Host "摄像头: $DeviceName"
Write-Host "视频参数: 1280x720 @ 30 FPS, H.264 High"
Write-Host "RTSP 服务器: ${RtspServerAddress}:$RtspPort"
Write-Host "FFmpeg: $ffmpeg"
Write-Host ""
Write-Host "RTSP 地址："
foreach ($streamName in $StreamNames) {
    Write-Host "  rtsp://${RtspServerAddress}:${RtspPort}/${streamName}"
}
Write-Host ""

$restartCount = 0
while ($true) {
    $proc = $null
    $exitCode = -1
    try {
        $proc = Start-Process -FilePath $ffmpeg -ArgumentList $arguments `
            -PassThru -NoNewWindow

        # 捕获设备名或参数错误通常会在两秒内退出；配置错误不进入重启循环。
        Start-Sleep -Seconds 2
        if ($proc.HasExited) {
            Write-Warning "FFmpeg 启动失败，退出码：$($proc.ExitCode)"
            Write-Host ""
            Write-Host "Windows 当前可用的 DirectShow 设备："
            & $ffmpeg -hide_banner -list_devices true -f dshow -i dummy
            exit $proc.ExitCode
        }

        if ($restartCount -eq 0) {
            Write-Host "推流已启动（单个 FFmpeg PID: $($proc.Id)）"
            Write-Host "摄像头只采集、编码一次；编码后的同一码流发布到全部 RTSP 路径。"
            Write-Host ""
            Write-Host "按 Ctrl+C 停止推流..."
        } else {
            Write-Host "FFmpeg 已恢复（PID: $($proc.Id)，累计重启 $restartCount 次）。"
        }

        # 普通按键不会退出；Ctrl+C 会终止脚本并进入 finally 清理子进程。
        while (-not $proc.WaitForExit(500)) {
            # 500ms 轮询让 PowerShell 能及时响应 Ctrl+C。
        }
        $exitCode = $proc.ExitCode
    }
    finally {
        if ($null -ne $proc -and -not $proc.HasExited) {
            Write-Host "正在停止 FFmpeg (PID: $($proc.Id))..."
            Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
            $proc.WaitForExit()
        }
    }

    # FFmpeg 在稳定运行后退出通常是设备/驱动瞬断，自动拉起比退出整套仿真更可靠。
    $restartCount++
    Write-Warning "FFmpeg 意外退出（退出码：$exitCode），${RestartDelaySeconds} 秒后重启..."
    Start-Sleep -Seconds $RestartDelaySeconds
}
