#!/usr/bin/env python3
"""
Independent RK3568 remote operations and health-gated OTA agent.

The deployed agent intentionally lives outside the video application runtime
tree so it can restore the previous release after a failed application switch.

设计原则:
1. 独立部署 - Edge Agent 运行在视频应用运行时树之外，这样即使应用切换失败也能恢复之前的版本
2. 健康检查门控 - 所有升级必须通过健康检查才能正式生效，否则自动回滚
3. 审计追踪 - 所有命令执行都有完整的审计日志
4. 命令安全验证 - 使用 HMAC 签名和重放保护确保命令来源可信
5. 原子操作 - 使用符号链接切换实现原子版本切换
"""

import argparse
import base64
import configparser
import hashlib
import hmac
import json
import os
import posixpath
import re
import shutil
import signal
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import urllib.parse
import urllib.request
from pathlib import Path


# =============================================================================
# 全局常量定义
# =============================================================================

# Edge Agent 版本号，用于遥测和日志记录
VERSION = "1.0.0"

# 设备ID正则表达式: 允许字母、数字、点、下划线、连字符，长度1-80字符
# 用于验证 MQTT 主题中的设备标识符
DEVICE_ID_RE = re.compile(r"^[A-Za-z0-9._-]{1,80}$")

# 版本号正则表达式: 与设备ID格式相同
VERSION_RE = re.compile(r"^[A-Za-z0-9._-]{1,80}$")

# systemd 服务名称正则表达式: 必须以 .service 结尾，允许字母、数字、下划线、@、点、连字符
SERVICE_RE = re.compile(r"^[A-Za-z0-9_.@-]{1,100}\.service$")

# 视频应用主进程名称，用于进程检测和清理
APP_PROCESS_NAME = "rk3568_inspection_terminal"

# 高风险命令集合 - 这些命令需要提供至少8字符的原因说明才能执行
# 涉及系统级操作，需要额外的审计追踪
HIGH_RISK_COMMANDS = {
    "app_upgrade",      # 应用升级 - 替换整个应用二进制
    "app_rollback",     # 应用回滚 - 恢复到之前的版本
    "config_update",    # 配置更新 - 修改传感器配置
    "config_rollback",  # 配置回滚 - 恢复之前的配置
    "model_update",     # 模型更新 - 替换AI模型文件
    "model_rollback",   # 模型回滚 - 恢复之前的模型
    "label_update",     # 标签更新 - 修改模型标签定义
    "restart_service",  # 重启服务 - 停止并重新启动应用
    "reboot_device",    # 设备重启 - 触发系统重启
}

# 模型文件名映射: 模型类型 -> 文件名
# 这些是 RKNN 格式的量化推理模型，针对 RK3568 NPU 优化
MODEL_FILES = {
    "coco": "yolov8n_coco_int8.rknn",           # COCO 通用目标检测模型
    "ppe": "yolov8n_sh17_ppe_int8.rknn",        # 安全帽/个人防护装备检测模型
    "fire": "yolov8n_fire_smoke_int8.rknn",     # 火焰/烟雾检测模型
}

# 标签文件名映射: 模型类型 -> 文件路径
# 标签文件定义了模型输出类别的文本名称
LABEL_FILES = {
    "coco": "labels/coco_trimmed.txt",           # COCO 模型标签
    "ppe": "labels/sh17_ppe_trimmed.txt",        # PPE 模型标签
    "fire": "labels/fire_smoke_labels.txt",      # 火焰烟雾模型标签
}


# =============================================================================
# 工具函数
# =============================================================================

def canonical_json(value):
    """
    将 Python 对象序列化为规范化的 JSON 字符串。

    规范化意味着:
    - 键按字母顺序排序 (sort_keys=True)
    - 无空格分隔符 (separators=(",", ":"))
    - 保留 Unicode 字符 (ensure_ascii=False)

    用途:
    - 用于生成一致的 HMAC 签名输入
    - 用于生成一致的哈希值 (审计日志链)
    - 用于日志文件的美观输出

    Args:
        value: 任意可序列化的 Python 对象

    Returns:
        str: 规范化的 JSON 字符串
    """
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=False)


def now_ms():
    """
    获取当前时间戳，以毫秒为单位。

    用于:
    - 命令有效期验证
    - 审计日志时间戳
    - 遥测数据时间戳
    - 状态文件时间戳

    Returns:
        int: 当前 Unix 时间戳（毫秒）
    """
    return int(time.time() * 1000)


def sha256_file(path):
    """
    计算文件的 SHA-256 哈希值。

    使用分块读取方式，支持任意大小的文件。
    每次读取 1MB 数据块，避免内存溢出。

    用途:
    - 验证下载包的完整性
    - 生成配置/模型的指纹
    - 审计追踪文件变更

    Args:
        path: 文件路径 (str 或 Path 对象)

    Returns:
        str: 64字符的十六进制哈希字符串
    """
    digest = hashlib.sha256()
    with open(path, "rb") as source:
        # iter(lambda: ...) 模式持续读取直到返回空字节串
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def atomic_write(path, content, mode=0o600):
    """
    以原子方式写入文件内容。

    原子写入的原理:
    1. 先写入临时文件 (.tmp-<pid>)
    2. 调用 fsync 确保数据写入磁盘
    3. 调用 os.replace() 原子替换目标文件
    4. 对目录执行 fsync 确保目录索引更新

    这种方式确保:
    - 写入过程中崩溃不会损坏原文件
    - 文件切换是原子的，读取者不会看到部分写入的内容

    Args:
        path: 目标文件路径
        content: 文件内容 (str 或 bytes)
        mode: 文件权限，默认为 0o600 (仅所有者可读写)
    """
    path = Path(path)
    # 确保父目录存在
    path.parent.mkdir(parents=True, exist_ok=True)

    # 创建临时文件，使用进程ID作为后缀确保唯一性
    temp = path.with_name(path.name + f".tmp-{os.getpid()}")

    # 使用低级文件描述符操作，避免 Python 文件对象缓冲
    flags = os.O_WRONLY | os.O_CREAT | os.O_TRUNC  # 写入/创建/截断
    fd = os.open(str(temp), flags, mode)

    try:
        # 将内容转换为字节串
        payload = content.encode("utf-8") if isinstance(content, str) else content

        # 使用 fdopen 包装文件描述符，closefd=False 防止关闭我们自己的 fd
        with os.fdopen(fd, "wb", closefd=False) as output:
            output.write(payload)
            output.flush()                          # 刷新用户空间缓冲区
            os.fsync(output.fileno())              # 确保数据写入磁盘
    finally:
        os.close(fd)  # 关闭文件描述符

    # 设置最终文件权限（写入时可能使用不同权限）
    os.chmod(temp, mode)

    # 原子替换: 这是 POSIX 标准保证的原子操作
    os.replace(temp, path)

    # 对父目录执行 fsync，确保目录条目变更持久化
    # 这对于文件系统恢复一致性很重要
    try:
        directory_fd = os.open(str(path.parent), os.O_DIRECTORY)
        try:
            os.fsync(directory_fd)
        finally:
            os.close(directory_fd)
    except OSError:
        # 某些文件系统（如内存文件系统）不支持此操作，忽略错误
        pass


def load_json(path, fallback):
    """
    安全加载 JSON 文件，提供失败时的默认值。

    捕获的异常:
    - OSError: 文件不存在或无法读取
    - ValueError: JSON 格式错误
    - TypeError: 某些边界情况

    Args:
        path: JSON 文件路径
        fallback: 加载失败时返回的默认值

    Returns:
        解析后的 Python 对象，或 fallback
    """
    try:
        with open(path, "r", encoding="utf-8") as source:
            return json.load(source)
    except (OSError, ValueError, TypeError):
        return fallback


def clean_process_output(output):
    """
    清理进程输出，用于日志记录和错误消息。

    处理内容:
    1. 解码字节串为字符串（使用 replace 错误处理）
    2. 截断到最后 2000 字符（避免日志过大）
    3. 移除 NULL 字节（可能干扰日志查看器）
    4. 去除首尾空白

    Args:
        output: 原始输出 (str 或 bytes)

    Returns:
        str: 清理后的字符串
    """
    if isinstance(output, bytes):
        output = output.decode("utf-8", errors="replace")
    return str(output or "")[-2000:].replace("\x00", "").strip()


def read_percent(paths):
    """
    从多个可能的路径读取百分比值。

    尝试读取每个路径，提取其中的百分比或数值。
    用于读取 NPU/RGA 等硬件利用率。

    匹配模式:
    - "75%" 或 "75.5%" 格式的百分比
    - 单独的浮点数或整数

    Args:
        paths: 候选文件路径列表

    Returns:
        float: 0-100 之间的百分比值，未找到时返回 0.0
    """
    for path in paths:
        try:
            text = Path(path).read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue

        # 先尝试匹配百分比格式
        values = [float(value) for value in re.findall(r"(-?\d+(?:\.\d+)?)\s*%", text)]
        if values:
            # 返回最大值（如果有多个值）
            return max(0.0, min(100.0, max(values)))

        # 回退到匹配单个数值
        match = re.search(r"(-?\d+(?:\.\d+)?)", text)
        if match:
            return max(0.0, min(100.0, float(match.group(1))))

    return 0.0


def read_thermal_temperatures():
    """
    读取系统中所有温度传感器的值。

    Linux 温度传感器位于 /sys/class/thermal/ 目录。
    每个 thermal_zone* 子目录包含:
    - type: 传感器类型描述 (如 "soc_temp", "cpu_thermal")
    - temp: 温度值（毫摄氏度）

    只记录 SOC/CPU/GPU/NPU 相关温度，这些是设备健康的关键指标。

    Returns:
        dict: 温度字典，键如 "soc_temperature_c"，值为摄氏度浮点数
    """
    temperatures = {}
    thermal_root = Path("/sys/class/thermal")

    # 遍历所有 thermal_zone* 目录
    for zone in thermal_root.glob("thermal_zone*"):
        try:
            # 读取传感器类型并转为小写便于匹配
            zone_type = (zone / "type").read_text(encoding="utf-8").strip().lower()
            # 读取温度值（毫摄氏度），转换为摄氏度
            raw = float((zone / "temp").read_text(encoding="utf-8").strip()) / 1000.0
        except (OSError, ValueError):
            continue

        # 检查传感器类型是否匹配我们关心的硬件组件
        for name in ("soc", "cpu", "gpu", "npu"):
            if name in zone_type:
                temperatures[f"{name}_temperature_c"] = raw

    return temperatures


# =============================================================================
# 配置管理类
# =============================================================================

