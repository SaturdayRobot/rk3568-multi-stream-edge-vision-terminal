#!/usr/bin/env python3
"""Independent RK3568 remote operations and health-gated OTA agent.

The deployed agent intentionally lives outside the video application runtime
tree so it can restore the previous release after a failed application switch.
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


VERSION = "1.0.0"
DEVICE_ID_RE = re.compile(r"^[A-Za-z0-9._-]{1,80}$")
VERSION_RE = re.compile(r"^[A-Za-z0-9._-]{1,80}$")
SERVICE_RE = re.compile(r"^[A-Za-z0-9_.@-]{1,100}\.service$")
APP_PROCESS_NAME = "rk3568_inspection_terminal"
HIGH_RISK_COMMANDS = {
    "app_upgrade", "app_rollback", "config_update", "config_rollback",
    "model_update", "model_rollback", "label_update", "restart_service",
    "reboot_device",
}
MODEL_FILES = {
    "coco": "yolov8n_coco_int8.rknn",
    "ppe": "yolov8n_sh17_ppe_int8.rknn",
    "fire": "yolov8n_fire_smoke_int8.rknn",
}
LABEL_FILES = {
    "coco": "labels/coco_trimmed.txt",
    "ppe": "labels/sh17_ppe_trimmed.txt",
    "fire": "labels/fire_smoke_labels.txt",
}


def canonical_json(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=False)


def now_ms():
    return int(time.time() * 1000)


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def atomic_write(path, content, mode=0o600):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temp = path.with_name(path.name + f".tmp-{os.getpid()}")
    flags = os.O_WRONLY | os.O_CREAT | os.O_TRUNC
    fd = os.open(str(temp), flags, mode)
    try:
        payload = content.encode("utf-8") if isinstance(content, str) else content
        with os.fdopen(fd, "wb", closefd=False) as output:
            output.write(payload)
            output.flush()
            os.fsync(output.fileno())
    finally:
        os.close(fd)
    os.chmod(temp, mode)
    os.replace(temp, path)
    try:
        directory_fd = os.open(str(path.parent), os.O_DIRECTORY)
        try:
            os.fsync(directory_fd)
        finally:
            os.close(directory_fd)
    except OSError:
        pass


def load_json(path, fallback):
    try:
        with open(path, "r", encoding="utf-8") as source:
            return json.load(source)
    except (OSError, ValueError, TypeError):
        return fallback


def clean_process_output(output):
    if isinstance(output, bytes):
        output = output.decode("utf-8", errors="replace")
    return str(output or "")[-2000:].replace("\x00", "").strip()


def read_percent(paths):
    for path in paths:
        try:
            text = Path(path).read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        values = [float(value) for value in re.findall(r"(-?\d+(?:\.\d+)?)\s*%", text)]
        if values:
            return max(0.0, min(100.0, max(values)))
        match = re.search(r"(-?\d+(?:\.\d+)?)", text)
        if match:
            return max(0.0, min(100.0, float(match.group(1))))
    return 0.0


def read_thermal_temperatures():
    temperatures = {}
    thermal_root = Path("/sys/class/thermal")
    for zone in thermal_root.glob("thermal_zone*"):
        try:
            zone_type = (zone / "type").read_text(encoding="utf-8").strip().lower()
            raw = float((zone / "temp").read_text(encoding="utf-8").strip()) / 1000.0
        except (OSError, ValueError):
            continue
        for name in ("soc", "cpu", "gpu", "npu"):
            if name in zone_type:
                temperatures[f"{name}_temperature_c"] = raw
    return temperatures


class AgentConfig:
    def __init__(self, config_path):
        parser = configparser.ConfigParser(
            interpolation=None, inline_comment_prefixes=("#", ";"))
        if not parser.read(config_path, encoding="utf-8"):
            raise ValueError(f"cannot read config: {config_path}")

        self.config_path = str(Path(config_path).resolve())
        self.device_id = parser.get("device", "device_id", fallback="").strip()
        self.site_id = parser.get("device", "site_id", fallback="unknown").strip()
        if not DEVICE_ID_RE.fullmatch(self.device_id):
            raise ValueError("invalid [device] device_id")

        section = "remote"
        self.enable = parser.getboolean(section, "enable", fallback=False)
        self.host = parser.get(section, "host", fallback="127.0.0.1").strip()
        self.port = parser.getint(section, "port", fallback=1883)
        self.qos = max(0, min(parser.getint(section, "qos", fallback=1), 2))
        self.keepalive = max(10, parser.getint(section, "keepalive", fallback=30))
        self.username = parser.get(section, "username", fallback="").strip()
        self.password_file = parser.get(section, "password_file", fallback="").strip()
        self.tls_enable = parser.getboolean(section, "tls_enable", fallback=False)
        self.ca_file = parser.get(section, "ca_file", fallback="").strip()
        self.cert_file = parser.get(section, "cert_file", fallback="").strip()
        self.key_file = parser.get(section, "key_file", fallback="").strip()
        self.tls_insecure = parser.getboolean(section, "tls_insecure", fallback=False)
        self.allow_anonymous = parser.getboolean(section, "allow_anonymous", fallback=False)
        self.security_mode = parser.get(section, "security_mode", fallback="production").strip().lower()
        self.telemetry_interval = max(
            1.0, parser.getfloat(section, "telemetry_interval_sec", fallback=2.0))
        self.status_interval = max(
            5.0, parser.getfloat(section, "status_interval_sec", fallback=15.0))
        self.metrics_path = parser.get(
            section, "metrics_path", fallback="/tmp/rk3568_app_metrics.json").strip()

        security = "remote_security"
        self.signing_key_file = parser.get(
            security, "command_signing_key_file", fallback="").strip()
        self.replay_state_file = parser.get(
            security, "replay_state_file",
            fallback="/userdata/rk3568_edge_agent/state/replay.json").strip()
        self.allowed_clock_skew_ms = max(
            0, parser.getint(security, "allowed_clock_skew_ms", fallback=300000))
        self.max_replay_records = max(
            100, parser.getint(security, "max_replay_records", fallback=4096))

        ota = "ota"
        self.ota_root = Path(parser.get(
            ota, "root", fallback="/userdata/rk3568_ota").strip())
        self.app_path = Path(parser.get(
            ota, "app_path", fallback="/userdata/rk3568_inspection_terminal").strip())
        self.package_public_key = parser.get(
            ota, "package_public_key", fallback="").strip()
        self.allow_http = parser.getboolean(ota, "allow_http", fallback=False)
        self.trusted_download_hosts = {
            item.strip() for item in parser.get(
                ota, "trusted_download_hosts", fallback="").split(",") if item.strip()
        }
        self.max_package_bytes = max(
            1024 * 1024,
            parser.getint(ota, "max_package_bytes", fallback=700 * 1024 * 1024))
        self.max_unpacked_bytes = max(
            self.max_package_bytes,
            parser.getint(ota, "max_unpacked_bytes", fallback=2 * 1024 * 1024 * 1024))
        self.max_unpack_files = max(
            100, parser.getint(ota, "max_unpack_files", fallback=20000))
        self.health_attempts = max(1, parser.getint(ota, "health_attempts", fallback=3))
        self.health_interval_sec = max(
            1, parser.getint(ota, "health_interval_sec", fallback=5))
        self.health_timeout_sec = max(
            10, parser.getint(ota, "health_timeout_sec", fallback=90))
        self.max_retained_releases = max(
            2, parser.getint(ota, "max_retained_releases", fallback=4))
        self.service_name = parser.get(
            ota, "service_name", fallback="rk_video_ai.service").strip()
        if not SERVICE_RE.fullmatch(self.service_name):
            raise ValueError("invalid [ota] service_name")
        persistent = parser.get(
            ota, "persistent_directories", fallback="data").split(",")
        self.persistent_directories = tuple(
            name.strip() for name in persistent if name.strip())
        if any(not re.fullmatch(r"[A-Za-z0-9._-]+", name)
               or name in {".", ".."} for name in self.persistent_directories):
            raise ValueError("invalid [ota] persistent_directories")

        self.state_dir = Path(self.replay_state_file).parent
        self.audit_file = self.state_dir.parent / "logs" / "audit.jsonl"
        self.ota_state_file = self.ota_root / "state.json"
        self._validate()

    def _validate(self):
        if not self.host or not (1 <= self.port <= 65535):
            raise ValueError("invalid remote MQTT endpoint")
        loopback = self.host in {"127.0.0.1", "localhost", "::1"}
        if self.enable and not self.tls_enable and not loopback:
            raise ValueError("external remote MQTT requires TLS")
        if self.tls_insecure:
            raise ValueError("remote MQTT tls_insecure is forbidden")
        if self.security_mode not in {"development", "production"}:
            raise ValueError("remote security_mode must be development or production")
        if self.allow_anonymous and (self.security_mode == "production" or not loopback):
            raise ValueError("remote MQTT anonymous access is forbidden")
        if self.security_mode == "production" and not self.username and not self.cert_file:
            raise ValueError("production remote MQTT requires a device identity")
        if self.tls_enable and not self.ca_file:
            raise ValueError("remote MQTT TLS requires ca_file")
        if not self.signing_key_file:
            raise ValueError("command_signing_key_file is required")
        if not Path(self.signing_key_file).is_file():
            raise ValueError("command signing key file is missing")
        if self.password_file and not Path(self.password_file).is_file():
            raise ValueError("MQTT password_file is missing")

    def signing_key(self):
        key = Path(self.signing_key_file).read_bytes().strip()
        if len(key) < 32:
            raise ValueError("command signing key must contain at least 32 bytes")
        return key


class AuditLog:
    def __init__(self, path):
        self.path = Path(path)
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.lock = threading.Lock()
        self.previous_hash = ""
        try:
            with self.path.open("rb") as source:
                for line in source:
                    if line.strip():
                        self.previous_hash = json.loads(line).get("record_hash", "")
        except (OSError, ValueError):
            self.previous_hash = ""

    def append(self, event, success, details=None):
        with self.lock:
            record = {
                "ts_ms": now_ms(),
                "event": event,
                "success": bool(success),
                "details": details or {},
                "prev_hash": self.previous_hash,
            }
            record_hash = hashlib.sha256(
                (self.previous_hash + canonical_json(record)).encode("utf-8")
            ).hexdigest()
            record["record_hash"] = record_hash
            with self.path.open("a", encoding="utf-8") as output:
                output.write(canonical_json(record) + "\n")
                output.flush()
                os.fsync(output.fileno())
            self.previous_hash = record_hash


class CommandVerifier:
    def __init__(self, config):
        self.config = config
        self.key = config.signing_key()
        self.path = Path(config.replay_state_file)
        state = load_json(self.path, {})
        self.commands = list(state.get("commands", []))[-config.max_replay_records:]
        self.nonces = list(state.get("nonces", []))[-config.max_replay_records:]
        self.command_set = set(self.commands)
        self.nonce_set = set(self.nonces)
        self.lock = threading.Lock()

    def verify_and_record(self, command):
        if not isinstance(command, dict):
            raise ValueError("command must be an object")
        required = ("cmd_id", "device_id", "cmd_type", "issued_at", "expires_at", "nonce", "signature")
        for key in required:
            if key not in command:
                raise ValueError(f"missing command field: {key}")
        if command["device_id"] != self.config.device_id:
            raise ValueError("command targets another device")

        issued_at = int(command["issued_at"])
        expires_at = int(command["expires_at"])
        current = now_ms()
        if expires_at <= issued_at:
            raise ValueError("invalid command expiry")
        if expires_at < current:
            raise ValueError("command expired")
        if issued_at > current + self.config.allowed_clock_skew_ms:
            raise ValueError("command issued in the future")

        cmd_id = str(command["cmd_id"])
        nonce = str(command["nonce"])
        if not cmd_id or not nonce or len(cmd_id) > 128 or len(nonce) > 256:
            raise ValueError("invalid command identity")
        unsigned = {key: value for key, value in command.items() if key != "signature"}
        expected = hmac.new(
            self.key, canonical_json(unsigned).encode("utf-8"), hashlib.sha256
        ).hexdigest()
        if not hmac.compare_digest(expected, str(command["signature"])):
            raise ValueError("command signature mismatch")

        with self.lock:
            if cmd_id in self.command_set or nonce in self.nonce_set:
                raise ValueError("duplicate command or nonce")
            self.commands.append(cmd_id)
            self.nonces.append(nonce)
            self.commands = self.commands[-self.config.max_replay_records:]
            self.nonces = self.nonces[-self.config.max_replay_records:]
            self.command_set = set(self.commands)
            self.nonce_set = set(self.nonces)
            atomic_write(self.path, canonical_json({
                "commands": self.commands,
                "nonces": self.nonces,
                "updated_at": int(time.time()),
            }) + "\n")
        return command


class MqttTransport:
    def __init__(self, config):
        self.config = config
        self.stop_event = threading.Event()
        self.subscriber = None

    def _common_args(self):
        args = ["-h", self.config.host, "-p", str(self.config.port),
                "-q", str(self.config.qos), "-k", str(self.config.keepalive)]
        if self.config.username:
            args += ["-u", self.config.username]
        if self.config.password_file:
            password = Path(self.config.password_file).read_text(encoding="utf-8").strip()
            args += ["-P", password]
        if self.config.tls_enable:
            args += ["--cafile", self.config.ca_file]
            if self.config.cert_file:
                args += ["--cert", self.config.cert_file]
            if self.config.key_file:
                args += ["--key", self.config.key_file]
        return args

    def publish(self, topic, payload, retain=False, qos=None):
        args = ["mosquitto_pub"] + self._common_args()
        args[args.index("-q") + 1] = str(self.config.qos if qos is None else qos)
        args += ["-t", topic, "-m", canonical_json(payload)]
        if retain:
            args.append("-r")
        completed = subprocess.run(
            args, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
            timeout=15, check=False, text=True)
        return completed.returncode == 0

    def messages(self):
        topic = f"devices/{self.config.device_id}/command"
        backoff = 1
        while not self.stop_event.is_set():
            args = ["mosquitto_sub"] + self._common_args() + [
                "-t", topic, "-F", "%t\t%p"]
            try:
                self.subscriber = subprocess.Popen(
                    args, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                    text=True, bufsize=1)
                backoff = 1
                while not self.stop_event.is_set():
                    line = self.subscriber.stdout.readline()
                    if not line:
                        break
                    _, separator, payload = line.rstrip("\n").partition("\t")
                    if separator:
                        yield payload
            except OSError:
                pass
            finally:
                if self.subscriber and self.subscriber.poll() is None:
                    self.subscriber.terminate()
                    try:
                        self.subscriber.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        self.subscriber.kill()
                self.subscriber = None
            self.stop_event.wait(backoff)
            backoff = min(backoff * 2, 30)

    def close(self):
        self.stop_event.set()
        if self.subscriber and self.subscriber.poll() is None:
            self.subscriber.terminate()


class OTAInstaller:
    def __init__(self, config, audit, progress):
        self.config = config
        self.audit = audit
        self.progress = progress
        self.lock = threading.Lock()
        self.config.ota_root.mkdir(parents=True, exist_ok=True)
        for name in ("releases", "staging", "backups"):
            (self.config.ota_root / name).mkdir(parents=True, exist_ok=True)

    @property
    def current_link(self):
        return self.config.ota_root / "current"

    @property
    def previous_link(self):
        return self.config.ota_root / "previous"

    def _safe_url(self, url):
        parsed = urllib.parse.urlsplit(url)
        if parsed.scheme not in {"https", "http"} or not parsed.hostname:
            raise ValueError("invalid package URL")
        if parsed.scheme == "http" and not self.config.allow_http:
            raise ValueError("plain HTTP package download is disabled")
        if (self.config.trusted_download_hosts and
                parsed.hostname not in self.config.trusted_download_hosts):
            raise ValueError("package host is not trusted")

    def _download(self, url, destination, expected_size):
        self._safe_url(url)
        request = urllib.request.Request(url, headers={"User-Agent": f"rk3568-edge-agent/{VERSION}"})
        total = 0
        with urllib.request.urlopen(request, timeout=30) as response, open(destination, "wb") as output:
            while True:
                chunk = response.read(1024 * 1024)
                if not chunk:
                    break
                total += len(chunk)
                if total > self.config.max_package_bytes:
                    raise ValueError("package exceeds configured size limit")
                output.write(chunk)
            output.flush()
            os.fsync(output.fileno())
        if expected_size and total != int(expected_size):
            raise ValueError("package size mismatch")
        return total

    def _verify_manifest(self, artifact, downloaded):
        manifest = artifact.get("manifest")
        signature = artifact.get("signature", "")
        if not isinstance(manifest, dict) or not signature:
            raise ValueError("signed package manifest is required")
        if manifest.get("sha256") != artifact.get("sha256"):
            raise ValueError("manifest SHA256 mismatch")
        if int(manifest.get("size", -1)) != int(artifact.get("size", -2)):
            raise ValueError("manifest size mismatch")
        if manifest.get("target_platform") != "rk3568-aarch64":
            raise ValueError("package targets another platform")
        if sha256_file(downloaded) != str(artifact.get("sha256", "")).lower():
            raise ValueError("package SHA256 mismatch")
        if not self.config.package_public_key or not Path(self.config.package_public_key).is_file():
            raise ValueError("package verification public key is missing")
        try:
            signature_bytes = base64.b64decode(signature, validate=True)
        except ValueError as error:
            raise ValueError("invalid package signature encoding") from error
        with tempfile.TemporaryDirectory(prefix="rk3568-signature-") as temp_dir:
            data_path = Path(temp_dir) / "manifest.json"
            sig_path = Path(temp_dir) / "manifest.sig"
            data_path.write_text(canonical_json(manifest), encoding="utf-8")
            sig_path.write_bytes(signature_bytes)
            result = subprocess.run([
                "openssl", "dgst", "-sha256", "-verify",
                self.config.package_public_key, "-signature", str(sig_path), str(data_path),
            ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=15, check=False)
        if result.returncode != 0:
            raise ValueError("package signature verification failed")
        return manifest

    def _safe_extract(self, archive, destination):
        destination = Path(destination)
        destination.mkdir(parents=True, exist_ok=False)
        total = 0
        count = 0
        with tarfile.open(archive, "r:gz") as bundle:
            members = bundle.getmembers()
            for member in members:
                count += 1
                total += max(0, member.size)
                if count > self.config.max_unpack_files or total > self.config.max_unpacked_bytes:
                    raise ValueError("unpacked package exceeds configured limits")
                member_path = Path(member.name)
                if (member_path.is_absolute() or ".." in member_path.parts or
                        member.islnk() or member.isdev()):
                    raise ValueError("unsafe entry in application package")
                target = destination / member_path
                target.parent.mkdir(parents=True, exist_ok=True)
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
                    link_name = member.linkname
                    resolved = posixpath.normpath(
                        posixpath.join(str(member_path.parent), link_name))
                    if (not link_name or posixpath.isabs(link_name) or
                            resolved == ".." or resolved.startswith("../")):
                        raise ValueError("unsafe symbolic link in application package")
                    os.symlink(link_name, target)
                else:
                    raise ValueError("unsupported entry in application package")

    def _validate_release(self, release):
        required = [
            release / "bin" / "rk3568_inspection_terminal",
            release / "config" / "sensors.ini",
            release / "scripts" / "board" / "start_all.sh",
            release / "scripts" / "board" / "health_probe.sh",
        ]
        for path in required:
            if not path.is_file():
                raise ValueError(f"application package missing {path.relative_to(release)}")
        binary = required[0]
        header = binary.read_bytes()[:20]
        if len(header) < 20 or header[:4] != b"\x7fELF" or int.from_bytes(header[18:20], "little") != 183:
            raise ValueError("application binary is not AArch64 ELF")
        if not os.access(binary, os.X_OK):
            raise ValueError("application binary is not executable")

    @staticmethod
    def _runtime_script(release, name):
        board_script = Path(release) / "scripts" / "board" / name
        if board_script.is_file():
            return board_script
        return Path(release) / "scripts" / name

    def _replace_link(self, link, target):
        temporary = link.with_name(link.name + f".tmp-{os.getpid()}")
        try:
            temporary.unlink()
        except FileNotFoundError:
            pass
        os.symlink(str(target), temporary)
        os.replace(temporary, link)

    @staticmethod
    def _remove_link(link):
        try:
            link.unlink()
        except FileNotFoundError:
            pass

    @staticmethod
    def _release_manifest_path(release):
        return Path(release) / ".release-manifest.json"

    def _release_version(self, release, fallback="bootstrap"):
        manifest = load_json(self._release_manifest_path(release), {})
        version = str(manifest.get("version", fallback))
        return version if VERSION_RE.fullmatch(version) else fallback

    def _write_release_manifest(self, release, manifest):
        atomic_write(
            self._release_manifest_path(release),
            canonical_json(manifest) + "\n", mode=0o644)

    def _cleanup_releases(self, extra_keep=()):
        releases_root = self.config.ota_root / "releases"
        protected = {Path(path).resolve() for path in extra_keep}
        for link in (self.current_link, self.previous_link):
            if link.is_symlink():
                try:
                    protected.add(link.resolve(strict=True))
                except OSError:
                    pass
        releases = sorted(
            (path for path in releases_root.iterdir()
             if path.is_dir() and not path.name.startswith(".incoming-")),
            key=lambda path: path.stat().st_mtime,
            reverse=True)
        keep = set(protected)
        for release in releases:
            if len(keep) >= self.config.max_retained_releases:
                break
            keep.add(release.resolve())
        for release in releases:
            if release.resolve() not in keep:
                shutil.rmtree(release)

    def _attach_persistent_storage(self, release, migrate_existing=False):
        persistent_root = self.config.ota_root / "persistent"
        persistent_root.mkdir(parents=True, exist_ok=True)
        for name in self.config.persistent_directories:
            source = Path(release) / name
            destination = persistent_root / name
            if source.is_symlink():
                if source.resolve(strict=False) != destination.resolve(strict=False):
                    raise ValueError(f"release {name} points outside persistent storage")
                continue
            if not destination.exists():
                if migrate_existing and source.is_dir():
                    os.rename(source, destination)
                else:
                    destination.mkdir(parents=True)
            if source.exists():
                if not source.is_dir():
                    raise ValueError(f"release persistent path is not a directory: {name}")
                if any(source.iterdir()):
                    raise ValueError(f"application package must not contain persistent data: {name}")
                source.rmdir()
            os.symlink(str(destination), source)

    def _ensure_release_layout(self):
        app_path = self.config.app_path
        if app_path.is_symlink():
            active = app_path.resolve(strict=True)
            if not self.current_link.exists():
                self._replace_link(self.current_link, active)
            self._attach_persistent_storage(active, migrate_existing=True)
            return active
        if not app_path.is_dir():
            raise ValueError("current application directory is missing")
        release = self.config.ota_root / "releases" / f"bootstrap-{int(time.time())}"
        os.rename(app_path, release)
        try:
            self._replace_link(self.current_link, release)
            os.symlink(str(self.current_link), app_path)
            self._attach_persistent_storage(release, migrate_existing=True)
            self._write_release_manifest(release, {
                "type": "bootstrap", "version": "bootstrap",
                "migrated_at": now_ms(),
            })
        except Exception:
            try:
                app_path.unlink()
            except OSError:
                pass
            persistent_data = self.config.ota_root / "persistent" / "data"
            release_data = release / "data"
            if persistent_data.exists() and not release_data.exists():
                os.rename(persistent_data, release_data)
            os.rename(release, app_path)
            raise
        return release

    def _stop_application(self):
        script = self._runtime_script(self.config.app_path, "start_all.sh")
        if script.is_file():
            subprocess.run([str(script), "stop"], timeout=45, check=False)
        subprocess.run(
            ["systemctl", "stop", self.config.service_name],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            timeout=45, check=False)

    def _service_active(self):
        result = subprocess.run(
            ["systemctl", "is-active", "--quiet", self.config.service_name],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            timeout=10, check=False)
        return result.returncode == 0

    def _start_application(self):
        script = self._runtime_script(self.config.app_path, "start_all.sh")
        unit = subprocess.run(
            ["systemctl", "cat", self.config.service_name],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            timeout=10, check=False)
        if unit.returncode == 0:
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

        if not script.is_file():
            raise ValueError(f"application start failed: {systemd_error}")
        result = subprocess.run([str(script), "start"], timeout=60, check=False)
        if result.returncode != 0:
            raise ValueError(
                f"application start failed: {systemd_error}; "
                f"start_all.sh exit code {result.returncode}")

    def _health_gate(self):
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
            if attempt < self.config.health_attempts:
                time.sleep(self.config.health_interval_sec)
        raise ValueError(
            f"health probe failed after {self.config.health_attempts} attempts: "
            f"{last_message}")

    def _save_state(self, **changes):
        state = load_json(self.config.ota_state_file, {})
        state.update(changes)
        state["updated_at"] = now_ms()
        atomic_write(self.config.ota_state_file, canonical_json(state) + "\n")

    def app_version(self):
        if self.current_link.is_symlink():
            try:
                return self._release_version(self.current_link.resolve(strict=True))
            except OSError:
                pass
        state = load_json(self.config.ota_state_file, {})
        return state.get("current_version", "bootstrap")

    def upgrade_app(self, cmd_id, artifact):
        with self.lock:
            stage = self.config.ota_root / "staging" / cmd_id
            if stage.exists():
                shutil.rmtree(stage)
            stage.mkdir(parents=True)
            archive = stage / "package.tar.gz"
            try:
                self.progress(cmd_id, 10, "downloading")
                self._download(artifact["url"], archive, artifact.get("size"))
                self.progress(cmd_id, 25, "verifying signature")
                manifest = self._verify_manifest(artifact, archive)
                if manifest.get("type") != "app" or manifest.get("package_format") != "rk3568-app-v1":
                    raise ValueError("invalid application package manifest")
                version = str(manifest.get("version", ""))
                if not VERSION_RE.fullmatch(version):
                    raise ValueError("invalid application version")
                incoming = self.config.ota_root / "releases" / f".incoming-{cmd_id}"
                if incoming.exists():
                    shutil.rmtree(incoming)
                self.progress(cmd_id, 40, "extracting")
                self._safe_extract(archive, incoming)
                self._validate_release(incoming)
                self._write_release_manifest(incoming, manifest)
                release = self.config.ota_root / "releases" / f"{version}-{cmd_id[-8:]}"
                if release.exists():
                    raise ValueError("release version already exists")
                os.rename(incoming, release)

                self.progress(cmd_id, 55, "stopping current release")
                self._stop_application()
                try:
                    old_release = self._ensure_release_layout()
                    self._attach_persistent_storage(release)
                except Exception:
                    self._start_application()
                    raise
                prior_previous = None
                if self.previous_link.is_symlink():
                    prior_previous = self.previous_link.resolve(strict=True)
                self._replace_link(self.previous_link, old_release)
                self._replace_link(self.current_link, release)
                self._save_state(
                    status="validating", current_version=version,
                    previous_version=self._release_version(old_release),
                    current_release=str(release), previous_release=str(old_release),
                    command_id=cmd_id)
                try:
                    self.progress(cmd_id, 70, "starting candidate")
                    self._start_application()
                    self.progress(cmd_id, 82, "health gate")
                    self._health_gate()
                except Exception as health_error:
                    self._stop_application()
                    self._replace_link(self.current_link, old_release)
                    if prior_previous:
                        self._replace_link(self.previous_link, prior_previous)
                    else:
                        self._remove_link(self.previous_link)
                    self._start_application()
                    try:
                        self._health_gate()
                    except Exception:
                        pass
                    self._save_state(
                        status="rolled_back",
                        current_version=self._release_version(old_release),
                        current_release=str(old_release),
                        previous_release=str(prior_previous or ""),
                        previous_version=(
                            self._release_version(prior_previous) if prior_previous else ""),
                        failed_release=str(release), last_error=str(health_error),
                        command_id=cmd_id)
                    self._cleanup_releases(extra_keep=(release,))
                    raise ValueError(f"candidate failed health gate; rolled back: {health_error}")
                self._save_state(status="healthy", current_version=version,
                                 previous_version=self._release_version(old_release),
                                 current_release=str(release),
                                 previous_release=str(old_release), last_error="",
                                 command_id=cmd_id)
                self._cleanup_releases()
                self.progress(cmd_id, 100, "complete")
                self.audit.append("app_upgrade", True, {
                    "cmd_id": cmd_id, "version": version,
                    "sha256": artifact.get("sha256"), "release": str(release),
                })
                return {"version": version, "release": str(release)}
            except Exception as error:
                self.audit.append("app_upgrade", False, {
                    "cmd_id": cmd_id, "error": str(error),
                    "sha256": artifact.get("sha256"),
                })
                raise
            finally:
                shutil.rmtree(stage, ignore_errors=True)

    def rollback_app(self, cmd_id):
        with self.lock:
            if not self.previous_link.is_symlink():
                raise ValueError("no previous application release")
            current = self.current_link.resolve(strict=True)
            previous = self.previous_link.resolve(strict=True)
            self._stop_application()
            self._replace_link(self.current_link, previous)
            self._replace_link(self.previous_link, current)
            try:
                self._start_application()
                self._health_gate()
            except Exception as error:
                self._stop_application()
                self._replace_link(self.current_link, current)
                self._replace_link(self.previous_link, previous)
                self._start_application()
                raise ValueError(f"manual rollback target failed health gate: {error}")
            self._save_state(
                status="healthy", current_version=self._release_version(previous),
                previous_version=self._release_version(current),
                current_release=str(previous), previous_release=str(current),
                last_error="", command_id=cmd_id)
            self._cleanup_releases()
            self.audit.append("app_rollback", True, {
                "cmd_id": cmd_id, "from": str(current), "to": str(previous),
            })
            return {"current_release": str(previous), "previous_release": str(current)}

    def _restart_with_rollback(self, target, backup):
        self._stop_application()
        try:
            self._start_application()
            self._health_gate()
        except Exception as error:
            self._stop_application()
            os.replace(backup, target)
            self._start_application()
            try:
                self._health_gate()
            except Exception:
                pass
            raise ValueError(f"health gate failed; content restored: {error}")

    def update_config(self, cmd_id, payload):
        content = payload.get("content")
        if not isinstance(content, str) or len(content.encode("utf-8")) > 2 * 1024 * 1024:
            raise ValueError("invalid configuration content")
        expected = str(payload.get("sha256") or hashlib.sha256(content.encode("utf-8")).hexdigest())
        if hashlib.sha256(content.encode("utf-8")).hexdigest() != expected:
            raise ValueError("configuration SHA256 mismatch")
        parser = configparser.ConfigParser(
            interpolation=None, inline_comment_prefixes=("#", ";"))
        try:
            parser.read_string(content)
        except configparser.Error as error:
            raise ValueError(f"configuration syntax invalid: {error}") from error
        required_sections = {"device", "models", "video_source_imx415", "mosaic_stream"}
        if not required_sections.issubset(set(parser.sections())):
            raise ValueError("configuration is missing required six-stream sections")
        if parser.get("device", "device_id", fallback="") != self.config.device_id:
            raise ValueError("configuration device_id mismatch")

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
            "cmd_id": cmd_id, "sha256": expected, "backup": str(backup),
        })
        return {"sha256": expected, "backup": str(backup)}

    def update_model(self, cmd_id, payload):
        model_type = str(payload.get("model_type", ""))
        if model_type not in MODEL_FILES:
            raise ValueError("invalid model_type")
        if payload.get("apply_mode", "restart") != "restart":
            raise ValueError("model hot_swap is disabled until RKNN context handoff is verified")
        artifact = payload.get("artifact") or payload
        stage_dir = self.config.ota_root / "staging" / cmd_id
        stage_dir.mkdir(parents=True, exist_ok=False)
        downloaded = stage_dir / MODEL_FILES[model_type]
        try:
            self._download(artifact["url"], downloaded, artifact.get("size"))
            manifest = self._verify_manifest(artifact, downloaded)
            if manifest.get("type") != "model":
                raise ValueError("invalid model package type")
            if downloaded.read_bytes()[:4] != b"RKNN":
                raise ValueError("model package is not an RKNN file")
            target = self.config.app_path / "model" / MODEL_FILES[model_type]
            backup_dir = self.config.ota_root / "backups" / "model" / model_type
            backup_dir.mkdir(parents=True, exist_ok=True)
            backup = backup_dir / f"{int(time.time())}-{target.name}"
            shutil.copy2(target, backup)
            os.chmod(downloaded, 0o644)
            os.replace(downloaded, target)
            self._restart_with_rollback(target, backup)
            self.audit.append("model_update", True, {
                "cmd_id": cmd_id, "model_type": model_type,
                "sha256": artifact.get("sha256"), "backup": str(backup),
            })
            return {"model_type": model_type, "sha256": artifact.get("sha256")}
        finally:
            shutil.rmtree(stage_dir, ignore_errors=True)

    def _rollback_file(self, cmd_id, category, target, subtype=""):
        backup_dir = self.config.ota_root / "backups" / category
        if subtype:
            backup_dir /= subtype
        candidates = sorted(
            (path for path in backup_dir.glob("*") if path.is_file()),
            key=lambda path: path.stat().st_mtime,
            reverse=True)
        if not candidates:
            raise ValueError(f"no {category} backup is available")
        selected = candidates[0]
        current_backup = backup_dir / f"rollback-source-{int(time.time())}-{target.name}"
        shutil.copy2(target, current_backup)
        replacement = target.with_name(target.name + f".rollback-{os.getpid()}")
        shutil.copy2(selected, replacement)
        os.replace(replacement, target)
        try:
            self._stop_application()
            self._start_application()
            self._health_gate()
        except Exception as error:
            self._stop_application()
            shutil.copy2(current_backup, replacement)
            os.replace(replacement, target)
            self._start_application()
            try:
                self._health_gate()
            except Exception:
                pass
            raise ValueError(f"rollback target failed health gate; original restored: {error}")
        self.audit.append(f"{category}_rollback", True, {
            "cmd_id": cmd_id, "target": str(target), "restored_from": str(selected),
        })
        return {"target": str(target), "restored_from": str(selected)}

    def rollback_config(self, cmd_id):
        target = self.config.app_path / "config" / "sensors.ini"
        return self._rollback_file(cmd_id, "config", target)

    def rollback_model(self, cmd_id, payload):
        model_type = str(payload.get("model_type", ""))
        if model_type not in MODEL_FILES:
            raise ValueError("invalid model_type")
        target = self.config.app_path / "model" / MODEL_FILES[model_type]
        return self._rollback_file(cmd_id, "model", target, model_type)

    def model_info(self):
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

    def update_labels(self, cmd_id, payload):
        model_type = str(payload.get("model_type", ""))
        if model_type not in LABEL_FILES:
            raise ValueError("invalid model_type")
        text = payload.get("labels_text", "")
        if not text and isinstance(payload.get("labels"), list):
            labels = payload["labels"]
            names = []
            for item in labels:
                if not isinstance(item, dict) or not str(item.get("name", "")).strip():
                    raise ValueError("invalid label entry")
                names.append(str(item["name"]).strip())
            text = "\n".join(names) + "\n"
        if not isinstance(text, str) or not text.strip() or len(text.encode("utf-8")) > 1024 * 1024:
            raise ValueError("invalid labels content")
        target = self.config.app_path / "model" / LABEL_FILES[model_type]
        backup_dir = self.config.ota_root / "backups" / "label" / model_type
        backup_dir.mkdir(parents=True, exist_ok=True)
        backup = backup_dir / f"{int(time.time())}-{target.name}"
        shutil.copy2(target, backup)
        atomic_write(target, text, mode=0o644)
        self.audit.append("label_update", True, {
            "cmd_id": cmd_id, "model_type": model_type,
            "sha256": hashlib.sha256(text.encode("utf-8")).hexdigest(),
            "backup": str(backup),
        })
        return {"model_type": model_type, "requires_restart": False}


class EdgeAgent:
    def __init__(self, config):
        self.config = config
        self.audit = AuditLog(config.audit_file)
        self.verifier = CommandVerifier(config)
        self.transport = MqttTransport(config)
        self.stop_event = threading.Event()
        self.started_at = now_ms()
        self.ota = OTAInstaller(config, self.audit, self.send_progress)
        self.telemetry_thread = None

    def publish(self, suffix, payload, retain=False, qos=None):
        return self.transport.publish(
            f"devices/{self.config.device_id}/{suffix}", payload, retain=retain, qos=qos)

    def send_progress(self, cmd_id, percent, status):
        self.publish(f"ota/progress/{cmd_id}", {
            "cmd_id": cmd_id, "type": "progress", "percent": int(percent),
            "status": status, "timestamp": now_ms(),
        })

    def send_response(self, cmd_id, success, message, result=None, error_code=""):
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

    def metrics(self):
        metrics = load_json(self.config.metrics_path, {})
        if not isinstance(metrics, dict):
            metrics = {}
        metrics.update({
            "device_id": self.config.device_id,
            "site_id": self.config.site_id,
            "app_version": self.ota.app_version(),
            "edge_agent_version": VERSION,
            "remote_agent": True,
            "source": "edge_agent",
            "reported_at_ms": now_ms(),
            "npu_load_percent": read_percent([
                "/sys/kernel/debug/rknpu/load", "/proc/rknpu/load"]),
            "rga_load_percent": read_percent([
                "/sys/kernel/debug/rkrga/load"]),
        })
        metrics.update(read_thermal_temperatures())
        return metrics

    def status(self):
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

    def telemetry_loop(self):
        next_status = 0.0
        while not self.stop_event.is_set():
            current = time.monotonic()
            self.publish("telemetry", self.metrics(), qos=0)
            if current >= next_status:
                self.publish("status", self.status(), retain=True)
                next_status = current + self.config.status_interval
            self.stop_event.wait(self.config.telemetry_interval)

    def _require_reason(self, command):
        if command.get("cmd_type") not in HIGH_RISK_COMMANDS:
            return
        reason = str((command.get("payload") or {}).get("reason", "")).strip()
        if len(reason) < 8:
            raise ValueError("high-risk command requires a reason with at least 8 chars")

    def _run_command(self, command):
        cmd_type = command["cmd_type"]
        cmd_id = command["cmd_id"]
        payload = command.get("payload") or {}
        self._require_reason(command)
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
                "current_version": self.ota.app_version(), "status": "bootstrap"})
        if cmd_type == "app_upgrade":
            return self.ota.upgrade_app(cmd_id, payload.get("artifact") or payload)
        if cmd_type == "app_rollback":
            return self.ota.rollback_app(cmd_id)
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
        if cmd_type == "model_update":
            return self.ota.update_model(cmd_id, payload)
        if cmd_type == "model_rollback":
            return self.ota.rollback_model(cmd_id, payload)
        if cmd_type == "model_get_info":
            return {"models": self.ota.model_info()}
        if cmd_type == "label_update":
            return self.ota.update_labels(cmd_id, payload)
        if cmd_type == "restart_service":
            self.ota._stop_application()
            self.ota._start_application()
            health = self.ota._health_gate()
            return {
                "service": self.config.service_name,
                "status": "healthy",
                "health_attempts": health["attempts"],
            }
        if cmd_type == "collect_diagnostics":
            return self.collect_diagnostics(cmd_id)
        if cmd_type == "reboot_device":
            self.audit.append("reboot_device", True, {"cmd_id": cmd_id})
            subprocess.Popen(["systemctl", "reboot"])
            return {"status": "rebooting"}
        raise ValueError(f"unsupported command: {cmd_type}")

    def collect_diagnostics(self, cmd_id):
        output_dir = self.config.ota_root / "diagnostics"
        output_dir.mkdir(parents=True, exist_ok=True)
        destination = output_dir / f"diagnostics-{self.config.device_id}-{cmd_id}.tar.gz"
        with tempfile.TemporaryDirectory(prefix="rk3568-diagnostics-") as temp:
            root = Path(temp)
            shutil.copy2(self.config.metrics_path, root / "metrics.json")
            state = load_json(self.config.ota_state_file, {})
            atomic_write(root / "ota-state.json", canonical_json(state) + "\n", 0o644)
            subprocess.run(
                ["journalctl", "-u", self.config.service_name, "-n", "500",
                 "--no-pager", "--output=short-iso", "--output-file", str(root / "service.log")],
                timeout=30, check=False)
            with tarfile.open(destination, "w:gz") as archive:
                for path in root.iterdir():
                    archive.add(path, arcname=path.name, recursive=False)
        self.audit.append("collect_diagnostics", True, {
            "cmd_id": cmd_id, "path": str(destination), "sha256": sha256_file(destination),
        })
        return {"path": str(destination), "size": destination.stat().st_size,
                "sha256": sha256_file(destination)}

    def handle_payload(self, payload):
        cmd_id = "unknown"
        try:
            raw = json.loads(payload)
            cmd_id = str(raw.get("cmd_id", "unknown")) if isinstance(raw, dict) else "unknown"
            command = self.verifier.verify_and_record(raw)
            self.audit.append("command_accepted", True, {
                "cmd_id": cmd_id, "cmd_type": command.get("cmd_type"),
                "actor": command.get("actor", ""),
            })
            result = self._run_command(command)
            self.send_response(cmd_id, True, "command completed", result)
        except Exception as error:
            self.audit.append("command_rejected_or_failed", False, {
                "cmd_id": cmd_id, "error": str(error),
            })
            self.send_response(cmd_id, False, str(error), error_code="COMMAND_FAILED")

    def run(self):
        if not self.config.enable:
            raise ValueError("[remote] enable is false")
        self.telemetry_thread = threading.Thread(
            target=self.telemetry_loop, name="edge-telemetry", daemon=True)
        self.telemetry_thread.start()
        self.audit.append("agent_started", True, {"version": VERSION})
        for payload in self.transport.messages():
            if self.stop_event.is_set():
                break
            self.handle_payload(payload)

    def stop(self):
        self.stop_event.set()
        self.transport.close()
        if self.telemetry_thread:
            self.telemetry_thread.join(timeout=5)
        try:
            self.publish("status", {
                "device_id": self.config.device_id, "online": False,
                "status": "offline", "remote_agent": True,
                "source": "edge_agent", "timestamp": now_ms(),
            }, retain=True)
        except Exception:
            pass
        self.audit.append("agent_stopped", True, {"version": VERSION})


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description="RK3568 independent remote operations agent")
    parser.add_argument(
        "--config", default=os.getenv(
            "RK3568_EDGE_CONFIG", "/userdata/rk3568_inspection_terminal/config/sensors.ini"))
    parser.add_argument("--check-config", action="store_true")
    return parser.parse_args(argv)


def main(argv=None):
    args = parse_args(argv)
    try:
        config = AgentConfig(args.config)
        if args.check_config:
            print(f"configuration valid for {config.device_id}")
            return 0
        agent = EdgeAgent(config)
        for signum in (signal.SIGTERM, signal.SIGINT):
            signal.signal(signum, lambda _signum, _frame: agent.stop())
        agent.run()
        return 0
    except Exception as error:
        print(f"rk3568-edge-agent: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
