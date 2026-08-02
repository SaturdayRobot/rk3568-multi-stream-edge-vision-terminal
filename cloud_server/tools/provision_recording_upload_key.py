#!/usr/bin/env python3
"""Provision a per-device HMAC key without printing its value."""

import argparse
import json
import os
import secrets
import tempfile
from pathlib import Path


def atomic_write(path: Path, content: str, mode: int) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    descriptor, temporary = tempfile.mkstemp(prefix=f'.{path.name}.', dir=path.parent)
    try:
        with os.fdopen(descriptor, 'w', encoding='utf-8') as output:
            output.write(content)
            output.flush()
            os.fsync(output.fileno())
        os.chmod(temporary, mode)
        os.replace(temporary, path)
        os.chmod(path, mode)
    except Exception:
        try:
            os.unlink(temporary)
        except FileNotFoundError:
            pass
        raise


def load_keys(path: Path) -> dict:
    try:
        with path.open('r', encoding='utf-8') as source:
            payload = json.load(source)
    except FileNotFoundError:
        return {'devices': {}}
    if not isinstance(payload, dict) or not isinstance(payload.get('devices', {}), dict):
        raise SystemExit(f'invalid key store: {path}')
    return payload


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument('--device-id', required=True)
    parser.add_argument('--keys-file', type=Path,
                        default=Path(__file__).resolve().parents[1] / 'data/device_upload_keys.json')
    parser.add_argument('--credential-output', type=Path, required=True)
    parser.add_argument('--rotate', action='store_true')
    args = parser.parse_args()

    if not args.device_id.replace('_', '').replace('-', '').isalnum():
        raise SystemExit('invalid device id')

    payload = load_keys(args.keys_file)
    devices = payload['devices']
    existing = devices.get(args.device_id)
    if existing and not args.rotate:
        secret = str(existing.get('secret', ''))
        if len(secret) < 32:
            raise SystemExit('existing device key is invalid; use --rotate')
        action = 'reused'
    else:
        secret = secrets.token_urlsafe(48)
        devices[args.device_id] = {'secret': secret, 'enabled': True}
        action = 'created' if not existing else 'rotated'

    atomic_write(args.keys_file, json.dumps(payload, indent=2, sort_keys=True) + '\n', 0o600)
    atomic_write(args.credential_output, secret + '\n', 0o600)
    print(f'{action} recording-upload credential for {args.device_id}')
    print(f'key store: {args.keys_file}')
    print(f'board credential file: {args.credential_output}')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
