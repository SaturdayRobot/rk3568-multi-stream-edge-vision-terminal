# 需要管理员权限：允许 RK3568 访问两端 MediaMTX RTSP 端口。
$ErrorActionPreference = "Stop"

$rules = @(
    @{ Name = "MediaMTX RTSP 8554"; Port = 8554 }, # WSL /result
    @{ Name = "MediaMTX RTSP 8555"; Port = 8555 }  # Windows /camera1-/camera5
)

foreach ($item in $rules) {
    $existing = Get-NetFirewallRule -DisplayName $item.Name -ErrorAction SilentlyContinue
    if ($null -eq $existing) {
        New-NetFirewallRule `
            -DisplayName $item.Name `
            -Direction Inbound `
            -Action Allow `
            -Protocol TCP `
            -LocalPort $item.Port `
            -Profile Any | Out-Null
    } else {
        Set-NetFirewallRule `
            -DisplayName $item.Name `
            -Enabled True `
            -Direction Inbound `
            -Action Allow `
            -Profile Any | Out-Null
    }
}

Write-Host "已启用 Windows 防火墙规则：TCP 8554、8555"
