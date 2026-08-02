#!/bin/sh
set -eu

[ "$(id -u)" -eq 0 ] || { echo "run as root" >&2; exit 1; }

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)
AGENT_SOURCE="$ROOT/edge_agent/edge_agent.py"
UNIT_SOURCE="$ROOT/systemd/rk3568_edge_agent.service"

[ -f "$AGENT_SOURCE" ] || { echo "missing $AGENT_SOURCE" >&2; exit 1; }
[ -f "$UNIT_SOURCE" ] || { echo "missing $UNIT_SOURCE" >&2; exit 1; }
command -v python3 >/dev/null 2>&1 || { echo "python3 is required" >&2; exit 1; }
command -v mosquitto_sub >/dev/null 2>&1 || { echo "mosquitto-clients are required" >&2; exit 1; }
command -v openssl >/dev/null 2>&1 || { echo "openssl is required" >&2; exit 1; }

install -d -m 0755 /opt/rk3568-edge-agent
install -m 0755 "$AGENT_SOURCE" /opt/rk3568-edge-agent/edge_agent.py
install -m 0644 "$UNIT_SOURCE" /etc/systemd/system/rk3568_edge_agent.service
install -d -m 0700 /userdata/rk3568_edge_agent/state
install -d -m 0700 /userdata/rk3568_edge_agent/logs

systemctl daemon-reload
systemctl enable rk3568_edge_agent.service
echo "edge agent installed; configure [remote], [remote_security] and [ota] before starting"
