#!/bin/bash
#
# RK3568 一键构建部署脚本
# ================================
# 功能: 交叉编译 + 打包 + 部署到板端
#
# 用法:
#   ./build_and_deploy.sh                              # 构建并部署 (默认 192.168.137.2)
#   ./build_and_deploy.sh --skip-deploy                # 仅构建，不部署
#   ./build_and_deploy.sh --board-ip 192.168.137.100   # 指定板端 IP
#   ./build_and_deploy.sh -h                           # 显示帮助
#
# 流程:
#   1. CMake 配置 (使用 cmake/toolchains/rk3568-debian11.cmake)
#   2. 交叉编译 (使用全部 CPU 核心)
#   3. 安装到 staging-rk3568/ 目录
#   4. 打包成 deploy/rk3568_inspection_terminal-debian11.tar.gz
#   5. SCP 上传到板端 /userdata/
#   6. 在板端执行 install_board_services.sh
#
# 前提条件:
#   - 已安装交叉编译工具链: gcc-aarch64-linux-gnu g++-aarch64-linux-gnu
#   - 依赖库位于 lib/ 目录 (opencv-debian11, ffmpeg-debian11, mpp, rga 等)
#   - 板端可 SSH 访问 (root@192.168.137.2)
#
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
BUILD_DIR="$ROOT/build-aarch64"
STAGING_DIR="$ROOT/staging-rk3568"
DEPLOY_DIR="$ROOT/deploy"
PKG_NAME="rk3568_inspection_terminal-debian11.tar.gz"
BOARD_IP="192.168.137.2"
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

# 步骤1: 创建构建目录
echo "[1/5] 创建构建目录..."
mkdir -p "$BUILD_DIR"
mkdir -p "$DEPLOY_DIR"

# 步骤2: CMake 配置 (使用系统交叉编译工具链)
echo "[2/5] CMake 配置..."
cd "$BUILD_DIR"
cmake "$ROOT" \
    -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/toolchains/rk3568-debian11.cmake" \
    -DCMAKE_BUILD_TYPE=Release

# 步骤3: 编译
echo "[3/5] 编译中 (使用 $(nproc) 核心)..."
cmake --build . -j"$(nproc)"

# 检查可执行文件
if [ ! -x "$BUILD_DIR/rk3568_inspection_terminal" ]; then
    echo "错误: 编译失败，可执行文件不存在"
    exit 1
fi
echo "      编译成功!"

# 步骤4: 安装到 staging
echo "[4/5] 安装到 staging 目录..."
rm -rf "$STAGING_DIR"
DESTDIR="$STAGING_DIR" cmake --install . --prefix /userdata/rk3568_inspection_terminal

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
    if ! ssh -o ConnectTimeout=5 -o BatchMode=yes "root@$BOARD_IP" "echo ok" &>/dev/null; then
        echo "警告: 无法连接到板端 $BOARD_IP"
        echo "请检查网络连接或使用 --skip-deploy 跳过部署"
        exit 1
    fi

    # 上传包
    echo "上传部署包..."
    scp "$DEPLOY_DIR/$PKG_NAME" "root@$BOARD_IP:/userdata/"

    # 在板端执行部署
    echo "板端部署中..."
    ssh "root@$BOARD_IP" << 'ENDSSH'
        cd /userdata
        tar -xzf rk3568_inspection_terminal-debian11.tar.gz
        cd rk3568_inspection_terminal
        ./scripts/install_board_services.sh 2>/dev/null || true
        echo ""
        echo "部署完成! 运行 ./scripts/start_board_services.sh 启动服务"
ENDSSH

    echo ""
    echo "=========================================="
    echo "部署完成!"
    echo "=========================================="
    echo "下一步: ssh root@$BOARD_IP"
    echo "       cd /userdata/rk3568_inspection_terminal"
    echo "       ./scripts/start_board_services.sh"
else
    echo ""
    echo "跳过部署。可手动部署:"
    echo "  scp $DEPLOY_DIR/$PKG_NAME root@$BOARD_IP:/userdata/"
    echo "  ssh root@$BOARD_IP"
    echo "  cd /userdata && tar -xzf $PKG_NAME"
fi
