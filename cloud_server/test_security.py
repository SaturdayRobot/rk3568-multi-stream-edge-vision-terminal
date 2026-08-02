#!/usr/bin/env python3
# -*- coding: utf-8 -*-

import importlib
import hashlib
import hmac
import io
import json
import os
import sys
import tempfile
import unittest
import subprocess
import time
from pathlib import Path
from urllib.parse import urlsplit


SERVER_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SERVER_DIR))

os.environ["RK3568_CLOUD_DISABLE_MQTT_START"] = "1"
os.environ["RK3568_CLOUD_SECRET_KEY"] = "test-secret-key-test-secret-key-123456"
os.environ["RK3568_CLOUD_COMMAND_SIGNING_KEY"] = "test-command-signing-key-test-123456"

from security import ROLE_ADMIN, ROLE_OPERATOR, ROLE_VIEWER, hash_password

server = importlib.import_module("server")


class CloudSecurityTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.data_dir = Path(self.tmp.name) / "data"
        self.log_dir = Path(self.tmp.name) / "logs"
        self.package_dir = self.data_dir / "packages"
        self.recordings_dir = self.data_dir / "recordings"
        self.recording_upload_secret = "recording-upload-test-secret-0123456789"
        self.device_upload_keys = self.data_dir / "device_upload_keys.json"
        self.data_dir.mkdir(parents=True, exist_ok=True)
        self.device_upload_keys.write_text(json.dumps({
            "devices": {
                "rk3568-test-01": {"secret": self.recording_upload_secret},
            },
        }), encoding="utf-8")
        os.environ["RK3568_CLOUD_DEVICE_UPLOAD_KEYS_FILE"] = str(self.device_upload_keys)

        server.security = server.SecurityService(str(self.data_dir), str(self.log_dir))
        server.security.users = {
            "viewer": self._user("viewer", "viewer-pass", ROLE_VIEWER),
            "operator": self._user("operator", "operator-pass", ROLE_OPERATOR),
            "admin": self._user("admin", "admin-pass", ROLE_ADMIN),
        }
        server.security._save_users()

        server.data_store = server.DataStore(str(self.data_dir / "devices.json"))
        server.ota_manager = server.OTAPackageManager(str(self.package_dir))
        server.recording_store = server.RecordingStore(
            str(self.recordings_dir), max_per_device=3, max_total_bytes=1024 * 1024)
        server.mqtt_client = server.MQTTClient("unused", 1883, server.data_store)
        self.sent_commands = []

        def fake_send_command(device_id, cmd_type, payload=None, priority="normal", prepared=None):
            if prepared is None:
                return None, "prepared command required"
            self.sent_commands.append(dict(prepared))
            stored = dict(prepared)
            stored["status"] = "sent"
            server.data_store.add_command(stored)
            return prepared["cmd_id"], None

        server.mqtt_client.send_command = fake_send_command
        server.app.config["TESTING"] = True
        server.CONFIG["public_base_url"] = "http://192.168.137.1:5000"
        server.CONFIG["recording_max_upload_bytes"] = 1024 * 1024
        self.client = server.app.test_client()

    def tearDown(self):
        self.tmp.cleanup()

    def _user(self, username, password, role):
        return {
            "username": username,
            "role": role,
            "password_hash": hash_password(password),
            "created_at": 1,
            "disabled": False,
        }

    def _token(self, username):
        user = server.security.users[username]
        token, _ = server.security.issue_token(user)
        return token

    def _auth(self, username, extra=None):
        headers = {"Authorization": f"Bearer {self._token(username)}"}
        if extra:
            headers.update(extra)
        return headers

    def _recording_headers(self, payload, recording_id="clip-001", nonce="uploadnonce-000001"):
        issued_at = int(time.time() * 1000)
        filename = "clip.mp4"
        event_types = "Person"
        metadata = {
            "X-Device-Id": "rk3568-test-01",
            "X-Recording-Id": recording_id,
            "X-File-Name": filename,
            "X-Event-Types": event_types,
            "X-Start-Ms": "1700000000000",
            "X-End-Ms": "1700000006000",
            "X-Trigger-Ms": "1700000003000",
            "X-Camera-Id": "1",
            "X-Duration-Sec": "6",
            "X-Content-Sha256": hashlib.sha256(payload).hexdigest(),
            "X-Upload-Issued-At": str(issued_at),
            "X-Upload-Nonce": nonce,
        }
        canonical = "\n".join([
            "v1", "POST", "/api/recordings/upload",
            metadata["X-Device-Id"], metadata["X-Recording-Id"],
            metadata["X-Content-Sha256"], str(len(payload)),
            metadata["X-Upload-Issued-At"], metadata["X-Upload-Nonce"],
            filename, event_types, metadata["X-Start-Ms"], metadata["X-End-Ms"],
            metadata["X-Trigger-Ms"], metadata["X-Camera-Id"],
            metadata["X-Duration-Sec"], "",
        ])
        metadata["X-Upload-Signature"] = hmac.new(
            self.recording_upload_secret.encode("utf-8"), canonical.encode("utf-8"),
            hashlib.sha256).hexdigest()
        return metadata

    def test_unauthenticated_api_is_rejected(self):
        resp = self.client.get("/api/devices")
        self.assertEqual(resp.status_code, 401)
        self.assertEqual(resp.get_json()["error"], "authentication_required")

    def test_device_hmac_upload_and_short_lived_browser_download(self):
        payload = b"recording-bytes"
        upload = self.client.post(
            "/api/recordings/upload",
            headers=self._recording_headers(payload), data=payload)
        self.assertEqual(upload.status_code, 200)
        recording = upload.get_json()["recording"]
        self.assertEqual(recording["sha256"], hashlib.sha256(payload).hexdigest())

        listed = self.client.get("/api/recordings", headers=self._auth("viewer"))
        self.assertEqual(listed.status_code, 200)
        self.assertEqual(len(listed.get_json()["recordings"]), 1)
        filename = recording["file_path"]

        token = self.client.get(
            f"/api/recordings/rk3568-test-01/{filename}/access-token",
            headers=self._auth("viewer"))
        self.assertEqual(token.status_code, 200)
        download = self.client.get(
            f"/api/recordings/rk3568-test-01/{filename}?download_token="
            f"{token.get_json()['download_token']}")
        self.assertEqual(download.status_code, 200)
        self.assertEqual(download.get_data(), payload)
        download.close()

    def test_recording_upload_rejects_replay_and_checksum_mismatch(self):
        payload = b"recording-bytes"
        headers = self._recording_headers(payload, nonce="uploadnonce-000002")
        first = self.client.post("/api/recordings/upload", headers=headers, data=payload)
        self.assertEqual(first.status_code, 200)

        replay = self.client.post("/api/recordings/upload", headers=headers, data=payload)
        self.assertEqual(replay.status_code, 401)
        self.assertEqual(replay.get_json()["error"], "device_authentication_required")

        mismatch = self.client.post(
            "/api/recordings/upload",
            headers=self._recording_headers(
                payload, recording_id="clip-002", nonce="uploadnonce-000003"),
            data=b"different-bytes")
        self.assertEqual(mismatch.status_code, 400)
        self.assertIn("verification failed", mismatch.get_json()["error"])

    def test_login_issues_token(self):
        resp = self.client.post(
            "/api/auth/login",
            json={"username": "admin", "password": "admin-pass"},
        )
        self.assertEqual(resp.status_code, 200)
        body = resp.get_json()
        self.assertTrue(body["success"])
        self.assertIn("token", body)
        self.assertEqual(body["user"]["role"], ROLE_ADMIN)

    def test_viewer_cannot_send_command(self):
        resp = self.client.post(
            "/api/devices/rk3568-01/commands",
            headers=self._auth("viewer"),
            json={"cmd_type": "collect_diagnostics", "payload": {}},
        )
        self.assertEqual(resp.status_code, 403)
        self.assertFalse(self.sent_commands)

    def test_operator_can_send_safe_signed_command(self):
        resp = self.client.post(
            "/api/devices/rk3568-01/commands",
            headers=self._auth("operator"),
            json={"cmd_type": "collect_diagnostics", "payload": {}},
        )
        self.assertEqual(resp.status_code, 200)
        self.assertEqual(len(self.sent_commands), 1)
        command = self.sent_commands[0]
        self.assertEqual(command["device_id"], "rk3568-01")
        self.assertEqual(command["actor"], "operator")
        self.assertIn("nonce", command)
        self.assertIn("expires_at", command)
        self.assertEqual(command["signature"], server.security.sign_command(command))

    def test_operator_cannot_send_high_risk_command(self):
        resp = self.client.post(
            "/api/devices/rk3568-01/commands",
            headers=self._auth("operator"),
            json={"cmd_type": "restart_service", "payload": {"reason": "maintenance"}},
        )
        self.assertEqual(resp.status_code, 403)
        self.assertFalse(self.sent_commands)

    def test_admin_high_risk_requires_confirmation_and_reason(self):
        resp = self.client.post(
            "/api/devices/rk3568-01/commands",
            headers=self._auth("admin"),
            json={"cmd_type": "restart_service", "payload": {}},
        )
        self.assertEqual(resp.status_code, 409)
        self.assertFalse(self.sent_commands)

        resp = self.client.post(
            "/api/devices/rk3568-01/commands",
            headers=self._auth(
                "admin",
                {"X-Confirm-Command": "restart_service:rk3568-01"},
            ),
            json={
                "cmd_type": "restart_service",
                "payload": {"reason": "scheduled maintenance"},
            },
        )
        self.assertEqual(resp.status_code, 200)
        self.assertEqual(len(self.sent_commands), 1)

        audit_events = [
            json.loads(line)["event"]
            for line in (self.log_dir / "audit.jsonl").read_text(encoding="utf-8").splitlines()
        ]
        self.assertIn("command_confirmation_rejected", audit_events)
        self.assertIn("command_sent", audit_events)

    def test_idempotency_key_returns_existing_command(self):
        headers = self._auth(
            "operator",
            {"Idempotency-Key": "diag-20260731-001"},
        )
        first = self.client.post(
            "/api/devices/rk3568-01/commands",
            headers=headers,
            json={"cmd_type": "collect_diagnostics", "payload": {}},
        )
        second = self.client.post(
            "/api/devices/rk3568-01/commands",
            headers=headers,
            json={"cmd_type": "collect_diagnostics", "payload": {}},
        )

        self.assertEqual(first.status_code, 200)
        self.assertEqual(second.status_code, 200)
        self.assertEqual(first.get_json()["cmd_id"], second.get_json()["cmd_id"])
        self.assertTrue(second.get_json()["idempotent_replay"])
        self.assertEqual(len(self.sent_commands), 1)

    def test_command_progress_is_bounded_and_persisted(self):
        server.data_store.add_command({
            "cmd_id": "cmd-progress", "device_id": "rk3568-01",
            "cmd_type": "app_upgrade", "status": "sent",
        })
        self.assertTrue(server.data_store.update_command_progress(
            "cmd-progress", {"percent": 140, "status": "health gate"}))
        command = server.data_store.get_commands("rk3568-01", 1)[0]
        self.assertEqual(command["progress"]["percent"], 100)
        self.assertEqual(command["progress"]["status"], "health gate")

    def test_command_dispatch_failure_is_not_reported_as_sent(self):
        server.data_store.add_command({
            "cmd_id": "cmd-dispatch-failed", "device_id": "rk3568-01",
            "cmd_type": "get_status", "status": "dispatching",
        })
        self.assertTrue(server.data_store.update_command_dispatch(
            "cmd-dispatch-failed", "send_failed", "Publish failed: 4"))
        command = server.data_store.get_commands("rk3568-01", 1)[0]
        self.assertEqual(command["status"], "send_failed")
        self.assertEqual(command["error"], "Publish failed: 4")

    def test_persisted_command_redacts_artifact_and_content(self):
        command = server.sanitize_command_for_storage({
            "cmd_id": "cmd-secret", "signature": "command-signature",
            "nonce": "command-nonce", "payload": {
                "reason": "scheduled release", "content": "secret config",
                "labels_text": "sensitive labels", "artifact": {
                    "url": "https://example.invalid/package?token=secret",
                    "signature": "package-signature", "sha256": "a" * 64,
                    "size": 10, "manifest": {
                        "filename": "release.tar.gz", "version": "1.2.3",
                        "target_platform": "rk3568-aarch64",
                    },
                },
            },
        })
        serialized = json.dumps(command)
        self.assertNotIn("secret config", serialized)
        self.assertNotIn("token=secret", serialized)
        self.assertNotIn("package-signature", serialized)
        self.assertNotIn("command-signature", serialized)
        self.assertEqual(command["payload"]["artifact"]["version"], "1.2.3")

    def test_package_upload_rejects_traversal_filename(self):
        resp = self.client.post(
            "/api/packages/models/..bad.rknn",
            headers=self._auth("admin"),
            data=b"bad",
        )
        self.assertEqual(resp.status_code, 400)
        self.assertIn("invalid package filename", resp.get_json()["error"])

    def test_package_upload_is_immutable_and_stream_bounded(self):
        first = server.ota_manager.upload_package(
            "model", "person.rknn", b"first", {"version": "1.0.0"})
        self.assertIsNone(first[1])
        second = server.ota_manager.upload_package(
            "model", "person.rknn", b"second", {"version": "1.0.1"})
        self.assertEqual(second[1], "package filename already exists")

        package, error = server.ota_manager.upload_package_stream(
            "model", "oversized.rknn", io.BytesIO(b"12345"), 5,
            {"version": "1.0.0"}, max_bytes=4)
        self.assertIsNone(package)
        self.assertEqual(error, "package exceeds upload size limit")
        self.assertFalse((self.package_dir / "models" / "oversized.rknn").exists())

    def test_signed_package_download_token(self):
        upload = self.client.post(
            "/api/packages/models/person.rknn",
            headers=self._auth("admin"),
            data=b"model-bytes",
        )
        self.assertEqual(upload.status_code, 200)

        token_resp = self.client.post(
            "/api/packages/models/person.rknn/download-token",
            headers=self._auth("admin"),
        )
        self.assertEqual(token_resp.status_code, 200)
        url = token_resp.get_json()["url"]
        parsed = urlsplit(url)

        download = self.client.get(f"{parsed.path}?{parsed.query}")
        body = download.get_data()
        download.close()
        self.assertEqual(download.status_code, 200)
        self.assertEqual(body, b"model-bytes")

    def test_signed_app_package_is_embedded_in_upgrade_command(self):
        private_key = Path(self.tmp.name) / "ota-private.pem"
        subprocess.run([
            "openssl", "genpkey", "-algorithm", "RSA", "-pkeyopt",
            "rsa_keygen_bits:2048", "-out", str(private_key),
        ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
        server.ota_manager = server.OTAPackageManager(
            str(self.package_dir), str(private_key))
        upload = self.client.post(
            "/api/packages/apps/release-1.2.3.tar.gz",
            headers=self._auth("admin", {
                "X-Package-Version": "1.2.3",
                "X-Package-Format": "rk3568-app-v1",
            }),
            data=b"application-package",
        )
        self.assertEqual(upload.status_code, 200)
        package = upload.get_json()["package"]
        self.assertTrue(package["signed"])
        self.assertEqual(package["version"], "1.2.3")

        upgrade = self.client.post(
            "/api/devices/rk3568-01/commands",
            headers=self._auth("admin", {
                "X-Confirm-Command": "app_upgrade:rk3568-01",
                "Idempotency-Key": "app-upgrade-1.2.3",
            }),
            json={
                "cmd_type": "app_upgrade",
                "payload": {
                    "filename": "release-1.2.3.tar.gz",
                    "reason": "scheduled application rollout",
                },
                "timeout_ms": 3600000,
            },
        )
        self.assertEqual(upgrade.status_code, 200)
        artifact = self.sent_commands[-1]["payload"]["artifact"]
        self.assertEqual(artifact["manifest"]["version"], "1.2.3")
        self.assertEqual(artifact["sha256"], package["sha256"])
        self.assertTrue(artifact["signature"])
        self.assertIn("download_token=", artifact["url"])

    def test_telemetry_history_is_bounded_and_queryable(self):
        server.CONFIG["telemetry_history_points"] = 60
        for index in range(75):
            server.data_store.update_device_status("rk3568-01", "online", {
                "telemetry": {
                    "reported_at_ms": int(time.time() * 1000),
                    "cpu_usage_percent": index,
                    "source": "edge_agent",
                }
            })
        response = self.client.get(
            "/api/devices/rk3568-01/telemetry?window=900&limit=100",
            headers=self._auth("viewer"),
        )
        self.assertEqual(response.status_code, 200)
        points = response.get_json()["points"]
        self.assertEqual(len(points), 60)
        self.assertEqual(points[-1]["cpu_usage_percent"], 74)


if __name__ == "__main__":
    unittest.main()