class AgentConfig:
    """
    Edge Agent 配置解析和验证类。

    从 INI 格式配置文件读取所有配置项，包括:
    - 设备标识 (device_id, site_id)
    - MQTT 连接参数 (remote 部分)
    - 安全设置 (remote_security 部分)
    - OTA 行为参数 (ota 部分)

    配置验证规则:
    1. 生产环境必须使用 TLS
    2. 生产环境禁止匿名访问
    3. 必须提供命令签名密钥
    4. 外部连接必须使用证书认证

    属性:
        device_id: 设备唯一标识符
        site_id: 站点/位置标识符
        enable: 是否启用远程功能
        host: MQTT 代理主机地址
        port: MQTT 代理端口
        qos: MQTT 服务质量等级 (0-2)
        keepalive: MQTT 心跳间隔（秒）
        tls_enable: 是否启用 TLS
        ota_root: OTA 文件根目录
        app_path: 应用安装路径
        service_name: systemd 服务名称
        health_attempts: 健康检查最大重试次数
        health_interval_sec: 健康检查重试间隔
        health_timeout_sec: 健康检查超时时间
    """

    def __init__(self, config_path):
        """
        初始化配置解析器并加载配置文件。

        Args:
            config_path: 配置文件路径 (INI 格式)

        Raises:
            ValueError: 配置文件不存在或验证失败
        """
        # 创建配置解析器
        # interpolation=None: 禁用变量插值（如 ${var}）
        # inline_comment_prefixes: 允许 # 和 ; 作为行内注释
        parser = configparser.ConfigParser(
            interpolation=None, inline_comment_prefixes=("#", ";"))

        # 读取配置文件
        if not parser.read(config_path, encoding="utf-8"):
            raise ValueError(f"cannot read config: {config_path}")

        # 解析 [device] 部分
        self.config_path = str(Path(config_path).resolve())
        self.device_id = parser.get("device", "device_id", fallback="").strip()
        self.site_id = parser.get("device", "site_id", fallback="unknown").strip()

        # 验证 device_id 格式
        if not DEVICE_ID_RE.fullmatch(self.device_id):
            raise ValueError("invalid [device] device_id")

        # =========================================================================
        # [remote] 部分 - MQTT 连接配置
        # =========================================================================
        section = "remote"
        self.enable = parser.getboolean(section, "enable", fallback=False)
        self.host = parser.get(section, "host", fallback="127.0.0.1").strip()
        self.port = parser.getint(section, "port", fallback=1883)
        # QoS 必须在 0-2 范围内
        self.qos = max(0, min(parser.getint(section, "qos", fallback=1), 2))
        # keepalive 至少 10 秒
        self.keepalive = max(10, parser.getint(section, "keepalive", fallback=30))
        self.username = parser.get(section, "username", fallback="").strip()
        self.password_file = parser.get(section, "password_file", fallback="").strip()

        # TLS 配置
        self.tls_enable = parser.getboolean(section, "tls_enable", fallback=False)
        self.ca_file = parser.get(section, "ca_file", fallback="").strip()
        self.cert_file = parser.get(section, "cert_file", fallback="").strip()
        self.key_file = parser.get(section, "key_file", fallback="").strip()
        self.tls_insecure = parser.getboolean(section, "tls_insecure", fallback=False)

        # 访问控制
        self.allow_anonymous = parser.getboolean(section, "allow_anonymous", fallback=False)
        self.security_mode = parser.get(section, "security_mode", fallback="production").strip().lower()

        # 遥测和状态发布间隔
        self.telemetry_interval = max(
            1.0, parser.getfloat(section, "telemetry_interval_sec", fallback=2.0))
        self.status_interval = max(
            5.0, parser.getfloat(section, "status_interval_sec", fallback=15.0))
        # 应用指标文件路径（由主应用生成）
        self.metrics_path = parser.get(
            section, "metrics_path", fallback="/tmp/rk3568_app_metrics.json").strip()

        # =========================================================================
        # [remote_security] 部分 - 命令安全验证配置
        # =========================================================================
        security = "remote_security"
        self.signing_key_file = parser.get(
            security, "command_signing_key_file", fallback="").strip()
        # 重放攻击防护状态文件路径
        self.replay_state_file = parser.get(
            security, "replay_state_file",
            fallback="/userdata/rk3568_edge_agent/state/replay.json").strip()
        # 允许的时钟偏差（毫秒），处理服务器和设备时间不同步
        self.allowed_clock_skew_ms = max(
            0, parser.getint(security, "allowed_clock_skew_ms", fallback=300000))
        # 保留的最大重放记录数（限制状态文件增长）
        self.max_replay_records = max(
            100, parser.getint(security, "max_replay_records", fallback=4096))

        # =========================================================================
        # [ota] 部分 - OTA 升级配置
        # =========================================================================
        ota = "ota"
        self.ota_root = Path(parser.get(
            ota, "root", fallback="/userdata/rk3568_ota").strip())
        self.app_path = Path(parser.get(
            ota, "app_path", fallback="/userdata/rk3568_inspection_terminal").strip())
        # 包签名验证公钥路径
        self.package_public_key = parser.get(
            ota, "package_public_key", fallback="").strip()
        # 是否允许 HTTP 下载（不安全，仅用于开发）
        self.allow_http = parser.getboolean(ota, "allow_http", fallback=False)
        # 允许下载的白名单主机列表
        self.trusted_download_hosts = {
            item.strip() for item in parser.get(
                ota, "trusted_download_hosts", fallback="").split(",") if item.strip()
        }

        # 包大小限制
        self.max_package_bytes = max(
            1024 * 1024,
            parser.getint(ota, "max_package_bytes", fallback=700 * 1024 * 1024))
        self.max_unpacked_bytes = max(
            self.max_package_bytes,
            parser.getint(ota, "max_unpacked_bytes", fallback=2 * 1024 * 1024 * 1024))
        self.max_unpack_files = max(
            100, parser.getint(ota, "max_unpack_files", fallback=20000))

        # 健康检查配置
        self.health_attempts = max(1, parser.getint(ota, "health_attempts", fallback=3))
        self.health_interval_sec = max(
            1, parser.getint(ota, "health_interval_sec", fallback=5))
        self.health_timeout_sec = max(
            10, parser.getint(ota, "health_timeout_sec", fallback=90))

        # 保留的旧版本数量
        self.max_retained_releases = max(
            2, parser.getint(ota, "max_retained_releases", fallback=4))

        # 服务名称
        self.service_name = parser.get(
            ota, "service_name", fallback="rk_video_ai.service").strip()
        if not SERVICE_RE.fullmatch(self.service_name):
            raise ValueError("invalid [ota] service_name")

        # 持久化目录列表 - 这些目录在版本切换时保持数据不变
        persistent = parser.get(
            ota, "persistent_directories", fallback="data").split(",")
        self.persistent_directories = tuple(
            name.strip() for name in persistent if name.strip())
        # 验证目录名安全性
        if any(not re.fullmatch(r"[A-Za-z0-9._-]+", name)
               or name in {".", ".."} for name in self.persistent_directories):
            raise ValueError("invalid [ota] persistent_directories")

        # =====================================================================
        # 派生路径计算
        # =====================================================================
        # 状态目录 = 重放状态文件的父目录
        self.state_dir = Path(self.replay_state_file).parent
        # 审计日志文件: {state_dir}/../logs/audit.jsonl
        self.audit_file = self.state_dir.parent / "logs" / "audit.jsonl"
        # OTA 状态文件: {ota_root}/state.json
        self.ota_state_file = self.ota_root / "state.json"

        # 执行最终验证
        self._validate()

    def _validate(self):
        """
        执行配置验证规则检查。

        验证规则:
        1. MQTT 端点地址和端口有效
        2. 生产环境外部连接必须使用 TLS
        3. 禁止 tls_insecure 选项（不安全）
        4. 安全模式必须是 development 或 production
        5. 生产环境禁止匿名访问
        6. 生产环境必须提供设备身份认证
        7. TLS 必须提供 CA 证书
        8. 必须提供命令签名密钥文件

        Raises:
            ValueError: 任何验证规则失败
        """
        # 基本连接验证
        if not self.host or not (1 <= self.port <= 65535):
            raise ValueError("invalid remote MQTT endpoint")

        # 检查是否本地连接（回环地址）
        loopback = self.host in {"127.0.0.1", "localhost", "::1"}

        # 生产环境外部连接必须使用 TLS
        if self.enable and not self.tls_enable and not loopback:
            raise ValueError("external remote MQTT requires TLS")

        # 禁止使用不安全的 TLS 选项
        if self.tls_insecure:
            raise ValueError("remote MQTT tls_insecure is forbidden")

        # 安全模式验证
        if self.security_mode not in {"development", "production"}:
            raise ValueError("remote security_mode must be development or production")

        # 匿名访问限制
        if self.allow_anonymous and (self.security_mode == "production" or not loopback):
            raise ValueError("remote MQTT anonymous access is forbidden")

        # 生产环境认证要求
        if self.security_mode == "production" and not self.username and not self.cert_file:
            raise ValueError("production remote MQTT requires a device identity")

        # TLS 配置验证
        if self.tls_enable and not self.ca_file:
            raise ValueError("remote MQTT TLS requires ca_file")

        # 命令签名密钥验证
        if not self.signing_key_file:
            raise ValueError("command_signing_key_file is required")
        if not Path(self.signing_key_file).is_file():
            raise ValueError("command signing key file is missing")

        # MQTT 密码文件验证（如果指定了用户名）
        if self.password_file and not Path(self.password_file).is_file():
            raise ValueError("MQTT password_file is missing")

    def signing_key(self):
        """
        获取命令签名密钥。

        读取密钥文件并验证最小长度要求。
        密钥用于 HMAC-SHA256 命令签名验证。

        Returns:
            bytes: 原始密钥字节（已去除首尾空白）

        Raises:
            ValueError: 密钥文件不存在或长度不足
        """
        key = Path(self.signing_key_file).read_bytes().strip()
        if len(key) < 32:
            raise ValueError("command signing key must contain at least 32 bytes")
        return key


# =============================================================================
# 审计日志类
# =============================================================================

