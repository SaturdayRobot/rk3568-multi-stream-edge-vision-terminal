# RK3568 Edge Agent

这里保存板端远程运维代理的 Python 源码。它负责接收已签名命令、执行配置/模型/标签/应用 OTA、
采集诊断信息，并在应用升级失败时触发健康门控和回滚。

## 路径关系

| 阶段 | 路径 | 说明 |
|------|------|------|
| 源码 | `src/edge_agent/` | 仓库内的 Python 源码与测试 |
| 部署包 | `edge_agent/edge_agent.py` | CMake install 后进入板端部署包 |
| 运行时 | `/opt/rk3568-edge-agent/edge_agent.py` | `scripts/board/install_edge_agent.sh` 安装给 systemd 使用 |
| 状态与凭据 | `/userdata/rk3568_edge_agent/` | replay state、日志、MQTT/OTA 凭据 |

部署包路径和运行时路径保持稳定，是为了让旧版回滚、systemd unit 和板端安装脚本不受源码目录调整影响。

## 本地验证

```bash
python3 -B -m py_compile src/edge_agent/edge_agent.py src/edge_agent/check_edge_agent.py
PYTHONPATH=src python3 -B -m unittest edge_agent.check_edge_agent
```

## 板端安装

整包部署到 `/userdata/rk3568_inspection_terminal` 后执行：

```bash
cd /userdata/rk3568_inspection_terminal
./scripts/board/install_edge_agent.sh
```

脚本会安装 `/opt/rk3568-edge-agent/edge_agent.py`、刷新 `rk3568_edge_agent.service`，并创建
`/userdata/rk3568_edge_agent/state` 与 `/userdata/rk3568_edge_agent/logs`。
