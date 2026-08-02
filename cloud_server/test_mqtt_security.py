#!/usr/bin/env python3
# -*- coding: utf-8 -*-

import importlib
import json
import shutil
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
from types import SimpleNamespace


SERVER_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SERVER_DIR))
sys.path.insert(0, str(SERVER_DIR / "tools"))

from mqtt_security import (  # noqa: E402
    MqttSecurityError,
    render_acl,
    render_mosquitto_config,
    validate_device_id,
    validate_topic_prefix,
)

provision_tool = importlib.import_module("provision_mqtt_identity")


class MqttSecurityRenderingTest(unittest.TestCase):
    def test_production_config_has_tls_and_no_anonymous_listener(self):
        conf = render_mosquitto_config(port=8883)
        self.assertIn("listener 8883 0.0.0.0", conf)
        self.assertIn("allow_anonymous false", conf)
        self.assertIn("cafile /etc/mosquitto/rk3568/ca.crt", conf)
        self.assertNotIn("allow_anonymous true", conf)
        self.assertNotIn("listener 1883 0.0.0.0", conf)

    def test_acl_uses_username_scoped_device_patterns(self):
        acl = render_acl("devices", "cloud_controller")
        self.assertIn("user cloud_controller", acl)
        self.assertIn("topic write devices/+/command", acl)
        self.assertIn("pattern read devices/%u/command", acl)
        self.assertIn("pattern write devices/%u/status", acl)
        self.assertNotIn("pattern readwrite devices/#", acl)

    def test_invalid_ids_and_prefixes_fail_closed(self):
        for bad in ["", "../x", "rk/01", "rk+01", "rk#01"]:
            with self.subTest(device_id=bad):
                with self.assertRaises(MqttSecurityError):
                    validate_device_id(bad)
        for bad in ["", "../devices", "devices/#", "devices/+/x"]:
            with self.subTest(prefix=bad):
                with self.assertRaises(MqttSecurityError):
                    validate_topic_prefix(bad)


class MqttProvisioningTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()

    def tearDown(self):
        self.tmp.cleanup()

    @unittest.skipUnless(
        shutil.which("openssl") and shutil.which("mosquitto_passwd"),
        "openssl and mosquitto_passwd are required",
    )
    def test_provisioning_outputs_secure_files(self):
        out_dir = Path(self.tmp.name) / "mqtt"
        args = SimpleNamespace(
            device_id=["rk3568_node_001", "rk3568_node_002"],
            broker_host="127.0.0.1",
            server_name="127.0.0.1",
            out_dir=str(out_dir),
            topic_prefix="devices",
            cloud_username="cloud_controller",
            port=8883,
            bind_address="0.0.0.0",
            install_prefix="/etc/mosquitto/rk3568",
            device_ca_file="/etc/rk3568/remote/ca.crt",
            device_command_signing_key_file="/etc/rk3568/remote/command_signing.key",
            device_replay_state_file="/userdata/rk3568_inspection_terminal/credentials/command_replay_state.json",
            device_password_file="/userdata/rk3568_edge_agent/credentials/mqtt_password",
            device_ota_public_key_file="/userdata/rk3568_edge_agent/credentials/ota_signing_public.pem",
            persistence_location="/var/lib/mosquitto/rk3568/",
            cert_days=30,
            overwrite=False,
        )
        manifest = provision_tool.provision(args)

        broker_conf = Path(manifest["files"]["broker_conf"])
        acl = Path(manifest["files"]["acl"])
        password_file = Path(manifest["files"]["password_file"])
        device_fragment = out_dir / "credentials/rk3568_node_001.sensors.ini.fragment"
        signing_key = out_dir / "credentials/rk3568_node_001.command_signing.key"
        mqtt_password = out_dir / "credentials/rk3568_node_001.mqtt_password"
        ota_public_key = out_dir / "credentials/ota_signing_public.pem"
        cloud_env = out_dir / "credentials/cloud_controller.env"

        self.assertTrue(broker_conf.exists())
        self.assertTrue(acl.exists())
        self.assertTrue(password_file.exists())
        self.assertTrue(device_fragment.exists())
        self.assertTrue(signing_key.exists())
        self.assertTrue(mqtt_password.exists())
        self.assertTrue(ota_public_key.exists())
        self.assertEqual(oct(password_file.stat().st_mode & 0o777), "0o600")
        self.assertEqual(oct(device_fragment.stat().st_mode & 0o777), "0o600")
        self.assertEqual(oct(signing_key.stat().st_mode & 0o777), "0o600")

        conf_text = broker_conf.read_text(encoding="utf-8")
        acl_text = acl.read_text(encoding="utf-8")
        fragment_text = device_fragment.read_text(encoding="utf-8")
        cloud_env_text = cloud_env.read_text(encoding="utf-8")
        self.assertIn("allow_anonymous false", conf_text)
        self.assertNotIn("allow_anonymous true", conf_text)
        self.assertIn("pattern read devices/%u/command", acl_text)
        self.assertIn("username = rk3568_node_001", fragment_text)
        self.assertIn("tls_enable = true", fragment_text)
        self.assertIn("[remote_security]", fragment_text)
        self.assertIn("security_mode = production", fragment_text)
        self.assertIn("[ota]", fragment_text)
        self.assertIn("command_signing_key_file = /etc/rk3568/remote/command_signing.key", fragment_text)
        self.assertNotIn("password = ", fragment_text)
        self.assertIn("RK3568_CLOUD_COMMAND_SIGNING_KEY_FILE=", cloud_env_text)
        self.assertIn("RK3568_OTA_SIGNING_PRIVATE_KEY=", cloud_env_text)

    @unittest.skipUnless(
        shutil.which("openssl") and shutil.which("mosquitto_passwd"),
        "openssl and mosquitto_passwd are required",
    )
    def test_cli_output_does_not_print_credentials(self):
        out_dir = Path(self.tmp.name) / "cli"
        stdout = StringIO()
        argv = [
            "--device-id", "rk3568_node_003",
            "--broker-host", "127.0.0.1",
            "--out-dir", str(out_dir),
        ]
        with redirect_stdout(stdout):
            rc = provision_tool.main(argv)
        self.assertEqual(rc, 0)
        text = stdout.getvalue()
        credential = out_dir / "credentials/rk3568_node_003.json"
        secret = json.loads(credential.read_text(encoding="utf-8"))["mqtt_password"]
        signing_secret = (out_dir / "credentials/rk3568_node_003.command_signing.key").read_text(
            encoding="utf-8").strip()
        self.assertIn('"success": true', text)
        self.assertNotIn("mqtt_password", text)
        self.assertNotIn("RK3568_MQTT_PASSWORD", text)
        self.assertNotIn("RK3568_CLOUD_COMMAND_SIGNING_KEY", text)
        self.assertNotIn(secret, text)
        self.assertNotIn(signing_secret, text)


if __name__ == "__main__":
    unittest.main()