class AuditLog:
    """
    不可变的链式审计日志实现。

    设计特点:
    1. 链式哈希 - 每条记录包含前一条记录的哈希，形成审计链
    2. 线程安全 - 使用锁保护文件写入
    3. 追加模式 - 只支持追加，不支持修改或删除
    4. JSONL 格式 - 每行一个 JSON 对象，便于流式处理

    用途:
    - 记录所有命令执行结果
    - 提供操作审计追踪
    - 支持完整性验证

    文件格式 (audit.jsonl):
    每行是一个 JSON 对象:
    {
        "ts_ms": 1234567890000,        # 时间戳（毫秒）
        "event": "app_upgrade",        # 事件类型
        "success": true,               # 是否成功
        "details": {...},              # 事件详情
        "prev_hash": "abc123...",      # 前一条记录的哈希
        "record_hash": "def456..."     # 本记录的哈希
    }
    """

    def __init__(self, path):
        """
        初始化审计日志，加载现有哈希链。

        Args:
            path: 审计日志文件路径
        """
        self.path = Path(path)
        # 确保父目录存在
        self.path.parent.mkdir(parents=True, exist_ok=True)
        # 文件写入锁
        self.lock = threading.Lock()
        # 上一条记录的哈希（用于链式哈希）
        self.previous_hash = ""

        # 加载现有日志文件的最后一条哈希
        try:
            with self.path.open("rb") as source:
                for line in source:
                    if line.strip():
                        self.previous_hash = json.loads(line).get("record_hash", "")
        except (OSError, ValueError):
            # 文件不存在或格式错误，从头开始
            self.previous_hash = ""

    def append(self, event, success, details=None):
        """
        追加一条审计日志记录。

        Args:
            event: 事件类型字符串 (如 "app_upgrade", "command_rejected")
            success: 操作是否成功
            details: 事件详情字典（可选）
        """
        with self.lock:
            # 构建记录（尚未包含 record_hash）
            record = {
                "ts_ms": now_ms(),                    # 时间戳
                "event": event,                       # 事件类型
                "success": bool(success),             # 成功标志
                "details": details or {},             # 详情
                "prev_hash": self.previous_hash,      # 前一条哈希
            }

            # 计算本记录的哈希: SHA256(prev_hash + canonical_json(record))
            record_hash = hashlib.sha256(
                (self.previous_hash + canonical_json(record)).encode("utf-8")
            ).hexdigest()
            record["record_hash"] = record_hash

            # 写入文件并同步到磁盘
            with self.path.open("a", encoding="utf-8") as output:
                output.write(canonical_json(record) + "\n")
                output.flush()
                os.fsync(output.fileno())

            # 更新链式哈希
            self.previous_hash = record_hash


# =============================================================================
# 命令验证器类
# =============================================================================

class CommandVerifier:
    """
    MQTT 命令签名验证和重放攻击防护。

    安全机制:
    1. 签名验证 - 使用 HMAC-SHA256 验证命令完整性
    2. 时间戳验证 - 检查命令是否过期
    3. 时钟偏差容许 - 允许一定的时间误差
    4. 重放保护 - 记录已执行的命令ID和随机数

    验证流程:
    1. 检查必需字段存在
    2. 验证设备ID匹配
    3. 验证时间戳有效性（发行时间、过期时间、时钟偏差）
    4. 验证 HMAC 签名
    5. 检查是否为重复命令（重放保护）
    6. 记录命令ID和随机数
    """

    def __init__(self, config):
        """
        初始化命令验证器。

        Args:
            config: AgentConfig 实例
        """
        self.config = config
        # 加载签名密钥
        self.key = config.signing_key()

        # 加载重放保护状态
        self.path = Path(config.replay_state_file)
        state = load_json(self.path, {})

        # 恢复已执行的命令ID和随机数列表
        self.commands = list(state.get("commands", []))[-config.max_replay_records:]
        self.nonces = list(state.get("nonces", []))[-config.max_replay_records:]

        # 用于快速查找的集合
        self.command_set = set(self.commands)
        self.nonce_set = set(self.nonces)

        # 写入锁
        self.lock = threading.Lock()

    def verify_and_record(self, command):
        """
        验证命令签名并记录到重放保护状态。

        Args:
            command: 命令字典，应包含:
                - cmd_id: 命令唯一标识
                - device_id: 目标设备ID
                - cmd_type: 命令类型
                - issued_at: 发行时间戳（毫秒）
                - expires_at: 过期时间戳（毫秒）
                - nonce: 随机数（防重放）
                - signature: HMAC-SHA256 签名

        Returns:
            验证通过的原命令对象

        Raises:
            ValueError: 验证失败的原因
        """
        # =====================================================================
        # 1. 基本结构验证
        # =====================================================================
        if not isinstance(command, dict):
            raise ValueError("command must be an object")

        # 检查所有必需字段
        required = ("cmd_id", "device_id", "cmd_type", "issued_at", "expires_at", "nonce", "signature")
        for key in required:
            if key not in command:
                raise ValueError(f"missing command field: {key}")

        # =====================================================================
        # 2. 目标设备验证
        # =====================================================================
        if command["device_id"] != self.config.device_id:
            raise ValueError("command targets another device")

        # =====================================================================
        # 3. 时间戳验证
        # =====================================================================
        issued_at = int(command["issued_at"])
        expires_at = int(command["expires_at"])
        current = now_ms()

        # 过期时间必须大于发行时间
        if expires_at <= issued_at:
            raise ValueError("invalid command expiry")

        # 命令不能已过期
        if expires_at < current:
            raise ValueError("command expired")

        # 发行时间不能太未来（防止利用未来时间戳攻击）
        if issued_at > current + self.config.allowed_clock_skew_ms:
            raise ValueError("command issued in the future")

        # =====================================================================
        # 4. 签名验证
        # =====================================================================
        cmd_id = str(command["cmd_id"])
        nonce = str(command["nonce"])

        # 验证 ID 和 nonce 的长度限制
        if not cmd_id or not nonce or len(cmd_id) > 128 or len(nonce) > 256:
            raise ValueError("invalid command identity")

        # 计算期望的签名: HMAC-SHA256(key, canonical_json(command without signature))
        unsigned = {key: value for key, value in command.items() if key != "signature"}
        expected = hmac.new(
            self.key, canonical_json(unsigned).encode("utf-8"), hashlib.sha256
        ).hexdigest()

        # 使用恒定时间比较防止时序攻击
        if not hmac.compare_digest(expected, str(command["signature"])):
            raise ValueError("command signature mismatch")

        # =====================================================================
        # 5. 重放保护检查和记录
        # =====================================================================
        with self.lock:
            # 检查命令ID或随机数是否已使用
            if cmd_id in self.command_set or nonce in self.nonce_set:
                raise ValueError("duplicate command or nonce")

            # 记录命令ID和随机数
            self.commands.append(cmd_id)
            self.nonces.append(nonce)

            # 限制列表大小，防止状态文件无限增长
            self.commands = self.commands[-self.config.max_replay_records:]
            self.nonces = self.nonces[-self.config.max_replay_records:]

            # 更新快速查找集合
            self.command_set = set(self.commands)
            self.nonce_set = set(self.nonces)

            # 持久化重放保护状态
            atomic_write(self.path, canonical_json({
                "commands": self.commands,
                "nonces": self.nonces,
                "updated_at": int(time.time()),
            }) + "\n")

        return command


# =============================================================================
# MQTT 传输层类
# =============================================================================

class MqttTransport:
    """
    基于 mosquitto 命令行工具的 MQTT 传输层。

    设计决策:
    - 使用命令行工具而非库，简化部署和依赖管理
    - 支持 TLS 客户端证书认证
    - 内置重连和退避逻辑

    发布 (publish):
    - 使用 mosquitto_pub 命令
    - 支持保留消息和 QoS 配置

    订阅 (messages):
    - 使用 mosquitto_sub 命令
    - 返回生成器，惰性获取消息
    - 内置重连和指数退避
    - 使用制表符分隔符解析主题和消息
    """

    def __init__(self, config):
        """
        初始化 MQTT 传输层。

        Args:
            config: AgentConfig 实例
        """
        self.config = config
        # 停止事件，用于优雅关闭
        self.stop_event = threading.Event()
        # 当前订阅进程
        self.subscriber = None

    def _common_args(self):
        """
        构建 mosquitto 命令的通用参数。

        包括连接参数（主机、端口、QoS、心跳）
        和认证参数（用户名、密码、证书）。

        Returns:
            list: mosquitto 命令参数列表
        """
        args = ["-h", self.config.host, "-p", str(self.config.port),
                "-q", str(self.config.qos), "-k", str(self.config.keepalive)]

        # 用户名认证
        if self.config.username:
            args += ["-u", self.config.username]

        # 密码文件认证
        if self.config.password_file:
            password = Path(self.config.password_file).read_text(encoding="utf-8").strip()
            args += ["-P", password]

        # TLS 配置
        if self.config.tls_enable:
            args += ["--cafile", self.config.ca_file]
            if self.config.cert_file:
                args += ["--cert", self.config.cert_file]
            if self.config.key_file:
                args += ["--key", self.config.key_file]

        return args

    def publish(self, topic, payload, retain=False, qos=None):
        """
        发布 MQTT 消息。

        Args:
            topic: MQTT 主题
            payload: 消息载荷（将被序列化为 JSON）
            retain: 是否设置为保留消息
            qos: 服务质量等级（None 使用默认）

        Returns:
            bool: 发布是否成功
        """
        args = ["mosquitto_pub"] + self._common_args()
        # 覆盖 QoS 参数
        args[args.index("-q") + 1] = str(self.config.qos if qos is None else qos)
        args += ["-t", topic, "-m", canonical_json(payload)]

        if retain:
            args.append("-r")

        # 执行发布命令，设置 15 秒超时
        completed = subprocess.run(
            args, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
            timeout=15, check=False, text=True)
        return completed.returncode == 0

    def messages(self):
        """
        MQTT 消息订阅生成器。

        订阅指定设备的命令主题: devices/{device_id}/command
        使用制表符分隔主题和消息: "topic\tmessage"

        重连逻辑:
        - 连接失败后使用指数退避
        - 最大退避时间 30 秒
        - 收到消息后重置退避时间

        Yields:
            str: 消息载荷（JSON 字符串）
        """
        topic = f"devices/{self.config.device_id}/command"
        backoff = 1  # 初始退避时间（秒）

        while not self.stop_event.is_set():
            # 构建订阅命令
            args = ["mosquitto_sub"] + self._common_args() + [
                "-t", topic, "-F", "%t\t%p"]  # 制表符分隔主题和载荷

            try:
                # 启动订阅进程
                self.subscriber = subprocess.Popen(
                    args, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                    text=True, bufsize=1)
                backoff = 1  # 连接成功，重置退避

                # 逐行读取消息
                while not self.stop_event.is_set():
                    line = self.subscriber.stdout.readline()
                    if not line:
                        # EOF 表示连接断开
                        break

                    # 解析制表符分隔的主题和消息
                    _, separator, payload = line.rstrip("\n").partition("\t")
                    if separator:
                        yield payload

            except OSError:
                # 命令执行失败（如 mosquitto_sub 未安装）
                pass

            finally:
                # 清理订阅进程
                if self.subscriber and self.subscriber.poll() is None:
                    self.subscriber.terminate()
                    try:
                        self.subscriber.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        self.subscriber.kill()
                self.subscriber = None

            # 指数退避等待
            self.stop_event.wait(backoff)
            backoff = min(backoff * 2, 30)  # 最大 30 秒

    def close(self):
        """
        关闭 MQTT 传输层。

        设置停止事件并终止订阅进程。
        """
        self.stop_event.set()
        if self.subscriber and self.subscriber.poll() is None:
            self.subscriber.terminate()


# =============================================================================
# OTA 安装器类
# =============================================================================

