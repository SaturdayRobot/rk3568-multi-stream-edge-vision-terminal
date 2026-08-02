#!/bin/bash
#
# RK3568 一键构建部署脚本
# ================================
# 功能: 交叉编译 + 打包 + 部署到板端
#
# 用法:
#   scripts/wsl/build_and_deploy.sh                              # 构建并部署 (默认 192.168.137.2)
#   scripts/wsl/build_and_deploy.sh --skip-deploy                # 仅构建，不部署
#   scripts/wsl/build_and_deploy.sh --board-ip 192.168.137.100   # 指定板端 IP
#   scripts/wsl/build_and_deploy.sh -h                           # 显示帮助
#
# 流程:
#   1. CMake 配置 (使用 cmake/toolchains/rk3568-debian11.cmake)
#   2. 交叉编译 (使用全部 CPU 核心)
#   3. 安装到 staging-rk3568/ 目录
#   4. 打包成 deploy/rk3568_inspection_terminal-debian11.tar.gz
#   5. SCP 上传到板端 /userdata/
#   6. 在板端执行 scripts/board/install_board_services.sh
#
# 前提条件:
#   - 已安装交叉编译工具链: gcc-aarch64-linux-gnu g++-aarch64-linux-gnu
#   - 依赖库位于 lib/ 目录 (opencv-debian11, ffmpeg-debian11, mpp, rga 等)
#   - 板端可 SSH 访问 (root@192.168.137.2)
#
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
BUILD_DIR="${RK3568_BUILD_DIR:-$ROOT/build-aarch64-rk3568}"
STAGING_DIR="${RK3568_STAGING_DIR:-$ROOT/staging-rk3568}"
DEPLOY_DIR="$ROOT/deploy"
PKG_NAME="rk3568_inspection_terminal-debian11.tar.gz"
BOARD_IP="192.168.137.2"
SDK_ROOT="${RK3568_SDK_ROOT:-/home/saturday/rk3568_linux_sdk}"
SKIP_DEPLOY=false

# 解析参数
while [[ $# -gt 0 ]]; do
    case $1 in
        --board-ip)
            BOARD_IP="$2"
            shift 2
            ;;
        --skip-deploy)
            SKIP_DEPLOY=true
            shift
            ;;
        -h|--help)
            echo "用法: $0 [--board-ip IP] [--skip-deploy]"
            echo "  --board-ip IP    板端 IP 地址 (默认: 192.168.137.2)"
            echo "  --skip-deploy    仅构建，不部署到板端"
            exit 0
            ;;
        *)
            echo "未知参数: $1"
            exit 1
            ;;
    esac
done

cd "$ROOT"

echo "=========================================="
echo "RK3568 一键构建部署脚本"
echo "=========================================="
echo "构建目录: $BUILD_DIR"
echo "板端 IP:  $BOARD_IP"
echo ""

# 检查系统交叉编译工具链
if ! command -v aarch64-linux-gnu-gcc &>/dev/null; then
    echo "错误: 未找到交叉编译工具链 aarch64-linux-gnu-gcc"
    echo "安装: sudo apt install gcc-aarch64-linux-gnu g++-aarch64-linux-gnu"
    exit 1
fi
echo "      交叉编译工具: $(aarch64-linux-gnu-gcc --version | head -1)"
if [ ! -d "$SDK_ROOT" ]; then
    echo "错误: RK3568 SDK 目录不存在: $SDK_ROOT"
    exit 1
fi

# 步骤1: 创建构建目录
echo "[1/5] 创建构建目录..."
mkdir -p "$BUILD_DIR"
mkdir -p "$DEPLOY_DIR"

# 步骤2: CMake 配置。使用专用目录，避免复用主机编译缓存。
echo "[2/5] CMake 配置..."
cmake -S "$ROOT" -B "$BUILD_DIR" \
    -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/toolchains/rk3568-debian11.cmake" \
    -DRK3568_SDK_ROOT="$SDK_ROOT" \
    -DCMAKE_BUILD_TYPE=Release \
    -DENABLE_MQTT=ON \
    -DENABLE_REMOTE_MANAGEMENT=OFF \
    -DENABLE_MODEL_OTA=OFF

# 步骤3: 编译
echo "[3/5] 编译中 (使用 $(nproc) 核心)..."
cmake --build "$BUILD_DIR" --parallel "$(nproc)"

