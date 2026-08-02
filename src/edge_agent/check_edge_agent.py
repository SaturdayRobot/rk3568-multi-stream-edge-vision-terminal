#!/usr/bin/env python3

import base64
import hashlib
import hmac
import io
import json
import subprocess
import tarfile
import tempfile
import time
import unittest
from unittest import mock
from pathlib import Path
from types import SimpleNamespace

from edge_agent.edge_agent import (
    AuditLog,
    CommandVerifier,
    OTAInstaller,
    canonical_json,
)


class EdgeAgentSecurityTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.key = b"edge-agent-test-command-key-0123456789abcdef"
        self.key_path = self.root / "command.key"
        self.key_path.write_bytes(self.key)
        self.config = SimpleNamespace(
            device_id="rk3568-test-01",
            signing_key=lambda: self.key,
            replay_state_file=str(self.root / "replay.json"),
            allowed_clock_skew_ms=300000,
            max_replay_records=100,
        )

    def tearDown(self):
        self.temp.cleanup()

    def command(self, **changes):
        current = int(time.time() * 1000)
        command = {
            "cmd_id": "cmd_test_001",
            "device_id": self.config.device_id,
            "cmd_type": "get_status",
            "issued_at": current,
            "expires_at": current + 60000,
            "nonce": "nonce-test-001",
            "payload": {},
        }
        command.update(changes)
        unsigned = {key: value for key, value in command.items() if key != "signature"}
        command["signature"] = hmac.new(
            self.key, canonical_json(unsigned).encode("utf-8"), hashlib.sha256
        ).hexdigest()
        return command

    def test_accepts_valid_command_and_rejects_replay(self):
        verifier = CommandVerifier(self.config)
        command = self.command()
        self.assertEqual(verifier.verify_and_record(command)["cmd_id"], "cmd_test_001")
        with self.assertRaisesRegex(ValueError, "duplicate"):
            verifier.verify_and_record(command)

        verifier_after_restart = CommandVerifier(self.config)
        with self.assertRaisesRegex(ValueError, "duplicate"):
            verifier_after_restart.verify_and_record(command)

    def test_rejects_wrong_device_expired_and_bad_signature(self):
        verifier = CommandVerifier(self.config)
        with self.assertRaisesRegex(ValueError, "another device"):
            verifier.verify_and_record(self.command(device_id="rk3568-other"))
        with self.assertRaisesRegex(ValueError, "expired"):
            verifier.verify_and_record(self.command(
                cmd_id="cmd_expired", nonce="nonce-expired",
                issued_at=1, expires_at=2))
        bad = self.command(cmd_id="cmd_bad", nonce="nonce-bad")
        bad["signature"] = "0" * 64
        with self.assertRaisesRegex(ValueError, "signature"):
            verifier.verify_and_record(bad)


class OTAVerificationTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.private_key = self.root / "ota-private.pem"
        self.public_key = self.root / "ota-public.pem"
        subprocess.run([
            "openssl", "genpkey", "-algorithm", "RSA", "-pkeyopt",
            "rsa_keygen_bits:2048", "-out", str(self.private_key),
        ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
        subprocess.run([
            "openssl", "pkey", "-in", str(self.private_key), "-pubout",
            "-out", str(self.public_key),
        ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
        self.config = SimpleNamespace(
            ota_root=self.root / "ota",
            app_path=self.root / "app",
            package_public_key=str(self.public_key),
            allow_http=True,
            trusted_download_hosts={"127.0.0.1"},
            max_package_bytes=20 * 1024 * 1024,
            max_unpacked_bytes=40 * 1024 * 1024,
            max_unpack_files=100,
            health_attempts=1,
            health_interval_sec=1,
            health_timeout_sec=10,
            service_name="rk_video_ai.service",
            ota_state_file=self.root / "ota" / "state.json",
            persistent_directories=("data",),
            max_retained_releases=4,
        )
        self.audit = AuditLog(self.root / "audit.jsonl")
        self.installer = OTAInstaller(self.config, self.audit, lambda *_args: None)

    def tearDown(self):
        self.temp.cleanup()

    def _signed_artifact(self, package, manifest):
        manifest_path = self.root / "manifest.json"
        signature_path = self.root / "manifest.sig"
        manifest_path.write_text(canonical_json(manifest), encoding="utf-8")
        subprocess.run([
            "openssl", "dgst", "-sha256", "-sign", str(self.private_key),
            "-out", str(signature_path), str(manifest_path),
        ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
        return {
            "sha256": manifest["sha256"],
            "size": manifest["size"],
            "manifest": manifest,
            "signature": base64.b64encode(signature_path.read_bytes()).decode("ascii"),
        }

    def test_detached_signature_and_hash_are_required(self):
        package = self.root / "app.tar.gz"
        package.write_bytes(b"signed package bytes")
        manifest = {
            "type": "app",
            "filename": package.name,
            "size": package.stat().st_size,
            "sha256": hashlib.sha256(package.read_bytes()).hexdigest(),
            "version": "1.2.3",
            "target_platform": "rk3568-aarch64",
            "package_format": "rk3568-app-v1",
            "created_at": 1,
        }
        artifact = self._signed_artifact(package, manifest)
        self.assertEqual(self.installer._verify_manifest(artifact, package), manifest)

        package.write_bytes(b"tampered")
        with self.assertRaisesRegex(ValueError, "SHA256"):
            self.installer._verify_manifest(artifact, package)

    def test_archive_path_traversal_is_rejected(self):
        archive = self.root / "unsafe.tar.gz"
        with tarfile.open(archive, "w:gz") as bundle:
            member = tarfile.TarInfo("../escape")
            payload = b"bad"
            member.size = len(payload)
            bundle.addfile(member, io.BytesIO(payload))
        with self.assertRaisesRegex(ValueError, "unsafe entry"):
            self.installer._safe_extract(archive, self.root / "extract")

    def test_safe_relative_symlink_is_extracted(self):
        archive = self.root / "links.tar.gz"
        with tarfile.open(archive, "w:gz") as bundle:
            payload = b"library"
            library = tarfile.TarInfo("lib/libexample.so.1")
            library.size = len(payload)
            bundle.addfile(library, io.BytesIO(payload))
            link = tarfile.TarInfo("lib/libexample.so")
            link.type = tarfile.SYMTYPE
            link.linkname = "libexample.so.1"
            bundle.addfile(link)
        destination = self.root / "links"
        self.installer._safe_extract(archive, destination)
        self.assertEqual((destination / "lib/libexample.so").read_bytes(), b"library")

    def test_symbolic_link_escape_is_rejected(self):
        archive = self.root / "unsafe-link.tar.gz"
        with tarfile.open(archive, "w:gz") as bundle:
            link = tarfile.TarInfo("lib/libexample.so")
            link.type = tarfile.SYMTYPE
            link.linkname = "../../outside"
            bundle.addfile(link)
        with self.assertRaisesRegex(ValueError, "unsafe symbolic link"):
            self.installer._safe_extract(archive, self.root / "unsafe-links")

    def test_persistent_data_is_migrated_and_shared_with_candidate(self):
        current = self.root / "current-release"
        (current / "data").mkdir(parents=True)
        (current / "data" / "events.db").write_text("evidence", encoding="utf-8")
        self.installer._attach_persistent_storage(current, migrate_existing=True)

        candidate = self.root / "candidate-release"
        (candidate / "data").mkdir(parents=True)
        self.installer._attach_persistent_storage(candidate)

        self.assertTrue((current / "data").is_symlink())
        self.assertTrue((candidate / "data").is_symlink())
        self.assertEqual((candidate / "data" / "events.db").read_text(), "evidence")

    def test_release_retention_preserves_current_and_previous(self):
        releases = self.config.ota_root / "releases"
        candidates = []
        for index in range(6):
            release = releases / f"1.0.{index}"
            release.mkdir()
            candidates.append(release)
        self.installer._replace_link(self.installer.current_link, candidates[0])
        self.installer._replace_link(self.installer.previous_link, candidates[1])

        self.installer._cleanup_releases()

        remaining = {path.resolve() for path in releases.iterdir() if path.is_dir()}
        self.assertEqual(len(remaining), 4)
        self.assertIn(candidates[0].resolve(), remaining)
        self.assertIn(candidates[1].resolve(), remaining)

    def test_untrusted_download_host_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "not trusted"):
            self.installer._safe_url("http://192.0.2.1/package.tar.gz")

    def test_runtime_script_prefers_board_layout_and_supports_legacy_release(self):
        release = self.root / "release"
        legacy = release / "scripts" / "health_probe.sh"
        legacy.parent.mkdir(parents=True)
        legacy.write_text("#!/bin/sh\n", encoding="utf-8")
        self.assertEqual(
            self.installer._runtime_script(release, "health_probe.sh"), legacy)

        board = release / "scripts" / "board" / "health_probe.sh"
        board.parent.mkdir()
        board.write_text("#!/bin/sh\n", encoding="utf-8")
        self.assertEqual(
            self.installer._runtime_script(release, "health_probe.sh"), board)

    def test_health_gate_retries_until_probe_passes(self):
        probe = self.config.app_path / "scripts" / "board" / "health_probe.sh"
        probe.parent.mkdir(parents=True)
        probe.write_text("#!/bin/sh\n", encoding="utf-8")
        self.config.health_attempts = 3

        responses = [
            subprocess.CompletedProcess([str(probe)], 1, stdout="[FAIL] warming up"),
            subprocess.CompletedProcess([str(probe)], 0, stdout="[OK] healthy"),
        ]
        with mock.patch("edge_agent.edge_agent.subprocess.run", side_effect=responses) as run_mock, \
                mock.patch("edge_agent.edge_agent.time.sleep") as sleep_mock:
            result = self.installer._health_gate()

        self.assertEqual(result["attempts"], 2)
        self.assertEqual(run_mock.call_count, 2)
        sleep_mock.assert_called_once_with(self.config.health_interval_sec)

    def test_health_gate_reports_last_failed_attempt_after_retries(self):
        probe = self.config.app_path / "scripts" / "board" / "health_probe.sh"
        probe.parent.mkdir(parents=True)
        probe.write_text("#!/bin/sh\n", encoding="utf-8")
        self.config.health_attempts = 2

        responses = [
            subprocess.CompletedProcess([str(probe)], 1, stdout="[FAIL] app missing"),
            subprocess.CompletedProcess([str(probe)], 1, stdout="[FAIL] metrics missing"),
        ]
        with mock.patch("edge_agent.edge_agent.subprocess.run", side_effect=responses), \
                mock.patch("edge_agent.edge_agent.time.sleep"):
            with self.assertRaisesRegex(
                    ValueError,
                    r"health probe failed after 2 attempts: attempt 2: .*metrics missing"):
                self.installer._health_gate()

    def test_start_application_falls_back_when_systemd_does_not_activate(self):
        start_script = self.config.app_path / "scripts" / "board" / "start_all.sh"
        start_script.parent.mkdir(parents=True)
        start_script.write_text("#!/bin/sh\n", encoding="utf-8")

        responses = [
            subprocess.CompletedProcess(["systemctl", "cat"], 0),
            subprocess.CompletedProcess(["systemctl", "start"], 0),
            subprocess.CompletedProcess(["systemctl", "is-active"], 3),
            subprocess.CompletedProcess([str(start_script), "start"], 0),
        ]
        with mock.patch("edge_agent.edge_agent.subprocess.run", side_effect=responses) as run_mock:
            self.installer._start_application()

        self.assertEqual(run_mock.call_args_list[-1].args[0], [str(start_script), "start"])


if __name__ == "__main__":
    unittest.main()