class OTAInstaller:
    """
    远程 OTA 升级核心引擎。

    功能:
    - 应用升级/回滚（健康检查门控）
    - 配置更新/回滚
    - 模型更新/回滚
    - 标签文件更新

    目录结构:
    {ota_root}/
    ├── current -> releases/xxx     # 当前版本符号链接
    ├── previous -> releases/yyy    # 上一个版本符号链接
    ├── releases/
    │   ├── version1-cmdid/         # 发布版本目录
    │   └── version2-cmdid/
    ├── staging/cmdid/              # 临时暂存目录
    ├── backups/                    # 备份目录
    │   ├── config/                 # 配置文件备份
    │   ├── model/                  # 模型备份
    │   └── label/                  # 标签备份
    ├── persistent/                 # 持久化数据目录
    │   └── data/
    └── state.json                  # OTA 状态文件

    安全特性:
    - 包签名验证（使用公钥验证明文清单）
    - URL 白名单验证
    - tar 包内容安全检查（路径遍历防护）
    - 大小限制验证
    - 健康检查门控
    - 自动回滚机制
    """

    def __init__(self, config, audit, progress):
        """
        初始化 OTA 安装器。

        Args:
            config: AgentConfig 实例
            audit: AuditLog 实例（用于记录操作）
            progress: 进度回调函数 (cmd_id, percent, status)
        """
        self.config = config
        self.audit = audit
        self.progress = progress  # 进度回调函数
        self.lock = threading.Lock()  # 操作锁，防止并发升级

        # 确保 OTA 根目录和子目录存在
        self.config.ota_root.mkdir(parents=True, exist_ok=True)
        for name in ("releases", "staging", "backups"):
            (self.config.ota_root / name).mkdir(parents=True, exist_ok=True)

    # =========================================================================
    # 符号链接属性
    # =========================================================================

    @property
    def current_link(self):
        """当前版本符号链接路径: {ota_root}/current"""
        return self.config.ota_root / "current"

    @property
    def previous_link(self):
        """上一版本符号链接路径: {ota_root}/previous"""
        return self.config.ota_root / "previous"

    # =========================================================================
    # URL 安全验证
    # =========================================================================

    def _safe_url(self, url):
        """
        验证下载 URL 的安全性。

        验证规则:
        1. 必须是 https:// 或 http:// 协议
        2. 必须有有效的主机名
        3. HTTP 协议需要配置允许（仅开发环境）
        4. 主机必须在白名单中（如果配置了白名单）

        Args:
            url: 下载 URL

        Raises:
            ValueError: URL 不安全
        """
        parsed = urllib.parse.urlsplit(url)

        # 协议和主机验证
        if parsed.scheme not in {"https", "http"} or not parsed.hostname:
            raise ValueError("invalid package URL")

        # HTTP 需要显式允许
        if parsed.scheme == "http" and not self.config.allow_http:
            raise ValueError("plain HTTP package download is disabled")

        # 主机白名单验证
        if (self.config.trusted_download_hosts and
                parsed.hostname not in self.config.trusted_download_hosts):
            raise ValueError("package host is not trusted")

    # =========================================================================
    # 下载功能
    # =========================================================================

    def _download(self, url, destination, expected_size):
        """
        下载文件到目标路径。

        特性:
        - 分块下载，避免内存溢出
        - 进度追踪（记录已下载字节数）
        - 大小限制验证
        - User-Agent 标识

        Args:
            url: 下载 URL
            destination: 目标文件路径
            expected_size: 期望的文件大小（字节），0 表示不验证

        Returns:
            int: 实际下载的字节数

        Raises:
            ValueError: 大小超限或大小不匹配
        """
        self._safe_url(url)

        # 创建请求，添加 User-Agent
        request = urllib.request.Request(url, headers={"User-Agent": f"rk3568-edge-agent/{VERSION}"})

        total = 0  # 已下载字节数
        with urllib.request.urlopen(request, timeout=30) as response, open(destination, "wb") as output:
            while True:
                # 读取 1MB 数据块
                chunk = response.read(1024 * 1024)
                if not chunk:
                    break
                total += len(chunk)

                # 检查大小限制
                if total > self.config.max_package_bytes:
                    raise ValueError("package exceeds configured size limit")

                output.write(chunk)
            output.flush()
            os.fsync(output.fileno())

        # 验证大小（如果提供了期望大小）
        if expected_size and total != int(expected_size):
            raise ValueError("package size mismatch")

        return total

    # =========================================================================
    # 签名验证
    # =========================================================================

    def _verify_manifest(self, artifact, downloaded):
        """
        验证下载包的签名和完整性。

        验证内容:
        1. 清单存在且签名存在
        2. 清单 SHA256 与 artifact 中的 SHA256 匹配
        3. 清单大小与 artifact 中的 size 匹配
        4. 目标平台正确 (rk3568-aarch64)
        5. 下载文件 SHA256 与 artifact 中的 SHA256 匹配
        6. 签名使用配置的公钥验证通过

        Args:
            artifact: 工件元数据（包含 manifest、signature、sha256、size）
            downloaded: 下载的文件路径

        Returns:
            dict: 验证通过的清单对象

        Raises:
            ValueError: 验证失败
        """
        manifest = artifact.get("manifest")
        signature = artifact.get("signature", "")

        # 清单和签名必须存在
        if not isinstance(manifest, dict) or not signature:
            raise ValueError("signed package manifest is required")

        # 验证清单的完整性
        if manifest.get("sha256") != artifact.get("sha256"):
            raise ValueError("manifest SHA256 mismatch")
        if int(manifest.get("size", -1)) != int(artifact.get("size", -2)):
            raise ValueError("manifest size mismatch")

        # 验证目标平台
        if manifest.get("target_platform") != "rk3568-aarch64":
            raise ValueError("package targets another platform")

        # 验证文件 SHA256
        if sha256_file(downloaded) != str(artifact.get("sha256", "")).lower():
            raise ValueError("package SHA256 mismatch")

        # 验证公钥存在
        if not self.config.package_public_key or not Path(self.config.package_public_key).is_file():
            raise ValueError("package verification public key is missing")

        # 解码签名
        try:
            signature_bytes = base64.b64decode(signature, validate=True)
        except ValueError as error:
            raise ValueError("invalid package signature encoding") from error

        # 使用 openssl 验证签名
        with tempfile.TemporaryDirectory(prefix="rk3568-signature-") as temp_dir:
            data_path = Path(temp_dir) / "manifest.json"
            sig_path = Path(temp_dir) / "manifest.sig"

            # 写入清单和签名文件
            data_path.write_text(canonical_json(manifest), encoding="utf-8")
            sig_path.write_bytes(signature_bytes)

            # 执行签名验证
            result = subprocess.run([
                "openssl", "dgst", "-sha256", "-verify",
                self.config.package_public_key, "-signature", str(sig_path), str(data_path),
            ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=15, check=False)

        if result.returncode != 0:
            raise ValueError("package signature verification failed")

        return manifest

    # =========================================================================
    # 安全 tar 提取
    # =========================================================================

    def _safe_extract(self, archive, destination):
        """
        安全地提取 tar.gz 压缩包。

        安全检查:
        1. 绝对路径禁止
        2. 路径遍历 (..) 禁止
        3. 符号链接禁止
        4. 设备文件禁止
        5. 文件数量和总大小限制

        Args:
            archive: 压缩包路径
            destination: 目标目录（将创建）

        Raises:
            ValueError: 任何安全检查失败
        """
        destination = Path(destination)
        destination.mkdir(parents=True, exist_ok=False)

        total = 0
        count = 0

        with tarfile.open(archive, "r:gz") as bundle:
            members = bundle.getmembers()
            for member in members:
                count += 1
                total += max(0, member.size)

                # 检查数量和大小限制
                if count > self.config.max_unpack_files or total > self.config.max_unpacked_bytes:
                    raise ValueError("unpacked package exceeds configured limits")

                member_path = Path(member.name)

                # 路径安全检查
                if (member_path.is_absolute() or ".." in member_path.parts or
                        member.islnk() or member.isdev()):
                    raise ValueError("unsafe entry in application package")

                target = destination / member_path
                target.parent.mkdir(parents=True, exist_ok=True)

                # 根据条目类型处理
                if member.isdir():
                    target.mkdir(parents=True, exist_ok=True)
                elif member.isfile():
                    source = bundle.extractfile(member)
                    if source is None:
                        raise ValueError("cannot read package entry")
                    with open(target, "wb") as output:
                        shutil.copyfileobj(source, output, 1024 * 1024)
                    os.chmod(target, member.mode & 0o777)
                elif member.issym():
                    # 符号链接安全检查
                    link_name = member.linkname
                    resolved = posixpath.normpath(
                        posixpath.join(str(member_path.parent), link_name))
                    if (not link_name or posixpath.isabs(link_name) or
                            resolved == ".." or resolved.startswith("../")):
                        raise ValueError("unsafe symbolic link in application package")
                    os.symlink(link_name, target)
                else:
                    raise ValueError("unsupported entry in application package")

    # =========================================================================
    # 发布包验证
    # =========================================================================

    def _validate_release(self, release):
        """
        验证发布包包含必需的文件。

        必需文件:
        - bin/rk3568_inspection_terminal: 主程序（必须是 AArch64 ELF 可执行文件）
        - config/sensors.ini: 配置文件
        - scripts/board/start_all.sh: 启动脚本
        - scripts/board/health_probe.sh: 健康检查脚本

        Args:
            release: 发布目录路径

        Raises:
            ValueError: 缺少必需文件或文件格式不正确
        """
        required = [
            release / "bin" / "rk3568_inspection_terminal",
            release / "config" / "sensors.ini",
            release / "scripts" / "board" / "start_all.sh",
            release / "scripts" / "board" / "health_probe.sh",
        ]

        for path in required:
            if not path.is_file():
                raise ValueError(f"application package missing {path.relative_to(release)}")

        # 验证主程序是有效的 AArch64 ELF
        binary = required[0]
        header = binary.read_bytes()[:20]

        # ELF 头验证: 0x7F "ELF" + ELFCLASS64 (183) + ELFDATA2LSB (1)
        if (len(header) < 20 or
            header[:4] != b"\x7fELF" or
            int.from_bytes(header[18:20], "little") != 183):  # EM_AARCH64 = 183
            raise ValueError("application binary is not AArch64 ELF")

        if not os.access(binary, os.X_OK):
            raise ValueError("application binary is not executable")

    @staticmethod
    def _runtime_script(release, name):
        """
        查找运行时脚本。

        优先查找 scripts/board/{name}，回退到 scripts/{name}。
        允许版本目录中有自定义脚本。

        Args:
            release: 发布目录路径
            name: 脚本名称

        Returns:
            Path: 脚本路径
        """
        board_script = Path(release) / "scripts" / "board" / name
        if board_script.is_file():
            return board_script
        return Path(release) / "scripts" / name

    # =========================================================================
    # 符号链接操作
    # =========================================================================

    def _replace_link(self, link, target):
        """
        安全地替换符号链接。

        使用临时文件确保原子性。

        Args:
            link: 符号链接路径
            target: 目标目录路径
        """
        temporary = link.with_name(link.name + f".tmp-{os.getpid()}")
        try:
            temporary.unlink()
        except FileNotFoundError:
            pass
        os.symlink(str(target), temporary)
        os.replace(temporary, link)

    @staticmethod
    def _remove_link(link):
        """
        安全地删除符号链接。

        Args:
            link: 符号链接路径
        """
        try:
            link.unlink()
        except FileNotFoundError:
            pass

    @staticmethod
    def _release_manifest_path(release):
        """
        获取发布清单文件路径。

        清单文件存储在发布目录内，用于版本识别。

        Args:
            release: 发布目录路径

        Returns:
            Path: 清单文件路径 (.release-manifest.json)
        """
        return Path(release) / ".release-manifest.json"

    def _release_version(self, release, fallback="bootstrap"):
        """
        读取发布版本号。

        Args:
            release: 发布目录路径
            fallback: 版本号无效时使用的默认值

        Returns:
            str: 版本号字符串
        """
        manifest = load_json(self._release_manifest_path(release), {})
        version = str(manifest.get("version", fallback))
        return version if VERSION_RE.fullmatch(version) else fallback

    def _write_release_manifest(self, release, manifest):
        """
        写入发布清单文件。

        Args:
            release: 发布目录路径
            manifest: 清单字典
        """
        atomic_write(
            self._release_manifest_path(release),
            canonical_json(manifest) + "\n", mode=0o644)

    # =========================================================================
    # 旧版本清理
    # =========================================================================

    def _cleanup_releases(self, extra_keep=()):
        """
        清理旧的发布版本。

        保留策略:
        1. 始终保留 current 和 previous 指向的版本
        2. 保留 extra_keep 中指定的版本
        3. 按修改时间排序，保留最新的 max_retained_releases 个

        Args:
            extra_keep: 额外需要保留的路径元组
        """
        releases_root = self.config.ota_root / "releases"

        # 构建保护集合
        protected = {Path(path).resolve() for path in extra_keep}
        for link in (self.current_link, self.previous_link):
            if link.is_symlink():
                try:
                    protected.add(link.resolve(strict=True))
                except OSError:
                    pass

        # 获取所有发布目录，按时间排序
        releases = sorted(
            (path for path in releases_root.iterdir()
             if path.is_dir() and not path.name.startswith(".incoming-")),
            key=lambda path: path.stat().st_mtime,
            reverse=True)

        # 选择需要保留的版本
        keep = set(protected)
        for release in releases:
            if len(keep) >= self.config.max_retained_releases:
                break
            keep.add(release.resolve())

        # 删除不需要保留的版本
        for release in releases:
            if release.resolve() not in keep:
                shutil.rmtree(release)

    # =========================================================================
    # 持久化存储管理
    # =========================================================================

    def _attach_persistent_storage(self, release, migrate_existing=False):
        """
        将持久化存储附加到发布目录。

        持久化存储用于在版本切换时保留用户数据。
        通过符号链接实现，链接到 {ota_root}/persistent/{name}。

        Args:
            release: 发布目录路径
            migrate_existing: 是否迁移已存在的数据

        Raises:
            ValueError: 安全检查失败
        """
        persistent_root = self.config.ota_root / "persistent"
        persistent_root.mkdir(parents=True, exist_ok=True)

        for name in self.config.persistent_directories:
            source = Path(release) / name
            destination = persistent_root / name

            # 如果源已经是符号链接且指向正确位置，跳过
            if source.is_symlink():
                if source.resolve(strict=False) != destination.resolve(strict=False):
                    raise ValueError(f"release {name} points outside persistent storage")
                continue

            # 如果目标不存在
            if not destination.exists():
                if migrate_existing and source.is_dir():
                    # 迁移现有数据到持久化存储
                    os.rename(source, destination)
                else:
                    destination.mkdir(parents=True)

            # 检查源的状态
            if source.exists():
                if not source.is_dir():
                    raise ValueError(f"release persistent path is not a directory: {name}")
                # 源目录必须为空（不应该有持久化数据）
                if any(source.iterdir()):
                    raise ValueError(f"application package must not contain persistent data: {name}")
                source.rmdir()

            # 创建符号链接
            os.symlink(str(destination), source)

    # =========================================================================
    # 引导迁移
    # =========================================================================

    def _ensure_release_layout(self):
        """
        确保发布布局正确，必要时执行引导迁移。

        引导迁移发生在首次运行 OTA 安装器时:
        1. 将现有应用目录移动到 releases/bootstrap-{timestamp}/
        2. 创建 current 符号链接
        3. 创建从 app_path 到 current 的符号链接
        4. 设置持久化存储链接

        Returns:
            Path: 引导版本的路径

        Raises:
            ValueError: 应用目录缺失或损坏
        """
        app_path = self.config.app_path

        # 如果 app_path 已经是符号链接，说明已完成迁移
        if app_path.is_symlink():
            active = app_path.resolve(strict=True)
            if not self.current_link.exists():
                self._replace_link(self.current_link, active)
            self._attach_persistent_storage(active, migrate_existing=True)
            return active

        # app_path 不是目录，说明有问题
        if not app_path.is_dir():
            raise ValueError("current application directory is missing")

        # 执行引导迁移
        release = self.config.ota_root / "releases" / f"bootstrap-{int(time.time())}"
        os.rename(app_path, release)

        try:
            # 创建符号链接
            self._replace_link(self.current_link, release)
            os.symlink(str(self.current_link), app_path)
            self._attach_persistent_storage(release, migrate_existing=True)
            self._write_release_manifest(release, {
                "type": "bootstrap",
                "version": "bootstrap",
                "migrated_at": now_ms(),
            })
        except Exception:
            # 迁移失败，回滚
            try:
                app_path.unlink()
            except OSError:
                pass

            # 恢复持久化数据位置
            persistent_data = self.config.ota_root / "persistent" / "data"
            release_data = release / "data"
            if persistent_data.exists() and not release_data.exists():
                os.rename(persistent_data, release_data)

            os.rename(release, app_path)
            raise

        return release

    # =========================================================================
    # 应用启停控制
    # =========================================================================

    def _stop_application(self):
        """
        停止当前运行的应用。

        停止流程:
        1. 尝试运行 stop 脚本（如果有）
        2. 使用 systemctl 停止服务

        超时: 45 秒
        """
        script = self._runtime_script(self.config.app_path, "start_all.sh")
        if script.is_file():
            subprocess.run([str(script), "stop"], timeout=45, check=False)

        subprocess.run(
            ["systemctl", "stop", self.config.service_name],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            timeout=45, check=False)

    def _service_active(self):
        """
        检查 systemd 服务是否处于活跃状态。

        Returns:
            bool: 服务是否活跃
        """
        result = subprocess.run(
            ["systemctl", "is-active", "--quiet", self.config.service_name],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            timeout=10, check=False)
        return result.returncode == 0

    def _start_application(self):
        """
        启动应用。

        启动流程:
        1. 优先使用 systemctl 启动服务（如果单元文件存在）
        2. 回退到 start_all.sh 脚本

        超时: systemctl 45 秒，脚本 60 秒

        Raises:
            ValueError: 启动失败
        """
        script = self._runtime_script(self.config.app_path, "start_all.sh")

        # 优先使用 systemd
        unit = subprocess.run(
            ["systemctl", "cat", self.config.service_name],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            timeout=10, check=False)

        if unit.returncode == 0:
            # systemd 单元存在，尝试启动
            result = subprocess.run(
                ["systemctl", "start", self.config.service_name],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                timeout=45, check=False)
            if result.returncode == 0 and self._service_active():
                return
            systemd_error = (
                "systemd start did not activate service"
                if result.returncode == 0
                else f"systemd start failed with exit code {result.returncode}"
            )
        else:
            systemd_error = "systemd unit is not installed"

        # 回退到脚本启动
        if not script.is_file():
            raise ValueError(f"application start failed: {systemd_error}")

        result = subprocess.run([str(script), "start"], timeout=60, check=False)
        if result.returncode != 0:
            raise ValueError(
                f"application start failed: {systemd_error}; "
                f"start_all.sh exit code {result.returncode}")

    # =========================================================================
    # 健康检查门控
    # =========================================================================

    def _health_gate(self):
        """
        执行健康检查门控。

        反复运行 health_probe.sh 脚本，直到:
        1. 脚本返回 0（健康检查通过）
        2. 超过最大重试次数（失败）

        在失败场景下，会自动回滚到上一个版本。

        Returns:
            dict: {"attempts": 通过的尝试次数, "probe": 使用的探针脚本路径}

        Raises:
            ValueError: 所有尝试都失败
        """
        probe = self._runtime_script(self.config.app_path, "health_probe.sh")
        last_message = ""

        for attempt in range(1, self.config.health_attempts + 1):
            try:
                result = subprocess.run(
                    [str(probe)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                    timeout=self.config.health_timeout_sec, check=False, text=True)

                if result.returncode == 0:
                    return {"attempts": attempt, "probe": str(probe)}

                message = clean_process_output(result.stdout)
                if not message:
                    message = f"exit code {result.returncode}"

            except subprocess.TimeoutExpired as error:
                message = clean_process_output(error.stdout)
                if not message:
                    message = f"timed out after {self.config.health_timeout_sec}s"

            last_message = f"attempt {attempt}: {message}"

            # 重试前等待
            if attempt < self.config.health_attempts:
                time.sleep(self.config.health_interval_sec)

        raise ValueError(
            f"health probe failed after {self.config.health_attempts} attempts: "
            f"{last_message}")

    # =========================================================================
    # 状态持久化
    # =========================================================================

    def _save_state(self, **changes):
        """
        保存 OTA 状态到文件。

        Args:
            **changes: 要更新的状态字段
        """
        state = load_json(self.config.ota_state_file, {})
        state.update(changes)
        state["updated_at"] = now_ms()
        atomic_write(self.config.ota_state_file, canonical_json(state) + "\n")

    def app_version(self):
        """
        获取当前应用版本。

        优先从 current 符号链接读取，否则从 state.json 读取。

        Returns:
            str: 版本号字符串
        """
        if self.current_link.is_symlink():
            try:
                return self._release_version(self.current_link.resolve(strict=True))
            except OSError:
                pass
        state = load_json(self.config.ota_state_file, {})
        return state.get("current_version", "bootstrap")

    # =========================================================================
    # 应用升级
    # =========================================================================

    def upgrade_app(self, cmd_id, artifact):
        """
        执行应用升级。

        完整流程:
        1. 下载包到 staging 目录
        2. 验证签名和完整性
        3. 提取到临时目录
        4. 验证发布包内容
        5. 停止当前应用
        6. 原子切换 current 链接到新版本
        7. 启动新版本
        8. 健康检查门控
        9. 成功则更新状态，失败则回滚

        Args:
            cmd_id: 命令ID（用于目录命名和追踪）
            artifact: 工件元数据（包含 url, sha256, size, manifest, signature）

        Returns:
            dict: {"version": 新版本号, "release": 发布目录路径}

        Raises:
            ValueError: 任何步骤失败
        """
        with self.lock:
            # =========================================================================
            # 阶段 1: 下载和验证
            # =========================================================================
            stage = self.config.ota_root / "staging" / cmd_id
            if stage.exists():
                shutil.rmtree(stage)
            stage.mkdir(parents=True)

            archive = stage / "package.tar.gz"

            try:
                # 下载
                self.progress(cmd_id, 10, "downloading")
                self._download(artifact["url"], archive, artifact.get("size"))

                # 验证签名
                self.progress(cmd_id, 25, "verifying signature")
                manifest = self._verify_manifest(artifact, archive)

                # 验证清单内容
                if manifest.get("type") != "app" or manifest.get("package_format") != "rk3568-app-v1":
                    raise ValueError("invalid application package manifest")

                version = str(manifest.get("version", ""))
                if not VERSION_RE.fullmatch(version):
                    raise ValueError("invalid application version")

                # =========================================================================
                # 阶段 2: 提取和准备
                # =========================================================================
                incoming = self.config.ota_root / "releases" / f".incoming-{cmd_id}"
                if incoming.exists():
                    shutil.rmtree(incoming)

                self.progress(cmd_id, 40, "extracting")
                self._safe_extract(archive, incoming)
                self._validate_release(incoming)
                self._write_release_manifest(incoming, manifest)

                # 重命名为正式版本目录
                release = self.config.ota_root / "releases" / f"{version}-{cmd_id[-8:]}"
                if release.exists():
                    raise ValueError("release version already exists")
                os.rename(incoming, release)

                # =========================================================================
                # 阶段 3: 切换版本
                # =========================================================================
                self.progress(cmd_id, 55, "stopping current release")
                self._stop_application()

                try:
                    # 确保发布布局正确，获取旧版本路径
                    old_release = self._ensure_release_layout()
                    self._attach_persistent_storage(release)
                except Exception:
                    # 清理失败，启动旧版本
                    self._start_application()
                    raise

                # 记录 prior_previous（用于回滚恢复）
                prior_previous = None
                if self.previous_link.is_symlink():
                    prior_previous = self.previous_link.resolve(strict=True)

                # 原子切换: current -> 新版本, previous -> 旧版本
                self._replace_link(self.previous_link, old_release)
                self._replace_link(self.current_link, release)

                # 更新状态
                self._save_state(
                    status="validating",
                    current_version=version,
                    previous_version=self._release_version(old_release),
                    current_release=str(release),
                    previous_release=str(old_release),
                    command_id=cmd_id)

                # =========================================================================
                # 阶段 4: 健康检查门控
                # =========================================================================
                try:
                    self.progress(cmd_id, 70, "starting candidate")
                    self._start_application()

                    self.progress(cmd_id, 82, "health gate")
                    self._health_gate()
                except Exception as health_error:
                    # 健康检查失败，执行回滚
                    self._stop_application()
                    self._replace_link(self.current_link, old_release)

                    # 恢复 prior_previous
                    if prior_previous:
                        self._replace_link(self.previous_link, prior_previous)
                    else:
                        self._remove_link(self.previous_link)

                    # 重新启动旧版本
                    self._start_application()
                    try:
                        self._health_gate()
                    except Exception:
                        pass

                    # 更新状态为回滚
                    self._save_state(
                        status="rolled_back",
                        current_version=self._release_version(old_release),
                        current_release=str(old_release),
                        previous_release=str(prior_previous or ""),
                        previous_version=(
                            self._release_version(prior_previous) if prior_previous else ""),
                        failed_release=str(release),
                        last_error=str(health_error),
                        command_id=cmd_id)

                    self._cleanup_releases(extra_keep=(release,))
                    raise ValueError(f"candidate failed health gate; rolled back: {health_error}")

                # =========================================================================
                # 阶段 5: 成功完成
                # =========================================================================
                self._save_state(
                    status="healthy",
                    current_version=version,
                    previous_version=self._release_version(old_release),
                    current_release=str(release),
                    previous_release=str(old_release),
                    last_error="",
                    command_id=cmd_id)

                self._cleanup_releases()
                self.progress(cmd_id, 100, "complete")

                self.audit.append("app_upgrade", True, {
                    "cmd_id": cmd_id,
                    "version": version,
                    "sha256": artifact.get("sha256"),
                    "release": str(release),
                })

                return {"version": version, "release": str(release)}

            except Exception as error:
                # 记录失败审计
                self.audit.append("app_upgrade", False, {
                    "cmd_id": cmd_id,
                    "error": str(error),
                    "sha256": artifact.get("sha256"),
                })
                raise

            finally:
                # 清理 staging 目录
                shutil.rmtree(stage, ignore_errors=True)

    # =========================================================================
    # 应用回滚
    # =========================================================================

    def rollback_app(self, cmd_id):
        """
        回滚到上一个应用版本。

        流程:
        1. 停止当前应用
        2. 切换 current -> previous, previous -> current
        3. 启动新 current
        4. 健康检查门控
        5. 失败则再次切换回来

        Args:
            cmd_id: 命令ID

        Returns:
            dict: {"current_release": 新当前版本, "previous_release": 新上一个版本}

        Raises:
            ValueError: 没有可回滚的版本，或回滚后健康检查失败
        """
        with self.lock:
            if not self.previous_link.is_symlink():
                raise ValueError("no previous application release")

            current = self.current_link.resolve(strict=True)
            previous = self.previous_link.resolve(strict=True)

            self._stop_application()

            # 切换链接
            self._replace_link(self.current_link, previous)
            self._replace_link(self.previous_link, current)

            try:
                self._start_application()
                self._health_gate()
            except Exception as error:
                # 回滚后健康检查失败，恢复原状
                self._stop_application()
                self._replace_link(self.current_link, current)
                self._replace_link(self.previous_link, previous)
                self._start_application()
                raise ValueError(f"manual rollback target failed health gate: {error}")

            # 更新状态
            self._save_state(
                status="healthy",
                current_version=self._release_version(previous),
                previous_version=self._release_version(current),
                current_release=str(previous),
                previous_release=str(current),
                last_error="",
                command_id=cmd_id)

            self._cleanup_releases()

            self.audit.append("app_rollback", True, {
                "cmd_id": cmd_id,
                "from": str(current),
                "to": str(previous),
            })

            return {"current_release": str(previous), "previous_release": str(current)}

    # =========================================================================
    # 配置和模型回滚辅助
    # =========================================================================

    def _restart_with_rollback(self, target, backup):
        """
        重启应用并在失败时回滚文件。

        流程:
        1. 停止应用
        2. 启动应用
        3. 健康检查门控
        4. 失败则恢复文件并重新启动

        Args:
            target: 被修改的文件路径
            backup: 备份文件路径

        Raises:
            ValueError: 健康检查失败
        """
        self._stop_application()
        try:
            self._start_application()
            self._health_gate()
        except Exception as error:
            self._stop_application()
            # 恢复备份
            os.replace(backup, target)
            self._start_application()
            try:
                self._health_gate()
            except Exception:
                pass
            raise ValueError(f"health gate failed; content restored: {error}")

    # =========================================================================
    # 配置更新
    # =========================================================================

    def update_config(self, cmd_id, payload):
        """
        更新应用配置文件。

        验证:
        - 内容大小限制（最大 2MB）
        - SHA256 校验
        - INI 语法正确
        - 包含必需的节
        - device_id 匹配

        Args:
            cmd_id: 命令ID
            payload: {"content": "...", "sha256": "..."}

        Returns:
            dict: {"sha256": 配置哈希, "backup": 备份路径}
        """
        content = payload.get("content")

        # 验证内容
        if not isinstance(content, str) or len(content.encode("utf-8")) > 2 * 1024 * 1024:
            raise ValueError("invalid configuration content")

        # 验证 SHA256
        expected = str(payload.get("sha256") or hashlib.sha256(content.encode("utf-8")).hexdigest())
        if hashlib.sha256(content.encode("utf-8")).hexdigest() != expected:
            raise ValueError("configuration SHA256 mismatch")

        # 验证 INI 语法
        parser = configparser.ConfigParser(
            interpolation=None, inline_comment_prefixes=("#", ";"))
        try:
            parser.read_string(content)
        except configparser.Error as error:
            raise ValueError(f"configuration syntax invalid: {error}") from error

        # 验证必需的节
        required_sections = {"device", "models", "video_source_imx415", "mosaic_stream"}
        if not required_sections.issubset(set(parser.sections())):
            raise ValueError("configuration is missing required six-stream sections")

        # 验证 device_id
        if parser.get("device", "device_id", fallback="") != self.config.device_id:
            raise ValueError("configuration device_id mismatch")

        # 执行更新
        target = self.config.app_path / "config" / "sensors.ini"
        backup_dir = self.config.ota_root / "backups" / "config"
        backup_dir.mkdir(parents=True, exist_ok=True)
        backup = backup_dir / f"sensors-{int(time.time())}-{cmd_id}.ini"
        shutil.copy2(target, backup)
        atomic_write(target, content, mode=0o644)

        try:
            self._restart_with_rollback(target, backup)
        except Exception:
            raise

        self.audit.append("config_update", True, {
            "cmd_id": cmd_id,
            "sha256": expected,
            "backup": str(backup),
        })
        return {"sha256": expected, "backup": str(backup)}

    # =========================================================================
    # 模型更新
    # =========================================================================

    def update_model(self, cmd_id, payload):
        """
        更新 AI 模型文件。

        支持的模型类型: coco, ppe, fire

        Args:
            cmd_id: 命令ID
            payload: {"model_type": "...", "artifact": {...}}

        Returns:
            dict: {"model_type": 模型类型, "sha256": 模型哈希}
        """
        model_type = str(payload.get("model_type", ""))
        if model_type not in MODEL_FILES:
            raise ValueError("invalid model_type")

        # 目前禁用热更新，需要 RKNN 上下文切换验证
        if payload.get("apply_mode", "restart") != "restart":
            raise ValueError("model hot_swap is disabled until RKNN context handoff is verified")

        artifact = payload.get("artifact") or payload
        stage_dir = self.config.ota_root / "staging" / cmd_id
        stage_dir.mkdir(parents=True, exist_ok=False)
        downloaded = stage_dir / MODEL_FILES[model_type]

        try:
            # 下载并验证
            self._download(artifact["url"], downloaded, artifact.get("size"))
            manifest = self._verify_manifest(artifact, downloaded)

            if manifest.get("type") != "model":
                raise ValueError("invalid model package type")

            # 验证是 RKNN 文件
            if downloaded.read_bytes()[:4] != b"RKNN":
                raise ValueError("model package is not an RKNN file")

            # 备份并替换
            target = self.config.app_path / "model" / MODEL_FILES[model_type]
            backup_dir = self.config.ota_root / "backups" / "model" / model_type
            backup_dir.mkdir(parents=True, exist_ok=True)
            backup = backup_dir / f"{int(time.time())}-{target.name}"
            shutil.copy2(target, backup)
            os.chmod(downloaded, 0o644)
            os.replace(downloaded, target)

            self._restart_with_rollback(target, backup)

            self.audit.append("model_update", True, {
                "cmd_id": cmd_id,
                "model_type": model_type,
                "sha256": artifact.get("sha256"),
                "backup": str(backup),
            })
            return {"model_type": model_type, "sha256": artifact.get("sha256")}
        finally:
            shutil.rmtree(stage_dir, ignore_errors=True)

    # =========================================================================
    # 文件回滚（通用）
    # =========================================================================

    def _rollback_file(self, cmd_id, category, target, subtype=""):
        """
        回滚文件到最新备份版本。

        Args:
            cmd_id: 命令ID
            category: 类别（config, model, label）
            target: 目标文件路径
            subtype: 子类型（用于模型和标签的子目录）

        Returns:
            dict: {"target": 目标路径, "restored_from": 恢复来源路径}
        """
        backup_dir = self.config.ota_root / "backups" / category
        if subtype:
            backup_dir /= subtype

        # 查找最新的备份
        candidates = sorted(
            (path for path in backup_dir.glob("*") if path.is_file()),
            key=lambda path: path.stat().st_mtime,
            reverse=True)
        if not candidates:
            raise ValueError(f"no {category} backup is available")

        selected = candidates[0]

        # 备份当前版本（以防万一需要恢复）
        current_backup = backup_dir / f"rollback-source-{int(time.time())}-{target.name}"
        shutil.copy2(target, current_backup)

        # 替换为选定的备份
        replacement = target.with_name(target.name + f".rollback-{os.getpid()}")
        shutil.copy2(selected, replacement)
        os.replace(replacement, target)

        try:
            self._stop_application()
            self._start_application()
            self._health_gate()
        except Exception as error:
            self._stop_application()
            # 恢复原始版本
            shutil.copy2(current_backup, replacement)
            os.replace(replacement, target)
            self._start_application()
            try:
                self._health_gate()
            except Exception:
                pass
            raise ValueError(f"rollback target failed health gate; original restored: {error}")

        self.audit.append(f"{category}_rollback", True, {
            "cmd_id": cmd_id,
            "target": str(target),
            "restored_from": str(selected),
        })
        return {"target": str(target), "restored_from": str(selected)}

    def rollback_config(self, cmd_id):
        """
        回滚配置文件。

        Args:
            cmd_id: 命令ID

        Returns:
            dict: 回滚结果
        """
        target = self.config.app_path / "config" / "sensors.ini"
        return self._rollback_file(cmd_id, "config", target)

    def rollback_model(self, cmd_id, payload):
        """
        回滚模型文件。

        Args:
            cmd_id: 命令ID
            payload: {"model_type": 模型类型}

        Returns:
            dict: 回滚结果
        """
        model_type = str(payload.get("model_type", ""))
        if model_type not in MODEL_FILES:
            raise ValueError("invalid model_type")
        target = self.config.app_path / "model" / MODEL_FILES[model_type]
        return self._rollback_file(cmd_id, "model", target, model_type)

    # =========================================================================
    # 模型信息查询
    # =========================================================================

    def model_info(self):
        """
        获取所有模型的详细信息。

        Returns:
            list: 模型信息列表，每个元素包含:
                - model_type: 模型类型
                - filename: 文件名
                - size: 文件大小（字节）
                - sha256: 文件哈希
        """
        result = []
        for model_type, filename in MODEL_FILES.items():
            path = self.config.app_path / "model" / filename
            if path.is_file():
                result.append({
                    "model_type": model_type,
                    "filename": filename,
                    "size": path.stat().st_size,
                    "sha256": sha256_file(path),
                })
        return result

    # =========================================================================
    # 标签更新
    # =========================================================================

    def update_labels(self, cmd_id, payload):
        """
        更新模型标签文件。

        标签文件是纯文本文件，每行一个类别名称。

        支持两种输入格式:
        - labels_text: 原始文本内容
        - labels: 对象数组 [{"name": "..."}, ...]

        Args:
            cmd_id: 命令ID
            payload: {"model_type": 类型, "labels_text"?: 文本, "labels"?: 数组}

        Returns:
            dict: {"model_type": 类型, "requires_restart": 是否需要重启}
        """
        model_type = str(payload.get("model_type", ""))
        if model_type not in LABEL_FILES:
            raise ValueError("invalid model_type")

        text = payload.get("labels_text", "")

        # 从数组格式转换
        if not text and isinstance(payload.get("labels"), list):
            labels = payload["labels"]
            names = []
            for item in labels:
                if not isinstance(item, dict) or not str(item.get("name", "")).strip():
                    raise ValueError("invalid label entry")
                names.append(str(item["name"]).strip())
            text = "\n".join(names) + "\n"

        # 验证内容
        if not isinstance(text, str) or not text.strip() or len(text.encode("utf-8")) > 1024 * 1024:
            raise ValueError("invalid labels content")

        # 备份并写入
        target = self.config.app_path / "model" / LABEL_FILES[model_type]
        backup_dir = self.config.ota_root / "backups" / "label" / model_type
        backup_dir.mkdir(parents=True, exist_ok=True)
        backup = backup_dir / f"{int(time.time())}-{target.name}"
        shutil.copy2(target, backup)
        atomic_write(target, text, mode=0o644)

        self.audit.append("label_update", True, {
            "cmd_id": cmd_id,
            "model_type": model_type,
            "sha256": hashlib.sha256(text.encode("utf-8")).hexdigest(),
            "backup": str(backup),
        })
        return {"model_type": model_type, "requires_restart": False}


# =============================================================================
# Edge Agent 主类
# =============================================================================

class EdgeAgent:
    """
    Edge Agent 主控制器。

    负责:
    - MQTT 命令接收和处理
    - 遥测数据发布
    - 状态管理
    - 命令路由

    生命周期:
    1. 初始化组件（审计、验证器、传输、OTA 安装器）
    2. 启动遥测线程
    3. 进入命令处理循环
    4. 优雅关闭

    命令处理流程:
    1. 接收 MQTT 消息
    2. 解析 JSON
    3. 验证命令签名（CommandVerifier）
    4. 执行命令（_run_command）
    5. 发送响应（send_response）
    """

    def __init__(self, config):
        """
        初始化 Edge Agent。

        Args:
            config: AgentConfig 实例
        """
        self.config = config
        self.audit = AuditLog(config.audit_file)           # 审计日志
        self.verifier = CommandVerifier(config)            # 命令验证器
        self.transport = MqttTransport(config)             # MQTT 传输层
        self.stop_event = threading.Event()                # 停止事件
        self.started_at = now_ms()                         # 启动时间

        # 创建 OTA 安装器，绑定进度回调
        self.ota = OTAInstaller(config, self.audit, self.send_progress)

        # 遥测线程
        self.telemetry_thread = None

    # =========================================================================
    # MQTT 发布方法
    # =========================================================================

    def publish(self, suffix, payload, retain=False, qos=None):
        """
        发布 MQTT 消息到指定主题。

        主题格式: devices/{device_id}/{suffix}

        Args:
            suffix: 主题后缀
            payload: 消息载荷
            retain: 是否保留
            qos: 服务质量

        Returns:
            bool: 发布是否成功
        """
        return self.transport.publish(
            f"devices/{self.config.device_id}/{suffix}", payload, retain=retain, qos=qos)

    def send_progress(self, cmd_id, percent, status):
        """
        发送 OTA 进度更新。

        Args:
            cmd_id: 命令ID
            percent: 进度百分比 (0-100)
            status: 状态描述
        """
        self.publish(f"ota/progress/{cmd_id}", {
            "cmd_id": cmd_id,
            "type": "progress",
            "percent": int(percent),
            "status": status,
            "timestamp": now_ms(),
        })

    def send_response(self, cmd_id, success, message, result=None, error_code=""):
        """
        发送命令响应。

        同时发布到 command/response 和 ota/result/{cmd_id} 两个主题。

        Args:
            cmd_id: 命令ID
            success: 是否成功
            message: 响应消息
            result: 结果数据
            error_code: 错误代码
        """
        payload = {
            "cmd_id": cmd_id,
            "success": bool(success),
            "message": message,
            "result": result or {},
            "error_code": error_code,
            "timestamp": now_ms(),
        }
        self.publish("command/response", payload)
        self.publish(f"ota/result/{cmd_id}", payload)

    # =========================================================================
    # 指标和状态
    # =========================================================================

    def metrics(self):
        """
        收集设备指标数据。

        合并主应用生成的指标和 Edge Agent 自身的指标。

        Returns:
            dict: 指标数据
        """
        # 加载主应用的指标
        metrics = load_json(self.config.metrics_path, {})
        if not isinstance(metrics, dict):
            metrics = {}

        # 添加 Edge Agent 特定指标
        metrics.update({
            "device_id": self.config.device_id,
            "site_id": self.config.site_id,
            "app_version": self.ota.app_version(),
            "edge_agent_version": VERSION,
            "remote_agent": True,
            "source": "edge_agent",
            "reported_at_ms": now_ms(),
            # NPU 负载（从调试接口读取）
            "npu_load_percent": read_percent([
                "/sys/kernel/debug/rknpu/load", "/proc/rknpu/load"]),
            # RGA 负载
            "rga_load_percent": read_percent([
                "/sys/kernel/debug/rkrga/load"]),
        })

        # 添加温度数据
        metrics.update(read_thermal_temperatures())
        return metrics

    def status(self):
        """
        获取设备状态。

        Returns:
            dict: 完整状态信息
        """
        metrics = self.metrics()
        ota_state = load_json(self.config.ota_state_file, {})

        return {
            "device_id": self.config.device_id,
            "site_id": self.config.site_id,
            "online": True,
            "status": "online",
            "app_version": metrics.get("app_version"),
            "edge_agent_version": VERSION,
            "health_level": metrics.get("health_level", "unknown"),
            "health_message": metrics.get("health_message", "metrics unavailable"),
            "uptime_ms": now_ms() - self.started_at,
            "remote_agent": True,
            "source": "edge_agent",
            "ota": {
                "status": ota_state.get("status", "bootstrap"),
                "current_version": ota_state.get("current_version", self.ota.app_version()),
                "current_release": ota_state.get("current_release", ""),
                "previous_release": ota_state.get("previous_release", ""),
                "last_error": ota_state.get("last_error", ""),
            },
            "timestamp": now_ms(),
        }

    # =========================================================================
    # 遥测循环
    # =========================================================================

    def telemetry_loop(self):
        """
        遥测数据发布循环。

        定期发布:
        - 遥测数据（高频，默认 2 秒）
        - 状态数据（低频，默认 15 秒）

        使用 time.monotonic() 保证间隔不受系统时间影响。
        """
        next_status = 0.0
        while not self.stop_event.is_set():
            current = time.monotonic()

            # 发布遥测数据（QoS 0，不阻塞）
            self.publish("telemetry", self.metrics(), qos=0)

            # 定期发布状态（保留消息）
            if current >= next_status:
                self.publish("status", self.status(), retain=True)
                next_status = current + self.config.status_interval

            # 等待下一个周期
            self.stop_event.wait(self.config.telemetry_interval)

    # =========================================================================
    # 命令处理
    # =========================================================================

    def _require_reason(self, command):
        """
        检查高风险命令是否提供了有效的理由。

        Args:
            command: 命令对象

        Raises:
            ValueError: 高风险命令但理由不足
        """
        if command.get("cmd_type") not in HIGH_RISK_COMMANDS:
            return

        reason = str((command.get("payload") or {}).get("reason", "")).strip()
        if len(reason) < 8:
            raise ValueError("high-risk command requires a reason with at least 8 chars")

    def _run_command(self, command):
        """
        执行命令并返回结果。

        命令路由表，支持的命令类型:
        - 查询类: get_status, get_device_info, app_get_version, app_check_update
        - 应用: app_upgrade, app_rollback
        - 配置: config_validate, config_get, config_update, config_rollback
        - 模型: model_update, model_rollback, model_get_info
        - 标签: label_update
        - 服务: restart_service
        - 诊断: collect_diagnostics
        - 系统: reboot_device

        Args:
            command: 验证后的命令对象

        Returns:
            命令执行结果

        Raises:
            ValueError: 不支持的命令
        """
        cmd_type = command["cmd_type"]
        cmd_id = command["cmd_id"]
        payload = command.get("payload") or {}

        # 高风险命令理由检查
        self._require_reason(command)

        # =========================================================================
        # 查询类命令
        # =========================================================================
        if cmd_type == "get_status":
            return self.status()

        if cmd_type == "get_device_info":
            return {
                "device_id": self.config.device_id,
                "site_id": self.config.site_id,
                "platform": "rk3568-aarch64",
                "edge_agent_version": VERSION,
                "app_version": self.ota.app_version(),
            }

        if cmd_type in {"app_get_version", "app_check_update"}:
            return load_json(self.config.ota_state_file, {
                "current_version": self.ota.app_version(),
                "status": "bootstrap"
            })

        # =========================================================================
        # 应用升级/回滚
        # =========================================================================
        if cmd_type == "app_upgrade":
            return self.ota.upgrade_app(cmd_id, payload.get("artifact") or payload)

        if cmd_type == "app_rollback":
            return self.ota.rollback_app(cmd_id)

        # =========================================================================
        # 配置管理
        # =========================================================================
        if cmd_type == "config_validate":
            parser = configparser.ConfigParser(
                interpolation=None, inline_comment_prefixes=("#", ";"))
            parser.read_string(str(payload.get("content", "")))
            return {"valid": True, "sections": parser.sections()}

        if cmd_type == "config_get":
            target = self.config.app_path / "config" / "sensors.ini"
            return {"sha256": sha256_file(target), "size": target.stat().st_size}

        if cmd_type == "config_update":
            return self.ota.update_config(cmd_id, payload)

        if cmd_type == "config_rollback":
            return self.ota.rollback_config(cmd_id)

        # =========================================================================
        # 模型管理
        # =========================================================================
        if cmd_type == "model_update":
            return self.ota.update_model(cmd_id, payload)

        if cmd_type == "model_rollback":
            return self.ota.rollback_model(cmd_id, payload)

        if cmd_type == "model_get_info":
            return {"models": self.ota.model_info()}

        # =========================================================================
        # 标签管理
        # =========================================================================
        if cmd_type == "label_update":
            return self.ota.update_labels(cmd_id, payload)

        # =========================================================================
        # 服务控制
        # =========================================================================
        if cmd_type == "restart_service":
            self.ota._stop_application()
            self.ota._start_application()
            health = self.ota._health_gate()
            return {
                "service": self.config.service_name,
                "status": "healthy",
                "health_attempts": health["attempts"],
            }

        # =========================================================================
        # 诊断
        # =========================================================================
        if cmd_type == "collect_diagnostics":
            return self.collect_diagnostics(cmd_id)

        # =========================================================================
        # 系统控制
        # =========================================================================
        if cmd_type == "reboot_device":
            self.audit.append("reboot_device", True, {"cmd_id": cmd_id})
            subprocess.Popen(["systemctl", "reboot"])
            return {"status": "rebooting"}

        raise ValueError(f"unsupported command: {cmd_type}")

    # =========================================================================
    # 诊断收集
    # =========================================================================

    def collect_diagnostics(self, cmd_id):
        """
        收集设备诊断信息并打包。

        收集内容:
        - metrics.json: 当前指标
        - ota-state.json: OTA 状态
        - service.log: 最近 500 行 systemd 日志

        Args:
            cmd_id: 命令ID

        Returns:
            dict: {"path": 诊断包路径, "size": 大小, "sha256": 哈希}
        """
        output_dir = self.config.ota_root / "diagnostics"
        output_dir.mkdir(parents=True, exist_ok=True)
        destination = output_dir / f"diagnostics-{self.config.device_id}-{cmd_id}.tar.gz"

        with tempfile.TemporaryDirectory(prefix="rk3568-diagnostics-") as temp:
            root = Path(temp)

            # 复制指标文件
            shutil.copy2(self.config.metrics_path, root / "metrics.json")

            # 保存 OTA 状态
            state = load_json(self.config.ota_state_file, {})
            atomic_write(root / "ota-state.json", canonical_json(state) + "\n", 0o644)

            # 收集日志
            subprocess.run(
                ["journalctl", "-u", self.config.service_name, "-n", "500",
                 "--no-pager", "--output=short-iso", "--output-file", str(root / "service.log")],
                timeout=30, check=False)

            # 创建 tar.gz 归档
            with tarfile.open(destination, "w:gz") as archive:
                for path in root.iterdir():
                    archive.add(path, arcname=path.name, recursive=False)

        self.audit.append("collect_diagnostics", True, {
            "cmd_id": cmd_id,
            "path": str(destination),
            "sha256": sha256_file(destination),
        })

        return {
            "path": str(destination),
            "size": destination.stat().st_size,
            "sha256": sha256_file(destination)
        }

    # =========================================================================
    # 消息处理
    # =========================================================================

    def handle_payload(self, payload):
        """
        处理接收到的 MQTT 消息载荷。

        流程:
        1. 解析 JSON
        2. 验证命令
        3. 执行命令
        4. 发送响应

        Args:
            payload: JSON 字符串消息载荷
        """
        cmd_id = "unknown"
        try:
            raw = json.loads(payload)
            cmd_id = str(raw.get("cmd_id", "unknown")) if isinstance(raw, dict) else "unknown"

            # 验证命令
            command = self.verifier.verify_and_record(raw)

            # 记录命令接受
            self.audit.append("command_accepted", True, {
                "cmd_id": cmd_id,
                "cmd_type": command.get("cmd_type"),
                "actor": command.get("actor", ""),
            })

            # 执行命令
            result = self._run_command(command)
            self.send_response(cmd_id, True, "command completed", result)

        except Exception as error:
            # 记录失败
            self.audit.append("command_rejected_or_failed", False, {
                "cmd_id": cmd_id,
                "error": str(error),
            })
            self.send_response(cmd_id, False, str(error), error_code="COMMAND_FAILED")

    # =========================================================================
    # 主循环
    # =========================================================================

    def run(self):
        """
        启动 Edge Agent 主循环。

        初始化:
        1. 检查远程功能是否启用
        2. 启动遥测线程
        3. 记录启动审计

        循环:
        1. 从 MQTT 接收消息
        2. 处理消息
        3. 直到收到停止信号

        Raises:
            ValueError: 远程功能未启用
        """
        if not self.config.enable:
            raise ValueError("[remote] enable is false")

        # 启动遥测线程
        self.telemetry_thread = threading.Thread(
            target=self.telemetry_loop, name="edge-telemetry", daemon=True)
        self.telemetry_thread.start()

        self.audit.append("agent_started", True, {"version": VERSION})

        # 消息处理循环
        for payload in self.transport.messages():
            if self.stop_event.is_set():
                break
            self.handle_payload(payload)

    def stop(self):
        """
        优雅停止 Edge Agent。

        流程:
        1. 设置停止事件
        2. 关闭传输层
        3. 等待遥测线程结束
        4. 发布离线状态
        5. 记录停止审计
        """
        self.stop_event.set()
        self.transport.close()

        if self.telemetry_thread:
            self.telemetry_thread.join(timeout=5)

        try:
            self.publish("status", {
                "device_id": self.config.device_id,
                "online": False,
                "status": "offline",
                "remote_agent": True,
                "source": "edge_agent",
                "timestamp": now_ms(),
            }, retain=True)
        except Exception:
            pass

        self.audit.append("agent_stopped", True, {"version": VERSION})


# =============================================================================
# 主程序入口
# =============================================================================

def parse_args(argv=None):
    """
    解析命令行参数。

    支持的参数:
    --config: 配置文件路径（默认从环境变量 RK3568_EDGE_CONFIG 读取）
    --check-config: 仅验证配置文件，不启动 Agent

    Args:
        argv: 参数列表（用于测试）

    Returns:
        argparse.Namespace: 解析后的参数
    """
    parser = argparse.ArgumentParser(description="RK3568 independent remote operations agent")
    parser.add_argument(
        "--config", default=os.getenv(
            "RK3568_EDGE_CONFIG", "/userdata/rk3568_inspection_terminal/config/sensors.ini"))
    parser.add_argument("--check-config", action="store_true")
    return parser.parse_args(argv)


def main(argv=None):
    """
    Edge Agent 主入口函数。

    流程:
    1. 解析命令行参数
    2. 加载并验证配置
    3. 创建 EdgeAgent 实例
    4. 注册信号处理器（SIGTERM, SIGINT）
    5. 运行主循环
    6. 返回退出码

    Args:
        argv: 参数列表（用于测试）

    Returns:
        int: 退出码（0 成功，1 失败）
    """
    args = parse_args(argv)
    try:
        config = AgentConfig(args.config)

        # 仅检查配置模式
        if args.check_config:
            print(f"configuration valid for {config.device_id}")
            return 0

        # 创建 Agent 实例
        agent = EdgeAgent(config)

        # 注册信号处理器
        for signum in (signal.SIGTERM, signal.SIGINT):
            signal.signal(signum, lambda _signum, _frame: agent.stop())

        # 运行主循环
        agent.run()
        return 0

    except Exception as error:
        print(f"rk3568-edge-agent: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
