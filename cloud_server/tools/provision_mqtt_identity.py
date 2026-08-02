#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Provision MQTT TLS and per-device identities for RK3568 remote ops.

The tool writes secrets only to the requested output directory and never prints
passwords or private-key material to stdout.
"""

import argparse
import json
import os
import secrets
import shutil
import subprocess
import sys
from pathlib import Path


SERVER_DIR = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SERVER_DIR))

from mqtt_security import (  # noqa: E402
    host_san_entries,
    render_acl,
    render_device_sensors_fragment,
    render_mosquitto_config,
    sha256_file,
    validate_device_id,
    validate_topic_prefix,
    validate_username,
)


def run_checked(cmd):
    subprocess.run(
        cmd,
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
    )


def write_text(path: Path, content: str, mode: int):
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    with tmp.open("w", encoding="utf-8") as f:
        f.write(content)
    os.chmod(tmp, mode)
    os.replace(tmp, path)


def write_json(path: Path, data: dict, mode: int):
    write_text(path, json.dumps(data, indent=2, ensure_ascii=False) + "\n", mode)


def ensure_tool(name: str):
    path = shutil.which(name)
    if not path:
        raise RuntimeError(f"required tool not found: {name}")
    return path


def generate_certificates(out_dir: Path, server_name: str, days: int, overwrite: bool):
    openssl = ensure_tool("openssl")
    tls_dir = out_dir / "tls"
    tls_dir.mkdir(parents=True, exist_ok=True)

    ca_key = tls_dir / "ca.key"
    ca_crt = tls_dir / "ca.crt"
    server_key = tls_dir / "server.key"
    server_csr = tls_dir / "server.csr"
    server_crt = tls_dir / "server.crt"
    server_ext = tls_dir / "server.ext"
    protected = [ca_key, ca_crt, server_key, server_crt]
    if not overwrite and any(p.exists() for p in protected):
        raise RuntimeError("TLS files already exist; pass --overwrite to replace them")

    san = ",".join(host_san_entries(server_name))
    write_text(server_ext, f"subjectAltName={san}\nextendedKeyUsage=serverAuth\n", 0o644)

    run_checked([openssl, "genrsa", "-out", str(ca_key), "4096"])
    os.chmod(ca_key, 0o600)
    run_checked([
        openssl, "req", "-x509", "-new", "-nodes",
        "-key", str(ca_key),
        "-sha256",
        "-days", str(days),
        "-subj", "/CN=RK3568 Remote Ops CA",
        "-out", str(ca_crt),
    ])
    os.chmod(ca_crt, 0o644)

    run_checked([openssl, "genrsa", "-out", str(server_key), "2048"])
    os.chmod(server_key, 0o600)
    run_checked([
        openssl, "req", "-new",
        "-key", str(server_key),
        "-subj", f"/CN={server_name}",
        "-out", str(server_csr),
    ])
    run_checked([
        openssl, "x509", "-req",
        "-in", str(server_csr),
        "-CA", str(ca_crt),
        "-CAkey", str(ca_key),
        "-CAcreateserial",
        "-out", str(server_crt),
        "-days", str(days),
        "-sha256",
        "-extfile", str(server_ext),
    ])
    os.chmod(server_crt, 0o644)
    return {
        "ca_crt": ca_crt,
        "server_crt": server_crt,
        "server_key": server_key,
    }


def generate_ota_signing_keys(out_dir: Path, overwrite: bool):
    openssl = ensure_tool("openssl")
    ota_dir = out_dir / "ota"
    ota_dir.mkdir(parents=True, exist_ok=True)
    private_key = ota_dir / "ota_signing_private.pem"
    public_key = ota_dir / "ota_signing_public.pem"
    if not overwrite and (private_key.exists() or public_key.exists()):
        raise RuntimeError("OTA signing keys already exist; pass --overwrite to replace them")
    run_checked([
        openssl, "genpkey", "-algorithm", "RSA", "-pkeyopt",
        "rsa_keygen_bits:3072", "-out", str(private_key),
    ])
    os.chmod(private_key, 0o600)
    run_checked([
        openssl, "pkey", "-in", str(private_key), "-pubout", "-out", str(public_key),
    ])
    os.chmod(public_key, 0o644)
    return private_key, public_key


def create_password_file(out_dir: Path, cloud_username: str, device_ids, overwrite: bool):
    mosquitto_passwd = ensure_tool("mosquitto_passwd")
    password_file = out_dir / "mosquitto" / "passwd"
    password_file.parent.mkdir(parents=True, exist_ok=True)
    if password_file.exists() and not overwrite:
        raise RuntimeError("password file already exists; pass --overwrite to replace it")

    cloud_password = secrets.token_urlsafe(36)
    command_signing_key = secrets.token_urlsafe(48)
    device_passwords = {device_id: secrets.token_urlsafe(36) for device_id in device_ids}

    run_checked([
        mosquitto_passwd, "-c", "-b",
        str(password_file), cloud_username, cloud_password,
    ])
    for device_id, password in device_passwords.items():
        run_checked([mosquitto_passwd, "-b", str(password_file), device_id, password])
    os.chmod(password_file, 0o600)
    return password_file, cloud_password, command_signing_key, device_passwords


def provision(args):
    topic_prefix = validate_topic_prefix(args.topic_prefix)
    cloud_username = validate_username(args.cloud_username)
    device_ids = [validate_device_id(device_id) for device_id in args.device_id]
    if len(device_ids) != len(set(device_ids)):
        raise RuntimeError("duplicate device_id values are not allowed")

    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    certs = generate_certificates(out_dir, args.server_name, args.cert_days, args.overwrite)
    ota_private_key, ota_public_key = generate_ota_signing_keys(out_dir, args.overwrite)
    password_file, cloud_password, command_signing_key, device_passwords = create_password_file(
        out_dir, cloud_username, device_ids, args.overwrite)

    install_prefix = args.install_prefix.rstrip("/")
    acl_path = out_dir / "mosquitto" / "acl"
    broker_conf = out_dir / "mosquitto" / "rk3568-remote-ops.conf"
    write_text(acl_path, render_acl(topic_prefix, cloud_username), 0o644)
    write_text(
        broker_conf,
        render_mosquitto_config(
            bind_address=args.bind_address,
            port=args.port,
            cafile=f"{install_prefix}/ca.crt",
            certfile=f"{install_prefix}/server.crt",
            keyfile=f"{install_prefix}/server.key",
            password_file=f"{install_prefix}/passwd",
            acl_file=f"{install_prefix}/acl",
            persistence_location=args.persistence_location,
        ),
        0o644,
    )

    credentials_dir = out_dir / "credentials"
    credentials_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(ota_public_key, credentials_dir / "ota_signing_public.pem")
    os.chmod(credentials_dir / "ota_signing_public.pem", 0o644)
    cloud_command_key = credentials_dir / "cloud_command_signing.key"
    write_text(cloud_command_key, command_signing_key + "\n", 0o600)
    write_text(
        credentials_dir / "cloud_controller.env",
        "\n".join([
            f"RK3568_MQTT_HOST={args.broker_host}",
            f"RK3568_MQTT_PORT={args.port}",
            f"RK3568_MQTT_USERNAME={cloud_username}",
            f"RK3568_MQTT_PASSWORD={cloud_password}",
            "RK3568_MQTT_TLS_ENABLE=1",
            f"RK3568_MQTT_CA_FILE={install_prefix}/ca.crt",
            "RK3568_MQTT_TLS_INSECURE=0",
            f"RK3568_CLOUD_COMMAND_SIGNING_KEY_FILE={cloud_command_key}",
            f"RK3568_OTA_SIGNING_PRIVATE_KEY={ota_private_key}",
            f"RK3568_CLOUD_PUBLIC_BASE_URL=https://{args.broker_host}",
            "",
        ]),
        0o600,
    )

    for device_id, password in device_passwords.items():
        write_text(
            credentials_dir / f"{device_id}.mqtt_password",
            password + "\n",
            0o600,
        )
        write_text(
            credentials_dir / f"{device_id}.command_signing.key",
            command_signing_key + "\n",
            0o600,
        )
        write_text(
            credentials_dir / f"{device_id}.sensors.ini.fragment",
            render_device_sensors_fragment(
                device_id=device_id,
                broker_host=args.broker_host,
                password=password,
                port=args.port,
                topic_prefix=topic_prefix,
                ca_file=args.device_ca_file,
                command_signing_key_file=args.device_command_signing_key_file,
                replay_state_file=args.device_replay_state_file,
                password_file=args.device_password_file,
                ota_public_key_file=args.device_ota_public_key_file,
            ),
            0o600,
        )
        write_json(
            credentials_dir / f"{device_id}.json",
            {
                "device_id": device_id,
                "mqtt_username": device_id,
                "mqtt_password": password,
                "broker_host": args.broker_host,
                "broker_port": args.port,
                "topic_prefix": topic_prefix,
                "ca_file": args.device_ca_file,
                "command_signing_key_file": args.device_command_signing_key_file,
                "replay_state_file": args.device_replay_state_file,
                "password_file": args.device_password_file,
                "ota_public_key_file": args.device_ota_public_key_file,
            },
            0o600,
        )

    manifest = {
        "schema": "rk3568.remote_ops.mqtt_provisioning.v1",
        "topic_prefix": topic_prefix,
        "cloud_username": cloud_username,
        "device_ids": device_ids,
        "broker_host": args.broker_host,
        "broker_port": args.port,
        "install_prefix": install_prefix,
        "command_signing": {
            "algorithm": "hmac-sha256",
            "cloud_env": str(credentials_dir / "cloud_controller.env"),
            "device_key_files": [
                str(credentials_dir / f"{device_id}.command_signing.key")
                for device_id in device_ids
            ],
        },
        "files": {
            "broker_conf": str(broker_conf),
            "acl": str(acl_path),
            "password_file": str(password_file),
            "ca_crt": str(certs["ca_crt"]),
            "server_crt": str(certs["server_crt"]),
            "server_key": str(certs["server_key"]),
            "ota_private_key": str(ota_private_key),
            "ota_public_key": str(ota_public_key),
        },
        "sha256": {
            "broker_conf": sha256_file(str(broker_conf)),
            "acl": sha256_file(str(acl_path)),
            "password_file": sha256_file(str(password_file)),
            "ca_crt": sha256_file(str(certs["ca_crt"])),
            "server_crt": sha256_file(str(certs["server_crt"])),
            "ota_public_key": sha256_file(str(ota_public_key)),
        },
    }
    write_json(out_dir / "manifest.json", manifest, 0o644)
    return manifest


def parse_args(argv):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--device-id", action="append", required=True,
                        help="device_id to provision; repeat for multiple devices")
    parser.add_argument("--broker-host", required=True,
                        help="DNS name or IP that devices use to reach the broker")
    parser.add_argument("--server-name", default=None,
                        help="certificate CN/SAN name; defaults to --broker-host")
    parser.add_argument("--out-dir", default=str(SERVER_DIR / "data/mqtt_provisioning"),
                        help="output directory for generated provisioning artifacts")
    parser.add_argument("--topic-prefix", default="devices")
    parser.add_argument("--cloud-username", default="cloud_controller")
    parser.add_argument("--port", type=int, default=8883)
    parser.add_argument("--bind-address", default="0.0.0.0")
    parser.add_argument("--install-prefix", default="/etc/mosquitto/rk3568")
    parser.add_argument("--device-ca-file", default="/etc/rk3568/remote/ca.crt")
    parser.add_argument("--device-command-signing-key-file",
                        default="/etc/rk3568/remote/command_signing.key")
    parser.add_argument("--device-replay-state-file",
                        default="/userdata/rk3568_edge_agent/state/replay.json")
    parser.add_argument("--device-password-file",
                        default="/userdata/rk3568_edge_agent/credentials/mqtt_password")
    parser.add_argument("--device-ota-public-key-file",
                        default="/userdata/rk3568_edge_agent/credentials/ota_signing_public.pem")
    parser.add_argument("--persistence-location", default="/var/lib/mosquitto/rk3568/")
    parser.add_argument("--cert-days", type=int, default=825)
    parser.add_argument("--overwrite", action="store_true")
    args = parser.parse_args(argv)
    if args.server_name is None:
        args.server_name = args.broker_host
    return args


def main(argv=None):
    args = parse_args(argv or sys.argv[1:])
    try:
        manifest = provision(args)
    except Exception as exc:
        print(f"provisioning failed: {exc}", file=sys.stderr)
        return 1
    print(json.dumps({
        "success": True,
        "manifest": manifest["files"],
        "device_count": len(manifest["device_ids"]),
    }, indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
