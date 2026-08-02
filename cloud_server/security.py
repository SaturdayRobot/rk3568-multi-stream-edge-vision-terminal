#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Security primitives for the RK3568 remote-operations cloud service."""

import base64
import hashlib
import hmac
import json
import os
import re
import secrets
import threading
import time
from collections import defaultdict, deque
from pathlib import Path


ROLE_VIEWER = "viewer"
ROLE_OPERATOR = "operator"
ROLE_ADMIN = "admin"

SAFE_COMMANDS = {
    "get_status",
    "get_device_info",
    "collect_diagnostics",
    "model_get_info",
    "app_get_version",
    "app_check_update",
    "config_get",
    "config_validate",
}

HIGH_RISK_COMMANDS = {
    "config_update",
    "config_rollback",
    "model_update",
    "model_rollback",
    "label_update",
    "app_upgrade",
    "app_rollback",
    "restart_service",
    "reboot_device",
    "factory_reset",
}

VALID_PACKAGE_TYPES = {"model", "config", "app", "label"}
FILENAME_RE = re.compile(r"^[A-Za-z0-9._-]{1,160}$")
DEVICE_ID_RE = re.compile(r"^[A-Za-z0-9._-]{1,80}$")
RECORDING_ID_RE = re.compile(r"^[A-Za-z0-9._-]{1,160}$")
SHA256_RE = re.compile(r"^[a-f0-9]{64}$")
UPLOAD_NONCE_RE = re.compile(r"^[A-Za-z0-9_-]{16,128}$")
UPLOAD_FILENAME_RE = re.compile(r"^[A-Za-z0-9._-]{1,160}\.(?:mp4|mkv|webm)$")


def _b64url(data: bytes) -> str:
    return base64.urlsafe_b64encode(data).decode("ascii").rstrip("=")


def _b64url_decode(data: str) -> bytes:
    padding = "=" * ((4 - len(data) % 4) % 4)
    return base64.urlsafe_b64decode((data + padding).encode("ascii"))


def canonical_json(data) -> str:
    return json.dumps(data, sort_keys=True, separators=(",", ":"), ensure_ascii=False)


def hash_password(password: str, salt: str = "", rounds: int = 200_000) -> str:
    if not salt:
        salt = secrets.token_urlsafe(18)
    digest = hashlib.pbkdf2_hmac(
        "sha256",
        password.encode("utf-8"),
        salt.encode("utf-8"),
        rounds,
    )
    return f"pbkdf2_sha256${rounds}${salt}${_b64url(digest)}"


def verify_password(password: str, stored: str) -> bool:
    try:
        algo, rounds_s, salt, expected = stored.split("$", 3)
        if algo != "pbkdf2_sha256":
            return False
        candidate = hash_password(password, salt, int(rounds_s))
        return hmac.compare_digest(candidate, stored)
    except Exception:
        return False


class RateLimiter:
    def __init__(self, max_events: int, window_sec: int):
        self.max_events = max_events
        self.window_sec = window_sec
        self.events = defaultdict(deque)
        self.lock = threading.Lock()

    def allow(self, key: str) -> bool:
        now = time.time()
        with self.lock:
            bucket = self.events[key]
            while bucket and now - bucket[0] > self.window_sec:
                bucket.popleft()
            if len(bucket) >= self.max_events:
                return False
            bucket.append(now)
            return True


