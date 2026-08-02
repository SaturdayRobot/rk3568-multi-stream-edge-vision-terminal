#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""MQTT identity, TLS and ACL helpers for RK3568 remote operations."""

import hashlib
import ipaddress
import os
import re
from pathlib import Path


DEVICE_ID_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")
USERNAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")
TOPIC_PREFIX_RE = re.compile(
    r"^[A-Za-z0-9._-]+(?:/[A-Za-z0-9._-]+){0,4}$"
)


class MqttSecurityError(ValueError):
    pass


def validate_device_id(device_id: str) -> str:
    if not isinstance(device_id, str) or not DEVICE_ID_RE.match(device_id):
        raise MqttSecurityError(
            "device_id must be 1-64 chars and contain only letters, digits, dot, dash or underscore"
        )
    if ".." in device_id:
        raise MqttSecurityError("device_id must not contain '..'")
    return device_id


def validate_username(username: str) -> str:
    if not isinstance(username, str) or not USERNAME_RE.match(username):
        raise MqttSecurityError(
            "username must be 1-64 chars and contain only letters, digits, dot, dash or underscore"
        )
    if ".." in username:
        raise MqttSecurityError("username must not contain '..'")
    return username


def validate_topic_prefix(topic_prefix: str) -> str:
    if not isinstance(topic_prefix, str) or not TOPIC_PREFIX_RE.match(topic_prefix):
        raise MqttSecurityError("topic prefix contains invalid characters")
    if any(ch in topic_prefix for ch in "+#"):
        raise MqttSecurityError("topic prefix must not contain MQTT wildcards")
    if ".." in topic_prefix:
        raise MqttSecurityError("topic prefix must not contain '..'")
    return topic_prefix.strip("/")


def sha256_file(path: str) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def render_acl(topic_prefix: str = "devices", cloud_username: str = "cloud_controller") -> str:
    prefix = validate_topic_prefix(topic_prefix)
    cloud_user = validate_username(cloud_username)
    lines = [
        "# RK3568 production MQTT ACL",
        "# Device MQTT username must be exactly the device_id.",
        "",
        f"user {cloud_user}",
        f"topic write {prefix}/+/command",
        f"topic write {prefix}/+/config",
        f"topic read {prefix}/+/status",
        f"topic read {prefix}/+/telemetry",
        f"topic read {prefix}/+/events",
        f"topic read {prefix}/+/command/response",
        f"topic read {prefix}/+/ota/progress/+",
        f"topic read {prefix}/+/ota/result/+",
        "",
        "pattern read {prefix}/%u/command".format(prefix=prefix),
        "pattern read {prefix}/%u/config".format(prefix=prefix),
        "pattern write {prefix}/%u/status".format(prefix=prefix),
        "pattern write {prefix}/%u/telemetry".format(prefix=prefix),
        "pattern write {prefix}/%u/events".format(prefix=prefix),
        "pattern write {prefix}/%u/command/response".format(prefix=prefix),
        "pattern write {prefix}/%u/ota/progress/+".format(prefix=prefix),
        "pattern write {prefix}/%u/ota/result/+".format(prefix=prefix),
        "",
    ]
    return "\n".join(lines)


def render_mosquitto_config(
    *,
    bind_address: str = "0.0.0.0",
    port: int = 8883,
    cafile: str = "/etc/mosquitto/rk3568/ca.crt",
    certfile: str = "/etc/mosquitto/rk3568/server.crt",
    keyfile: str = "/etc/mosquitto/rk3568/server.key",
    password_file: str = "/etc/mosquitto/rk3568/passwd",
    acl_file: str = "/etc/mosquitto/rk3568/acl",
    persistence_location: str = "/var/lib/mosquitto/rk3568/",
) -> str:
    if int(port) <= 0 or int(port) > 65535:
        raise MqttSecurityError("port must be between 1 and 65535")
    if not bind_address:
        raise MqttSecurityError("bind_address is required")

    lines = [
        "# RK3568 production MQTT broker profile",
        "# Generated template: TLS listener only, no anonymous access.",
        "",
        "per_listener_settings true",
        f"listener {int(port)} {bind_address}",
        "protocol mqtt",
        "allow_anonymous false",
        f"password_file {password_file}",
        f"acl_file {acl_file}",
        "",
        f"cafile {cafile}",
        f"certfile {certfile}",
        f"keyfile {keyfile}",
        "tls_version tlsv1.2",
        "require_certificate false",
        "use_identity_as_username false",
        "",
        "persistence true",
        f"persistence_location {persistence_location}",
        "autosave_interval 300",
        "",
        "max_keepalive 60",
        "message_size_limit 1048576",
        "max_inflight_messages 20",
        "max_queued_messages 1000",
        "connection_messages false",
        "log_timestamp true",
        "log_type error",
        "log_type warning",
        "log_type notice",
        "",
    ]
    return "\n".join(lines)


