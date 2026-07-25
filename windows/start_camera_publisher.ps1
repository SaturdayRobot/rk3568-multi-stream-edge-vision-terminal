# 兼容入口：旧的 TCP/MPEG-TS 单路发布方式已经停用。
# 实际发布由 start_all_cameras.ps1 完成：采集/编码一次，向 Windows MediaMTX
# 的 /camera1 ... /camera5 发布五路 RTSP。
param(
    [string]$DeviceName = "Integrated Camera",
    [string]$RtspServerAddress = "127.0.0.1",
    [int]$RtspPort = 8555
)

$ErrorActionPreference = "Stop"
$publisher = Join-Path $PSScriptRoot "start_all_cameras.ps1"
& $publisher -DeviceName $DeviceName `
    -RtspServerAddress $RtspServerAddress `
    -RtspPort $RtspPort
exit $LASTEXITCODE