class SecurityService:
    """Authentication, authorization, signing and audit for cloud APIs."""

    def __init__(self, data_dir: str, log_dir: str):
        self.data_dir = Path(data_dir)
        self.log_dir = Path(log_dir)
        self.users_file = self.data_dir / "users.json"
        self.audit_log = self.log_dir / "audit.jsonl"
        self.mode = os.getenv("RK3568_CLOUD_SECURITY_MODE", "development").strip().lower()
        self.secret_key = os.getenv("RK3568_CLOUD_SECRET_KEY", "")
        self.command_signing_key = self._load_secret(
            "RK3568_CLOUD_COMMAND_SIGNING_KEY",
            "RK3568_CLOUD_COMMAND_SIGNING_KEY_FILE",
        )
        self.token_ttl_sec = int(os.getenv("RK3568_CLOUD_TOKEN_TTL_SEC", "28800"))
        self.download_token_ttl_sec = int(os.getenv("RK3568_CLOUD_DOWNLOAD_TOKEN_TTL_SEC", "900"))
        self.login_limiter = RateLimiter(12, 60)
        self.api_limiter = RateLimiter(240, 60)
        upload_key_path = os.getenv("RK3568_CLOUD_DEVICE_UPLOAD_KEYS_FILE", "").strip()
        self.device_upload_keys_file = (
            Path(upload_key_path) if upload_key_path else
            self.data_dir / "device_upload_keys.json"
        )
        self.device_upload_max_age_ms = max(
            60_000, min(int(os.getenv("RK3568_CLOUD_DEVICE_UPLOAD_MAX_AGE_MS", "300000")), 1_800_000))
        self.device_upload_nonce_limit = max(
            100, min(int(os.getenv("RK3568_CLOUD_DEVICE_UPLOAD_NONCE_LIMIT", "10000")), 100_000))
        self.device_upload_lock = threading.Lock()
        self.used_device_upload_nonces = {}
        self.audit_lock = threading.Lock()
        self.users_lock = threading.Lock()
        self._audit_prev_hash = ""

        if not self.secret_key:
            if self.mode == "production":
                self.secret_key = ""
            else:
                self.secret_key = "development-only-change-before-production"
        if not self.command_signing_key:
            self.command_signing_key = self.secret_key

        self.data_dir.mkdir(parents=True, exist_ok=True)
        self.log_dir.mkdir(parents=True, exist_ok=True)
        self.users = self._load_users()
        self._bootstrap_admin_from_env()
        self._load_audit_tail()

    @staticmethod
    def _load_secret(value_env: str, file_env: str) -> str:
        value = os.getenv(value_env, "")
        if value:
            return value
        path = os.getenv(file_env, "").strip()
        if not path:
            return ""
        try:
            return Path(path).read_text(encoding="utf-8").strip()
        except OSError:
            return ""

    def _device_upload_secret(self, device_id: str) -> str:
        try:
            with self.device_upload_keys_file.open("r", encoding="utf-8") as source:
                data = json.load(source)
        except (OSError, ValueError):
            return ""
        devices = data.get("devices", {}) if isinstance(data, dict) else {}
        record = devices.get(device_id) if isinstance(devices, dict) else None
        if isinstance(record, str):
            return record.strip()
        if not isinstance(record, dict) or record.get("enabled", True) is False:
            return ""
        return str(record.get("secret", "")).strip()

    def authenticate_recording_upload(self, headers, content_length, method, path):
        """Authenticate one bounded recording upload without a user bearer token."""
        try:
            length = int(content_length)
        except (TypeError, ValueError):
            return None, "invalid_content_length"
        if length <= 0:
            return None, "invalid_content_length"

        device_id = str(headers.get("X-Device-Id", "")).strip()
        recording_id = str(headers.get("X-Recording-Id", "")).strip()
        content_sha256 = str(headers.get("X-Content-Sha256", "")).strip().lower()
        nonce = str(headers.get("X-Upload-Nonce", "")).strip()
        signature = str(headers.get("X-Upload-Signature", "")).strip().lower()
        filename = str(headers.get("X-File-Name", "")).strip()
        event_types = str(headers.get("X-Event-Types", "")).strip()
        try:
            issued_at = int(headers.get("X-Upload-Issued-At", ""))
            start_real_ms = int(headers.get("X-Start-Ms", "0"))
            end_real_ms = int(headers.get("X-End-Ms", "0"))
            trigger_real_ms = int(headers.get("X-Trigger-Ms", "0"))
            camera_id = int(headers.get("X-Camera-Id", "-1"))
            duration_sec = int(headers.get("X-Duration-Sec", "0"))
        except (TypeError, ValueError):
            return None, "invalid_upload_metadata"

        if (not DEVICE_ID_RE.fullmatch(device_id) or
                not RECORDING_ID_RE.fullmatch(recording_id) or
                not SHA256_RE.fullmatch(content_sha256) or
                not UPLOAD_NONCE_RE.fullmatch(nonce) or
                not SHA256_RE.fullmatch(signature) or
                not UPLOAD_FILENAME_RE.fullmatch(filename) or
                len(event_types) > 256 or '\n' in event_types or '\r' in event_types or
                start_real_ms < 0 or end_real_ms < 0 or trigger_real_ms < 0 or
                camera_id < -1 or camera_id > 6 or duration_sec < 0 or duration_sec > 3600):
            return None, "invalid_upload_identity"

        now_ms = int(time.time() * 1000)
        if abs(now_ms - issued_at) > self.device_upload_max_age_ms:
            return None, "expired_upload_request"

        secret = self._device_upload_secret(device_id)
        if len(secret) < 32:
            return None, "unknown_device_upload_identity"

        canonical = "\n".join([
            "v1", str(method).upper(), str(path), device_id, recording_id,
            content_sha256, str(length), str(issued_at), nonce, filename,
            event_types, str(start_real_ms), str(end_real_ms),
            str(trigger_real_ms), str(camera_id), str(duration_sec), "",
        ])
        expected = hmac.new(
            secret.encode("utf-8"), canonical.encode("utf-8"), hashlib.sha256).hexdigest()
        if not hmac.compare_digest(signature, expected):
            return None, "invalid_upload_signature"

        nonce_key = f"{device_id}:{nonce}"
        with self.device_upload_lock:
            cutoff = now_ms - self.device_upload_max_age_ms
            self.used_device_upload_nonces = {
                key: timestamp for key, timestamp in self.used_device_upload_nonces.items()
                if timestamp >= cutoff
            }
            if nonce_key in self.used_device_upload_nonces:
                return None, "replayed_upload_request"
            self.used_device_upload_nonces[nonce_key] = now_ms
            if len(self.used_device_upload_nonces) > self.device_upload_nonce_limit:
                oldest = min(self.used_device_upload_nonces,
                             key=self.used_device_upload_nonces.get)
                self.used_device_upload_nonces.pop(oldest, None)

        return {
            "username": f"device:{device_id}",
            "role": "device",
            "device_id": device_id,
        }, ""

    def production_findings(self):
        findings = []
        if self.mode == "production" and len(self.secret_key) < 32:
            findings.append("RK3568_CLOUD_SECRET_KEY must be at least 32 chars in production")
        if self.mode == "production" and len(self.command_signing_key) < 32:
            findings.append("RK3568_CLOUD_COMMAND_SIGNING_KEY must be at least 32 chars in production")
        if not self.users:
            findings.append("no cloud users configured; set RK3568_CLOUD_BOOTSTRAP_ADMIN_PASSWORD once")
        return findings

    def production_ready(self) -> bool:
        return not self.production_findings()

    def _load_users(self):
        if not self.users_file.exists():
            return {}
        try:
            with self.users_file.open("r", encoding="utf-8") as f:
                data = json.load(f)
            return data.get("users", {})
        except Exception:
            return {}

    def _save_users(self):
        tmp = self.users_file.with_suffix(".json.tmp")
        with tmp.open("w", encoding="utf-8") as f:
            json.dump({"users": self.users}, f, indent=2, ensure_ascii=False)
        tmp.replace(self.users_file)

    def _bootstrap_admin_from_env(self):
        if self.users:
            return
        password = os.getenv("RK3568_CLOUD_BOOTSTRAP_ADMIN_PASSWORD", "")
        if not password:
            return
        self.users["admin"] = {
            "username": "admin",
            "role": ROLE_ADMIN,
            "password_hash": hash_password(password),
            "created_at": int(time.time()),
            "disabled": False,
        }
        self._save_users()

    def _load_audit_tail(self):
        if not self.audit_log.exists():
            self._audit_prev_hash = ""
            return
        try:
            last = ""
            with self.audit_log.open("r", encoding="utf-8") as f:
                for line in f:
                    if line.strip():
                        last = line
            if last:
                self._audit_prev_hash = json.loads(last).get("record_hash", "")
        except Exception:
            self._audit_prev_hash = ""

    def authenticate_password(self, username: str, password: str, ip: str = ""):
        if not self.login_limiter.allow(f"login:{ip}:{username}"):
            return None, "rate_limited"
        with self.users_lock:
            user = self.users.get(username)
        if not user or user.get("disabled"):
            return None, "invalid_credentials"
        if not verify_password(password, user.get("password_hash", "")):
            return None, "invalid_credentials"
        return {
            "username": user["username"],
            "role": user.get("role", ROLE_VIEWER),
        }, None

    def issue_token(self, user):
        now = int(time.time())
        payload = {
            "sub": user["username"],
            "role": user.get("role", ROLE_VIEWER),
            "iat": now,
            "exp": now + self.token_ttl_sec,
            "nonce": secrets.token_urlsafe(12),
        }
        body = _b64url(canonical_json(payload).encode("utf-8"))
        sig = hmac.new(self.secret_key.encode("utf-8"), body.encode("ascii"), hashlib.sha256).hexdigest()
        return f"{body}.{sig}", payload

    def verify_token(self, token: str):
        if not token or "." not in token or not self.secret_key:
            return None
        try:
            body, sig = token.rsplit(".", 1)
            expected = hmac.new(
                self.secret_key.encode("utf-8"),
                body.encode("ascii"),
                hashlib.sha256,
            ).hexdigest()
            if not hmac.compare_digest(sig, expected):
                return None
            payload = json.loads(_b64url_decode(body).decode("utf-8"))
            if int(payload.get("exp", 0)) < int(time.time()):
                return None
            username = payload.get("sub", "")
            with self.users_lock:
                user = self.users.get(username)
            if not user or user.get("disabled"):
                return None
            return {
                "username": username,
                "role": payload.get("role", user.get("role", ROLE_VIEWER)),
            }
        except Exception:
            return None

    def authorize_api(self, user, method: str, path: str) -> bool:
        role = user.get("role", ROLE_VIEWER)
        if role == ROLE_ADMIN:
            return True
        if method == "GET":
            return True
        if role == ROLE_OPERATOR:
            if path.endswith("/commands") or path.endswith("/diagnostics"):
                return True
            return "/commands/" in path
        return False

    def authorize_command(self, user, cmd_type: str) -> bool:
        role = user.get("role", ROLE_VIEWER)
        if cmd_type in SAFE_COMMANDS:
            return role in {ROLE_OPERATOR, ROLE_ADMIN}
        if cmd_type in HIGH_RISK_COMMANDS:
            return role == ROLE_ADMIN
        return role == ROLE_ADMIN

    def high_risk_confirmation_error(self, cmd_type: str, device_id: str, headers, payload):
        if cmd_type not in HIGH_RISK_COMMANDS:
            return ""
        expected = f"{cmd_type}:{device_id}"
        confirmed = headers.get("X-Confirm-Command", "")
        reason = ""
        ticket_id = ""
        if isinstance(payload, dict):
            reason = str(payload.get("reason", "")).strip()
            ticket_id = str(payload.get("ticket_id", "")).strip()
        if confirmed != expected:
            return f"high-risk command requires X-Confirm-Command: {expected}"
        if len(reason) < 8:
            return "high-risk command requires payload.reason with at least 8 chars"
        if len(ticket_id) > 80:
            return "ticket_id is too long"
        return ""

    def sign_command(self, command: dict) -> str:
        unsigned = {k: v for k, v in command.items() if k != "signature"}
        return hmac.new(
            self.command_signing_key.encode("utf-8"),
            canonical_json(unsigned).encode("utf-8"),
            hashlib.sha256,
        ).hexdigest()

    def issue_download_token(self, pkg_type: str, filename: str) -> str:
        exp = int(time.time()) + self.download_token_ttl_sec
        body = _b64url(canonical_json({
            "pkg_type": pkg_type,
            "filename": filename,
            "exp": exp,
        }).encode("utf-8"))
        sig = hmac.new(self.secret_key.encode("utf-8"), body.encode("ascii"), hashlib.sha256).hexdigest()
        return f"{body}.{sig}"

    def verify_download_token(self, token: str, pkg_type: str, filename: str) -> bool:
        payload = self.verify_detached_token(token)
        return bool(
            payload and
            payload.get("pkg_type") == pkg_type and
            payload.get("filename") == filename and
            int(payload.get("exp", 0)) >= int(time.time())
        )

    def issue_recording_download_token(self, device_id: str, filename: str) -> str:
        exp = int(time.time()) + self.download_token_ttl_sec
        body = _b64url(canonical_json({
            "kind": "recording",
            "device_id": device_id,
            "filename": filename,
            "exp": exp,
        }).encode("utf-8"))
        sig = hmac.new(self.secret_key.encode("utf-8"), body.encode("ascii"), hashlib.sha256).hexdigest()
        return f"{body}.{sig}"

    def verify_recording_download_token(self, token: str, device_id: str, filename: str) -> bool:
        payload = self.verify_detached_token(token)
        return bool(
            payload and payload.get("kind") == "recording" and
            payload.get("device_id") == device_id and
            payload.get("filename") == filename and
            int(payload.get("exp", 0)) >= int(time.time())
        )

    def verify_detached_token(self, token: str):
        if not token or "." not in token or not self.secret_key:
            return None
        try:
            body, sig = token.rsplit(".", 1)
            expected = hmac.new(self.secret_key.encode("utf-8"), body.encode("ascii"), hashlib.sha256).hexdigest()
            if not hmac.compare_digest(sig, expected):
                return None
            return json.loads(_b64url_decode(body).decode("utf-8"))
        except Exception:
            return None

    def audit(self, event: str, user, success: bool, request_meta=None, details=None):
        with self.audit_lock:
            prev_hash = self._audit_prev_hash
            record = {
                "ts": int(time.time() * 1000),
                "event": event,
                "actor": (user or {}).get("username", "anonymous"),
                "role": (user or {}).get("role", ""),
                "success": bool(success),
                "request": request_meta or {},
                "details": details or {},
                "prev_hash": prev_hash,
            }
            payload = canonical_json(record)
            record_hash = hashlib.sha256(
                (prev_hash + payload + self.secret_key).encode("utf-8")
            ).hexdigest()
            record["record_hash"] = record_hash
            with self.audit_log.open("a", encoding="utf-8") as f:
                f.write(canonical_json(record) + "\n")
            self._audit_prev_hash = record_hash
        return record


def sanitize_package_name(pkg_type: str, filename: str):
    if not isinstance(pkg_type, str) or not isinstance(filename, str):
        return None, "invalid package reference"
    if pkg_type not in VALID_PACKAGE_TYPES:
        return None, "invalid package type"
    if "/" in filename or "\\" in filename or ".." in filename:
        return None, "invalid package filename"
    if not FILENAME_RE.match(filename):
        return None, "invalid package filename"
    return filename, None