# 检查可执行文件
if [ ! -x "$BUILD_DIR/rk3568_inspection_terminal" ]; then
    echo "错误: 编译失败，可执行文件不存在"
    exit 1
fi
echo "      编译成功!"

# 步骤4: 安装到 staging
echo "[4/5] 安装到 staging 目录..."
rm -rf "$STAGING_DIR"
DESTDIR="$STAGING_DIR" cmake --install "$BUILD_DIR" --prefix /userdata/rk3568_inspection_terminal

# 步骤5: 打包
echo "[5/5] 打包..."
tar -C "$STAGING_DIR/userdata" -czf "$DEPLOY_DIR/$PKG_NAME" rk3568_inspection_terminal

PKG_SIZE=$(du -h "$DEPLOY_DIR/$PKG_NAME" | cut -f1)
echo "      打包完成: $DEPLOY_DIR/$PKG_NAME ($PKG_SIZE)"

echo ""
echo "=========================================="
echo "构建完成!"
echo "=========================================="

# 部署到板端
if [ "$SKIP_DEPLOY" = false ]; then
    echo ""
    echo "正在部署到板端 ($BOARD_IP)..."

    # 检查 SSH 连接
    if ! ssh -o ConnectTimeout=5 "root@$BOARD_IP" "echo ok" &>/dev/null; then
        echo "警告: 无法连接到板端 $BOARD_IP"
        echo "请检查网络连接或使用 --skip-deploy 跳过部署"
        exit 1
    fi

    # 上传包
    echo "上传部署包..."
    PKG_SHA256="$(sha256sum "$DEPLOY_DIR/$PKG_NAME" | awk '{print $1}')"
    scp "$DEPLOY_DIR/$PKG_NAME" "root@$BOARD_IP:/userdata/"

    # 在板端执行部署：先验证包并备份运行文件，录像数据不纳入覆盖范围。
    echo "板端部署中..."
    ssh "root@$BOARD_IP" \
        "bash -s -- '$PKG_NAME' '$PKG_SHA256'" << 'ENDSSH'
set -Eeuo pipefail
package_name="$1"
expected_sha256="$2"
package_path="/userdata/$package_name"
app_root="/userdata/rk3568_inspection_terminal"
backup_root="/userdata/rk3568_backups"
deploy_stamp="$(date -u +%Y%m%dT%H%M%SZ)"

printf '%s  %s\n' "$expected_sha256" "$package_path" | sha256sum -c -
mkdir -p "$backup_root"
if [ -d "$app_root" ]; then
    backup_path="$backup_root/rk3568_inspection_terminal-$deploy_stamp.tar.gz"
    backup_items=()
    for item in bin lib config model iqfiles scripts systemd edge_agent start_all.sh; do
        [ -e "$app_root/$item" ] && backup_items+=("$item")
    done
    if [ "${#backup_items[@]}" -gt 0 ]; then
        tar -C "$app_root" -czf "$backup_path" "${backup_items[@]}"
        echo "板端回滚备份: $backup_path"
    fi
fi

systemctl stop rk_video_ai.service 2>/dev/null || true
tar -C /userdata -xzf "$package_path"
cd "$app_root"
./scripts/board/install_board_services.sh
{
    sha256sum bin/rk3568_inspection_terminal config/sensors.ini
    [ -f edge_agent/edge_agent.py ] && sha256sum edge_agent/edge_agent.py
    [ -f /opt/rk3568-edge-agent/edge_agent.py ] && \
        sha256sum /opt/rk3568-edge-agent/edge_agent.py
} >"$backup_root/deploy-$deploy_stamp.sha256"
echo "部署完成；请在验收后启动 ./start_all.sh 或 rk_video_ai.service。"
ENDSSH

    echo ""
    echo "=========================================="
    echo "部署完成!"
    echo "=========================================="
    echo "下一步: ssh root@$BOARD_IP"
    echo "       cd /userdata/rk3568_inspection_terminal"
    echo "       ./start_all.sh"
else
    echo ""
    echo "跳过部署。可手动部署:"
    echo "  scp $DEPLOY_DIR/$PKG_NAME root@$BOARD_IP:/userdata/"
    echo "  ssh root@$BOARD_IP"
    echo "  cd /userdata && tar -xzf $PKG_NAME"
fi