def render_device_sensors_fragment(
    *,
    device_id: str,
    broker_host: str,
    password: str,
    port: int = 8883,
    topic_prefix: str = "devices",
    ca_file: str = "/etc/rk3568/remote/ca.crt",
    command_signing_key_file: str = "/etc/rk3568/remote/command_signing.key",
    replay_state_file: str = "/userdata/rk3568_edge_agent/state/replay.json",
    password_file: str = "/userdata/rk3568_edge_agent/credentials/mqtt_password",
    ota_public_key_file: str = "/userdata/rk3568_edge_agent/credentials/ota_signing_public.pem",
) -> str:
    device_id = validate_device_id(device_id)
    prefix = validate_topic_prefix(topic_prefix)
    if int(port) <= 0 or int(port) > 65535:
        raise MqttSecurityError("port must be between 1 and 65535")
    if not broker_host:
        raise MqttSecurityError("broker_host is required")
    if not password:
        raise MqttSecurityError("password is required")

    return "\n".join([
        "[remote]",
        "enable = true",
        "security_mode = production",
        f"host = {broker_host}",
        f"port = {int(port)}",
        "qos = 1",
        "keepalive = 30",
        f"username = {device_id}",
        f"password_file = {password_file}",
        "tls_enable = true",
        f"ca_file = {ca_file}",
        "cert_file =",
        "key_file =",
        "tls_insecure = false",
        "allow_anonymous = false",
        "telemetry_interval_sec = 2",
        "status_interval_sec = 15",
        "metrics_path = /tmp/rk3568_app_metrics.json",
        "",
        "[remote_security]",
        f"command_signing_key_file = {command_signing_key_file}",
        f"replay_state_file = {replay_state_file}",
        "allowed_clock_skew_ms = 300000",
        "max_replay_records = 4096",
        "",
        "[ota]",
        "root = /userdata/rk3568_ota",
        "app_path = /userdata/rk3568_inspection_terminal",
        f"package_public_key = {ota_public_key_file}",
        "allow_http = false",
        f"trusted_download_hosts = {broker_host}",
        "max_package_bytes = 734003200",
        "max_unpacked_bytes = 2147483648",
        "max_unpack_files = 20000",
        "health_attempts = 3",
        "health_interval_sec = 5",
        "health_timeout_sec = 90",
        "max_retained_releases = 4",
        "service_name = rk_video_ai.service",
        "persistent_directories = data",
        "",
        "[device]",
        f"device_id = {device_id}",
        "",
    ])


def host_san_entries(hostname: str):
    if not hostname:
        return ["DNS:localhost"]
    entries = []
    try:
        ipaddress.ip_address(hostname)
        entries.append(f"IP:{hostname}")
    except ValueError:
        entries.append(f"DNS:{hostname}")
    if hostname not in {"localhost", "127.0.0.1", "::1"}:
        entries.append("DNS:localhost")
        entries.append("IP:127.0.0.1")
    return entries


def atomic_write_text(path: Path, content: str, mode: int = 0o644):
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    with tmp.open("w", encoding="utf-8") as f:
        f.write(content)
    os.chmod(tmp, mode)
    os.replace(tmp, path)


def atomic_write_json(path: Path, content: str, mode: int = 0o600):
    atomic_write_text(path, content, mode)
