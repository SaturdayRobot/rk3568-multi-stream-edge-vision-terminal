#!/bin/bash
# =============================================================================
# RK3568 OTA Cloud Server 启动脚本
# 支持开发模式和生产模式 (Nginx + Gunicorn)
# =============================================================================

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

# 颜色
RED='\033[0;31m'; GREEN='\033[0;32m'; YELLOW='\033[1;33m'; NC='\033[0m'

# 路径配置
WEB_ROOT="/var/www/ota-cloud"
SOCKET_PATH="/tmp/ota_server.sock"
NGINX_PORT=80

# 输出
info() { echo -e "${GREEN}[INFO]${NC} $1"; }
warn() { echo -e "${YELLOW}[WARN]${NC} $1"; }
error() { echo -e "${RED}[ERROR]${NC} $1"; }

# 创建目录
mkdir -p logs data packages/{models,configs,apps,labels}

# 同步静态文件到Web根目录
sync_static() {
    if [ ! -d "$WEB_ROOT" ] || [ "$(find $WEB_ROOT -maxdepth 0 -newer $SCRIPT_DIR/www 2>/dev/null)" ]; then
        info "同步静态文件..."
        sudo mkdir -p "$WEB_ROOT"
        sudo cp -r $SCRIPT_DIR/www/* "$WEB_ROOT/"
        sudo chmod -R 755 "$WEB_ROOT"
    fi
}

# 检查依赖
check_deps() {
    info "检查依赖..."
    python3 -c "import flask, paho.mqtt; import gunicorn" 2>/dev/null || pip3 install flask flask-cors paho-mqtt gunicorn
    command -v nginx &>/dev/null || { error "Nginx not found"; exit 1; }
}

# 检查Mosquitto
check_mosquitto() {
    if pgrep -x "mosquitto" > /dev/null 2>&1; then
        info "Mosquitto: 运行中"
    else
        warn "启动 Mosquitto..."
        mosquitto -c $SCRIPT_DIR/config/mosquitto.conf -d 2>/dev/null || mosquitto -p 1883 -d
    fi
}

# 停止所有服务
stop_all() {
    info "停止服务..."
    pkill -f "gunicorn.*ota" 2>/dev/null
    pkill -f "python3 server.py" 2>/dev/null
    sudo nginx -s stop 2>/dev/null
    rm -f "$SOCKET_PATH"
    sleep 1
}

# 启动生产模式
start_production() {
    check_deps
    check_mosquitto
    sync_static
    stop_all

    info "启动 Gunicorn..."
    python3 -m gunicorn \
        --bind unix:$SOCKET_PATH \
        --workers 4 \
        --timeout 120 \
        --access-logfile logs/gunicorn_access.log \
        --error-logfile logs/gunicorn_error.log \
        --capture-output \
        --daemon \
        "server:create_app()"

    sleep 2

    if [ ! -S "$SOCKET_PATH" ]; then
        error "Gunicorn 启动失败"
        tail -20 logs/gunicorn_error.log
        exit 1
    fi

    info "启动 Nginx..."
    sudo nginx -c $SCRIPT_DIR/config/nginx.site.conf -g "daemon off;" &
    sleep 1

    info "生产模式已启动"
}

# 启动开发模式
start_dev() {
    check_deps
    check_mosquitto

    info "开发模式: http://localhost:5000"
    python3 server.py --port 5000 --log-level INFO
}

# 状态检查
status() {
    echo ""
    echo "=== OTA Cloud Server 状态 ==="
    echo ""
    echo -n "Mosquitto: "; pgrep -x mosquitto > /dev/null && echo -e "${GREEN}运行中${NC}" || echo -e "${RED}停止${NC}"
    echo -n "Gunicorn:  "; pgrep -f "gunicorn.*ota" > /dev/null && echo -e "${GREEN}运行中${NC}" || echo -e "${RED}停止${NC}"
    echo -n "Nginx:     "; pgrep -x nginx > /dev/null && echo -e "${GREEN}运行中${NC}" || echo -e "${RED}停止${NC}"
    echo ""
    echo -n "Web/API:   "; curl -s http://localhost:$NGINX_PORT/api/status > /dev/null && echo -e "${GREEN}可访问${NC}" || echo -e "${RED}不可访问${NC}"
    echo ""
}

# 日志
logs() {
    echo "=== Gunicorn 错误日志 ==="
    tail -30 logs/gunicorn_error.log 2>/dev/null
    echo ""
    echo "=== Nginx 错误日志 ==="
    sudo tail -10 /var/log/nginx/error.log 2>/dev/null
}

# 主程序
case "${1:-start}" in
    start|production|prod)
        start_production
        ;;
    dev|development)
        start_dev
        ;;
    stop)
        stop_all
        ;;
    restart)
        stop_all; sleep 2; start_production
        ;;
    status)
        status
        ;;
    logs)
        logs
        ;;
    sync)
        sync_static
        ;;
    *)
        echo "用法: $0 {start|production|dev|stop|restart|status|logs|sync}"
        ;;
esac
