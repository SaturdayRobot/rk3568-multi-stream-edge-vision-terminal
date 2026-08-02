#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
RK3568 边缘终端远程 OTA 管理平台 - 统一服务器
整合: MQTT Broker + OTA云端服务 + Web管理界面
"""

import os
import sys
import time
import json
import uuid
import hashlib
import hmac
import logging
import argparse
import io
import threading
import signal
import secrets
import ssl
import base64
import subprocess
import re
import tempfile
from datetime import datetime
from flask import Flask, request, jsonify, render_template, send_from_directory, g

from security import (
    HIGH_RISK_COMMANDS,
    SAFE_COMMANDS,
    ROLE_ADMIN,
    SecurityService,
    sanitize_package_name,
)

# MQTT Broker (使用 mosquitto 库或内置简单实现)
try:
    import paho.mqtt.client as mqtt
    from paho.mqtt.enums import CallbackAPIVersion
    HAS_MOSQUITTO = True
except ImportError:
    HAS_MOSQUITTO = False

# =============================================================================
# 配置
# =============================================================================
SERVER_DIR = os.path.dirname(os.path.abspath(__file__))
CONFIG = {
    'mqtt_broker': '127.0.0.1',
    'mqtt_port': 1883,
    'mqtt_username': '',
    'mqtt_password': '',
    'mqtt_client_id': 'cloud_controller',
    'mqtt_keepalive': 60,
    'mqtt_tls_enable': False,
    'mqtt_ca_file': '',
    'mqtt_cert_file': '',
    'mqtt_key_file': '',
    'mqtt_tls_insecure': False,
    'device_topic_prefix': 'devices',
    'ota_package_dir': os.path.join(SERVER_DIR, 'data/packages'),
    'ota_signing_private_key': '',
    'ota_max_package_bytes': 500 * 1024 * 1024,
    'public_base_url': '',
    'telemetry_history_dir': os.path.join(SERVER_DIR, 'data/telemetry'),
    'telemetry_history_points': 1800,
    'telemetry_history_max_bytes': 32 * 1024 * 1024,
    'device_db_file': os.path.join(SERVER_DIR, 'data/devices.json'),
    'command_history_file': os.path.join(SERVER_DIR, 'data/commands.json'),
    'recordings_dir': os.path.join(SERVER_DIR, 'data/recordings'),
    'recording_max_upload_bytes': 500 * 1024 * 1024,
    'recordings_max_size_gb': 50,
    'recordings_max_per_device': 500,
    'listen_host': '0.0.0.0',
    'listen_port': 5000,
    'log_file': os.path.join(SERVER_DIR, 'logs/server.log'),
    'log_level': 'INFO',
}


def _env_bool(name, default=False):
    value = os.getenv(name)
    if value is None:
        return default
    return value.strip().lower() in {'1', 'true', 'yes', 'on'}


def _env_int(name, default):
    value = os.getenv(name)
    if value is None or value == '':
        return default
    try:
        return int(value)
    except ValueError:
        return default


def load_runtime_config_from_env():
    CONFIG['mqtt_broker'] = os.getenv('RK3568_MQTT_HOST', CONFIG['mqtt_broker'])
    CONFIG['mqtt_port'] = _env_int('RK3568_MQTT_PORT', CONFIG['mqtt_port'])
    CONFIG['mqtt_username'] = os.getenv('RK3568_MQTT_USERNAME', CONFIG['mqtt_username'])
    CONFIG['mqtt_password'] = os.getenv('RK3568_MQTT_PASSWORD', CONFIG['mqtt_password'])
    CONFIG['mqtt_client_id'] = os.getenv('RK3568_MQTT_CLIENT_ID', CONFIG['mqtt_client_id'])
    CONFIG['mqtt_keepalive'] = _env_int('RK3568_MQTT_KEEPALIVE', CONFIG['mqtt_keepalive'])
    CONFIG['mqtt_tls_enable'] = _env_bool('RK3568_MQTT_TLS_ENABLE', CONFIG['mqtt_tls_enable'])
    CONFIG['mqtt_ca_file'] = os.getenv('RK3568_MQTT_CA_FILE', CONFIG['mqtt_ca_file'])
    CONFIG['mqtt_cert_file'] = os.getenv('RK3568_MQTT_CERT_FILE', CONFIG['mqtt_cert_file'])
    CONFIG['mqtt_key_file'] = os.getenv('RK3568_MQTT_KEY_FILE', CONFIG['mqtt_key_file'])
    CONFIG['mqtt_tls_insecure'] = _env_bool('RK3568_MQTT_TLS_INSECURE', CONFIG['mqtt_tls_insecure'])
    CONFIG['device_topic_prefix'] = os.getenv(
        'RK3568_MQTT_TOPIC_PREFIX', CONFIG['device_topic_prefix'])
    CONFIG['ota_signing_private_key'] = os.getenv(
        'RK3568_OTA_SIGNING_PRIVATE_KEY', CONFIG['ota_signing_private_key'])
    CONFIG['ota_max_package_bytes'] = _env_int(
        'RK3568_OTA_MAX_PACKAGE_BYTES', CONFIG['ota_max_package_bytes'])
    CONFIG['public_base_url'] = os.getenv(
        'RK3568_CLOUD_PUBLIC_BASE_URL', CONFIG['public_base_url']).rstrip('/')
    CONFIG['telemetry_history_points'] = _env_int(
        'RK3568_TELEMETRY_HISTORY_POINTS', CONFIG['telemetry_history_points'])
    CONFIG['telemetry_history_max_bytes'] = _env_int(
        'RK3568_TELEMETRY_HISTORY_MAX_BYTES', CONFIG['telemetry_history_max_bytes'])
    CONFIG['recordings_max_size_gb'] = _env_int(
        'RK3568_RECORDINGS_MAX_SIZE_GB', CONFIG['recordings_max_size_gb'])
    CONFIG['recordings_max_per_device'] = _env_int(
        'RK3568_RECORDINGS_MAX_PER_DEVICE', CONFIG['recordings_max_per_device'])
    CONFIG['recording_max_upload_bytes'] = _env_int(
        'RK3568_RECORDING_MAX_UPLOAD_BYTES', CONFIG['recording_max_upload_bytes'])


load_runtime_config_from_env()

# =============================================================================
# 日志配置
# =============================================================================
def setup_logging(log_file, log_level):
    os.makedirs(os.path.dirname(log_file), exist_ok=True)
    logging.basicConfig(
        level=getattr(logging, log_level),
        format='%(asctime)s - %(levelname)s - %(message)s',
        handlers=[
            logging.FileHandler(log_file),
            logging.StreamHandler()
        ]
    )
    return logging.getLogger(__name__)

logger = setup_logging(CONFIG['log_file'], CONFIG['log_level'])

# =============================================================================
# Flask 应用
# =============================================================================
app = Flask(__name__,
            template_folder='./www',
            static_folder='./www/static')
app.config['MAX_CONTENT_LENGTH'] = max(
    CONFIG['ota_max_package_bytes'], CONFIG['recording_max_upload_bytes'])


def sanitize_command_for_storage(command):
    record = {key: value for key, value in dict(command).items()
              if key not in {'signature', 'nonce', 'payload'}}
    payload = command.get('payload') if isinstance(command.get('payload'), dict) else {}
    summary = {}
    for key in ('reason', 'ticket_id', 'filename', 'model_type', 'version',
                'apply_mode', 'priority'):
        if key in payload:
            summary[key] = payload[key]
    artifact = payload.get('artifact') if isinstance(payload.get('artifact'), dict) else {}
    manifest = artifact.get('manifest') if isinstance(artifact.get('manifest'), dict) else {}
    if artifact:
        summary['artifact'] = {
            'filename': manifest.get('filename', payload.get('filename', '')),
            'version': manifest.get('version', ''),
            'size': artifact.get('size', manifest.get('size', 0)),
            'sha256': artifact.get('sha256', manifest.get('sha256', '')),
            'target_platform': manifest.get('target_platform', ''),
            'signed': bool(artifact.get('signature')),
        }
    if payload.get('sha256'):
        summary['content_sha256'] = payload['sha256']
    record['payload'] = summary
    return record

# =============================================================================
# 数据存储
# =============================================================================
class DataStore:
    def __init__(self, db_file, telemetry_dir=None):
        self.db_file = db_file
        os.makedirs(os.path.dirname(db_file), exist_ok=True)
        self.telemetry_dir = telemetry_dir or os.path.join(os.path.dirname(db_file), 'telemetry')
        os.makedirs(self.telemetry_dir, exist_ok=True)
        self._lock = threading.Lock()
        self.data = self._load()
        self.data.setdefault('devices', {})
        self.data.setdefault('commands', [])
        self.data['commands'] = [
            sanitize_command_for_storage(command)
            for command in self.data['commands'] if isinstance(command, dict)
        ]
        self.telemetry_history = {}
        self._save()

    def _load(self):
        if os.path.exists(self.db_file):
            try:
                with open(self.db_file, 'r') as f:
                    return json.load(f)
            except:
                pass
        return {'devices': {}, 'commands': []}

    def _save(self):
        tmp_file = self.db_file + '.tmp'
        with open(tmp_file, 'w') as f:
            json.dump(self.data, f, indent=2, ensure_ascii=False)
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp_file, 0o600)
        os.replace(tmp_file, self.db_file)

    def get_devices(self):
        with self._lock:
            return list(self.data['devices'].values())

    def get_device(self, device_id):
        with self._lock:
            return self.data['devices'].get(device_id)

    def register_device(self, device_id, info):
        with self._lock:
            self.data['devices'][device_id] = {
                'device_id': device_id,
                'info': info,
                'status': 'offline',
                'last_seen': time.time(),
                'last_status': None,
                'last_telemetry': None,
                'created_at': time.time()
            }
            self._save()
            return self.data['devices'][device_id]

    def update_device_status(self, device_id, status, data=None):
        with self._lock:
            if device_id not in self.data['devices']:
                self.data['devices'][device_id] = {
                    'device_id': device_id,
                    'info': {},
                    'status': status,
                    'last_seen': time.time(),
                    'last_status': None,
                    'last_telemetry': None,
                    'created_at': time.time()
                }
            self.data['devices'][device_id]['status'] = status
            self.data['devices'][device_id]['last_seen'] = time.time()
            if data:
                if 'status' in data:
                    self.data['devices'][device_id]['last_status'] = data['status']
                if 'telemetry' in data:
                    self.data['devices'][device_id]['last_telemetry'] = data['telemetry']
                    self._record_telemetry_locked(device_id, data['telemetry'])
                source = data.get('status') or data.get('telemetry') or {}
                if isinstance(source, dict):
                    info = self.data['devices'][device_id].setdefault('info', {})
                    for key in ('site_id', 'fw_version', 'version', 'app_version'):
                        if source.get(key):
                            info[key] = source[key]
            self._save()

    def _record_telemetry_locked(self, device_id, telemetry):
        if not isinstance(telemetry, dict) or not re.fullmatch(r'[A-Za-z0-9._-]{1,80}', device_id):
            return
        point = dict(telemetry)
        point.setdefault('received_at_ms', int(time.time() * 1000))
        history = self.telemetry_history.setdefault(device_id, [])
        history.append(point)
        limit = max(60, min(int(CONFIG['telemetry_history_points']), 10000))
        if len(history) > limit:
            del history[:-limit]

        path = os.path.join(self.telemetry_dir, f'{device_id}.jsonl')
        max_bytes = max(1024 * 1024, int(CONFIG['telemetry_history_max_bytes']))
        try:
            if os.path.exists(path) and os.path.getsize(path) >= max_bytes:
                rotated = path + '.1'
                if os.path.exists(rotated):
                    os.remove(rotated)
                os.replace(path, rotated)
            with open(path, 'a', encoding='utf-8') as output:
                output.write(json.dumps(point, ensure_ascii=False, separators=(',', ':')) + '\n')
        except OSError as error:
            logger.warning('telemetry history append failed for %s: %s', device_id, error)

    def get_telemetry(self, device_id, since_ms=0, limit=450):
        with self._lock:
            history = list(self.telemetry_history.get(device_id, []))
        if not history:
            path = os.path.join(self.telemetry_dir, f'{device_id}.jsonl')
            try:
                with open(path, 'r', encoding='utf-8') as source:
                    lines = source.readlines()[-max(60, min(limit, 10000)):]
                history = []
                for line in lines:
                    try:
                        point = json.loads(line)
                        if isinstance(point, dict):
                            history.append(point)
                    except json.JSONDecodeError:
                        continue
            except OSError:
                history = []
        if since_ms > 0:
            history = [point for point in history if int(
                point.get('reported_at_ms') or point.get('received_at_ms') or 0) >= since_ms]
        limit = max(1, min(int(limit), 2000))
        if len(history) <= limit:
            return history
        step = len(history) / float(limit)
        return [history[min(int(index * step), len(history) - 1)] for index in range(limit)]

    def add_command(self, cmd):
        with self._lock:
            self.data['commands'].append(cmd)
            if len(self.data['commands']) > 5000:
                self.data['commands'] = self.data['commands'][-5000:]
            self._save()

    def get_commands(self, device_id=None, limit=500):
        with self._lock:
            cmds = self.data['commands']
            if device_id:
                cmds = [c for c in cmds if c.get('device_id') == device_id]
            return list(cmds[-limit:])

    def update_command_response(self, cmd_id, response):
        with self._lock:
            for cmd in reversed(self.data['commands']):
                if cmd.get('cmd_id') == cmd_id:
                    cmd['response'] = response
                    cmd['responded_at'] = time.time()
                    self._save()
                    return True
        return False

    def update_command_progress(self, cmd_id, progress):
        with self._lock:
            for cmd in reversed(self.data['commands']):
                if cmd.get('cmd_id') == cmd_id:
                    cmd['progress'] = {
                        'percent': max(0, min(100, int(progress.get('percent', 0)))),
                        'status': str(progress.get('status', ''))[:160],
                        'timestamp': progress.get('timestamp', int(time.time() * 1000)),
                    }
                    self._save()
                    return True
        return False

    def update_command_dispatch(self, cmd_id, status, error=''):
        """Persist the broker publish outcome separately from device execution."""
        with self._lock:
            for cmd in reversed(self.data['commands']):
                if cmd.get('cmd_id') == cmd_id:
                    cmd['status'] = str(status)[:40]
                    if error:
                        cmd['error'] = str(error)[:240]
                    elif 'error' in cmd:
                        cmd.pop('error', None)
                    self._save()
                    return True
        return False

    def find_idempotent_command(self, device_id, cmd_type, idempotency_key):
        if not idempotency_key:
            return None
        with self._lock:
            for cmd in reversed(self.data['commands']):
                if (cmd.get('device_id') == device_id and
                        cmd.get('cmd_type') == cmd_type and
                        cmd.get('idempotency_key') == idempotency_key):
                    return dict(cmd)
        return None

# =============================================================================
# 录制文件存储管理
# =============================================================================
class RecordingStore:
    """Stores authenticated recordings with atomic files and bounded retention."""

    ALLOWED_EXTENSIONS = {"mp4", "mkv", "webm"}
    DEVICE_RE = re.compile(r"^[A-Za-z0-9._-]{1,80}$")
    RECORDING_RE = re.compile(r"^[A-Za-z0-9._-]{1,80}$")
    FILENAME_RE = re.compile(r"^[A-Za-z0-9._-]{1,160}\.(?:mp4|mkv|webm)$")

    def __init__(self, recordings_dir, max_per_device=500, max_total_bytes=0):
        self.recordings_dir = recordings_dir
        self.max_per_device = max(1, int(max_per_device))
        self.max_total_bytes = max(0, int(max_total_bytes))
        self._lock = threading.RLock()
        os.makedirs(recordings_dir, exist_ok=True)

    def _device_dir(self, device_id):
        return os.path.join(self.recordings_dir, device_id)

    def _ensure_device_dir(self, device_id):
        path = self._device_dir(device_id)
        os.makedirs(path, exist_ok=True)
        return path

    def _index_path(self, device_id):
        return os.path.join(self._device_dir(device_id), '.index.json')

    def _load_index(self, device_id):
        index_path = self._index_path(device_id)
        if os.path.exists(index_path):
            try:
                with open(index_path, 'r', encoding='utf-8') as source:
                    data = json.load(source)
                if isinstance(data, dict) and isinstance(data.get('recordings'), list):
                    return data
            except (json.JSONDecodeError, OSError):
                pass
        return {'recordings': []}

    def _save_index(self, device_id, index):
        index_path = self._index_path(device_id)
        tmp_path = index_path + f'.tmp-{os.getpid()}-{uuid.uuid4().hex[:8]}'
        with open(tmp_path, 'w', encoding='utf-8') as output:
            json.dump(index, output, ensure_ascii=False, separators=(',', ':'))
            output.flush()
            os.fsync(output.fileno())
        os.replace(tmp_path, index_path)

    @classmethod
    def _safe_filename(cls, filename):
        return bool(cls.FILENAME_RE.fullmatch(str(filename or '')))

    @classmethod
    def _safe_metadata(cls, device_id, metadata):
        rec_id = str(metadata.get('id', '')).strip()
        filename = str(metadata.get('file_path', '')).strip()
        if not cls.DEVICE_RE.fullmatch(device_id):
            return None, None, 'invalid device id'
        if not cls.RECORDING_RE.fullmatch(rec_id):
            return None, None, 'invalid recording id'
        if not cls._safe_filename(filename):
            return None, None, 'invalid recording filename'
        return rec_id, filename.rsplit('.', 1)[1], None

    def _delete_files(self, dir_path, rec_info):
        filename = str(rec_info.get('file_path', ''))
        if not self._safe_filename(filename):
            return
        base = filename.rsplit('.', 1)[0]
        for suffix in (f".{filename.rsplit('.', 1)[1]}", '.meta.json'):
            path = os.path.join(dir_path, base + suffix)
            try:
                os.remove(path)
            except FileNotFoundError:
                pass
            except OSError:
                logger.warning("failed to remove recording artifact: %s", path)

    def _write_metadata(self, meta_path, data):
        temp_path = meta_path + f'.tmp-{os.getpid()}-{uuid.uuid4().hex[:8]}'
        with open(temp_path, 'w', encoding='utf-8') as output:
            json.dump(data, output, ensure_ascii=False, separators=(',', ':'))
            output.flush()
            os.fsync(output.fileno())
        os.replace(temp_path, meta_path)

    def _device_entries(self):
        for entry in os.listdir(self.recordings_dir):
            if self.DEVICE_RE.fullmatch(entry) and os.path.isdir(self._device_dir(entry)):
                yield entry

    def _enforce_total_limit(self):
        if self.max_total_bytes <= 0:
            return
        indexes = {}
        candidates = []
        total = 0
        for device_id in self._device_entries():
            index = self._load_index(device_id)
            indexes[device_id] = index
            device_dir = self._device_dir(device_id)
            for record in index['recordings']:
                filename = record.get('file_path', '')
                if not self._safe_filename(filename):
                    continue
                path = os.path.join(device_dir, filename)
                try:
                    size = os.path.getsize(path)
                except OSError:
                    size = 0
                total += size
                candidates.append((int(record.get('uploaded_at', 0)), device_id, record, size))

        changed = set()
        for _, device_id, record, size in sorted(candidates, key=lambda item: item[0]):
            if total <= self.max_total_bytes:
                break
            index = indexes[device_id]
            if record not in index['recordings']:
                continue
            index['recordings'].remove(record)
            self._delete_files(self._device_dir(device_id), record)
            total = max(0, total - size)
            changed.add(device_id)
        for device_id in changed:
            self._save_index(device_id, indexes[device_id])

    def list_recordings(self, device_id=None, limit=100, since_ms=0):
        with self._lock:
            devices = [device_id] if device_id and self.DEVICE_RE.fullmatch(device_id) else list(self._device_entries())
            results = []
            for dev_id in devices:
                for record in self._load_index(dev_id).get('recordings', []):
                    if int(record.get('uploaded_at', 0)) < since_ms:
                        continue
                    copy = dict(record)
                    copy['device_id'] = dev_id
                    results.append(copy)
            results.sort(key=lambda item: item.get('uploaded_at', 0), reverse=True)
            return results[:limit]

    def add_recording(self, device_id, metadata, file_stream, content_length,
                      expected_sha256, max_upload_bytes):
        rec_id, extension, error = self._safe_metadata(device_id, metadata)
        if error:
            return None, error
        if not re.fullmatch(r'[a-f0-9]{64}', str(expected_sha256 or '').lower()):
            return None, 'invalid content checksum'
        try:
            content_length = int(content_length)
            max_upload_bytes = int(max_upload_bytes)
        except (TypeError, ValueError):
            return None, 'invalid content length'
        if content_length <= 0 or content_length > max_upload_bytes:
            return None, 'recording exceeds upload size limit'
        if self.max_total_bytes and content_length > self.max_total_bytes:
            return None, 'recording exceeds total storage capacity'

        with self._lock:
            dir_path = self._ensure_device_dir(device_id)
            index = self._load_index(device_id)
            filename = f"{rec_id}.{extension}"
            filepath = os.path.join(dir_path, filename)
            meta_filepath = os.path.join(dir_path, f"{rec_id}.meta.json")
            existing = next((record for record in index['recordings']
                             if record.get('id') == rec_id), None)
            temp_path = filepath + f'.tmp-{os.getpid()}-{uuid.uuid4().hex[:8]}'
            total = 0
            digest = hashlib.sha256()
            try:
                with open(temp_path, 'xb') as output:
                    while True:
                        chunk = file_stream.read(1024 * 1024)
                        if not chunk:
                            break
                        total += len(chunk)
                        if total > content_length or total > max_upload_bytes:
                            raise ValueError('recording exceeds upload size limit')
                        digest.update(chunk)
                        output.write(chunk)
                    output.flush()
                    os.fsync(output.fileno())
            except (OSError, ValueError) as upload_error:
                try:
                    os.remove(temp_path)
                except OSError:
                    pass
                return None, str(upload_error)

            digest_hex = digest.hexdigest()
            if total != content_length or not hmac.compare_digest(digest_hex, expected_sha256.lower()):
                try:
                    os.remove(temp_path)
                except OSError:
                    pass
                return None, 'recording content verification failed'
            if existing:
                try:
                    os.remove(temp_path)
                except OSError:
                    pass
                if hmac.compare_digest(str(existing.get('sha256', '')).lower(), digest_hex):
                    replay = dict(existing)
                    replay['idempotent_replay'] = True
                    return replay, None
                return None, 'recording id already exists with different content'

            try:
                os.replace(temp_path, filepath)
                meta_data = {
                    'id': rec_id,
                    'device_id': device_id,
                    'file_path': filename,
                    'file_size_bytes': total,
                    'sha256': digest_hex,
                    'uploaded_at': int(time.time() * 1000),
                    'event_types': str(metadata.get('event_types', ''))[:256],
                    'start_real_ms': int(metadata.get('start_real_ms', 0)),
                    'end_real_ms': int(metadata.get('end_real_ms', 0)),
                    'trigger_real_ms': int(metadata.get('trigger_real_ms', 0)),
                    'camera_id': int(metadata.get('camera_id', -1)),
                    'duration_sec': max(0, int(metadata.get('duration_sec', 0))),
                }
                self._write_metadata(meta_filepath, meta_data)
            except (OSError, ValueError) as write_error:
                self._delete_files(dir_path, {'file_path': filename})
                return None, f'write failed: {write_error}'

            index['recordings'].insert(0, meta_data)
            while len(index['recordings']) > self.max_per_device:
                old_record = index['recordings'].pop()
                self._delete_files(dir_path, old_record)
            self._save_index(device_id, index)
            self._enforce_total_limit()
            return meta_data, None

    def get_recording(self, device_id, filename):
        if not self.DEVICE_RE.fullmatch(str(device_id or '')) or not self._safe_filename(filename):
            return None
        with self._lock:
            rec_id = filename.rsplit('.', 1)[0]
            meta_path = os.path.join(self._device_dir(device_id), f"{rec_id}.meta.json")
            try:
                with open(meta_path, 'r', encoding='utf-8') as source:
                    metadata = json.load(source)
                if metadata.get('file_path') != filename:
                    return None
                metadata['device_id'] = device_id
                return metadata
            except (json.JSONDecodeError, OSError):
                return None

    def get_recording_path(self, device_id, filename):
        if not self.DEVICE_RE.fullmatch(str(device_id or '')) or not self._safe_filename(filename):
            return None, 'file not found'
        with self._lock:
            filepath = os.path.join(self._device_dir(device_id), filename)
            if os.path.isfile(filepath):
                return filepath, None
        return None, 'file not found'

    def delete_recording(self, device_id, filename):
        if not self.DEVICE_RE.fullmatch(str(device_id or '')) or not self._safe_filename(filename):
            return False
        with self._lock:
            index = self._load_index(device_id)
            original_count = len(index['recordings'])
            index['recordings'] = [record for record in index['recordings']
                                   if record.get('file_path') != filename]
            if len(index['recordings']) == original_count:
                return False
            self._delete_files(self._device_dir(device_id), {'file_path': filename})
            self._save_index(device_id, index)
            return True

    def get_stats(self):
        with self._lock:
            total_size = 0
            total_count = 0
            device_stats = {}
            for device_id in self._device_entries():
                index = self._load_index(device_id)
                size = 0
                count = 0
                for record in index.get('recordings', []):
                    filename = record.get('file_path', '')
                    if not self._safe_filename(filename):
                        continue
                    try:
                        size += os.path.getsize(os.path.join(self._device_dir(device_id), filename))
                        count += 1
                    except OSError:
                        continue
                device_stats[device_id] = {'count': count, 'size_bytes': size}
                total_count += count
                total_size += size
            return {
                'total_count': total_count,
                'total_size_bytes': total_size,
                'max_total_bytes': self.max_total_bytes,
                'devices': device_stats,
            }

# =============================================================================
# MQTT 客户端
# =============================================================================
class MQTTClient:
    def __init__(self, broker, port, data_store):
        self.broker = broker
        self.port = port
        self.data_store = data_store
        self.client = None
        self.connected = False
        self._started = False  # 防止重复启动
        self.pending_commands = {}
        self._lock = threading.Lock()

    def start(self):
        if not HAS_MOSQUITTO:
            logger.warning("paho-mqtt not installed, MQTT features disabled")
            return

        client_id = f"{CONFIG['mqtt_client_id']}_{uuid.uuid4().hex[:8]}"
        self.client = mqtt.Client(
            callback_api_version=CallbackAPIVersion.VERSION2,
            client_id=client_id
        )
        self.client.on_connect = self._on_connect
        self.client.on_disconnect = self._on_disconnect
        self.client.on_message = self._on_message

        try:
            if CONFIG['mqtt_username']:
                self.client.username_pw_set(
                    CONFIG['mqtt_username'],
                    CONFIG['mqtt_password'] or None,
                )

            if CONFIG['mqtt_tls_enable']:
                if not CONFIG['mqtt_ca_file']:
                    logger.error("MQTT TLS enabled but RK3568_MQTT_CA_FILE is empty")
                    return
                self.client.tls_set(
                    ca_certs=CONFIG['mqtt_ca_file'],
                    certfile=CONFIG['mqtt_cert_file'] or None,
                    keyfile=CONFIG['mqtt_key_file'] or None,
                    cert_reqs=ssl.CERT_REQUIRED,
                )
                self.client.tls_insecure_set(CONFIG['mqtt_tls_insecure'])

            self.client.connect(self.broker, self.port, CONFIG['mqtt_keepalive'])
            self.client.loop_start()
            logger.info(f"MQTT client connected to {self.broker}:{self.port}")
        except Exception as e:
            logger.error(f"MQTT connection failed: {e}")

    def stop(self):
        if self.client:
            self.client.loop_stop()
            self.client.disconnect()

    def _on_connect(self, client, userdata, flags, rc, properties):
        if rc == 0:
            self.connected = True
            logger.info("MQTT connected")
            client.subscribe(f"{CONFIG['device_topic_prefix']}/+/status")
            client.subscribe(f"{CONFIG['device_topic_prefix']}/+/telemetry")
            client.subscribe(f"{CONFIG['device_topic_prefix']}/+/ota/result/+")
            client.subscribe(f"{CONFIG['device_topic_prefix']}/+/ota/progress/+")
            client.subscribe(f"{CONFIG['device_topic_prefix']}/+/command/response")
            client.subscribe("rk3568/+/status")
            client.subscribe("rk3568/+/video/status")
            client.subscribe("rk3568/+/data")
            client.subscribe("rk3568/+/metrics")
        else:
            logger.error(f"MQTT connect failed: {rc}")

    def _on_disconnect(self, client, userdata, disconnect_flags, reason_code, properties):
        self.connected = False

    def _on_message(self, client, userdata, message):
        try:
            topic = message.topic
            payload = message.payload.decode('utf-8')
            parts = topic.split('/')

            if len(parts) >= 3 and parts[0] == CONFIG['device_topic_prefix']:
                device_id = parts[1]
                msg_type = parts[2]

                if msg_type in ['status', 'telemetry']:
                    try:
                        data = json.loads(payload)
                        self.data_store.update_device_status(device_id, 'online', {msg_type: data})
                    except:
                        pass

                elif msg_type == 'ota' and len(parts) >= 5:
                    cmd_id = parts[4]
                    data = json.loads(payload)
                    if parts[3] == 'progress':
                        self.data_store.update_command_progress(cmd_id, data)
                        with self._lock:
                            if cmd_id in self.pending_commands:
                                self.pending_commands[cmd_id]['progress'] = data
                    elif parts[3] == 'result':
                        self.data_store.update_command_response(cmd_id, data)
                        with self._lock:
                            if cmd_id in self.pending_commands:
                                self.pending_commands[cmd_id]['result'] = data
                                self.pending_commands[cmd_id]['received_at'] = time.time()

                elif msg_type == 'command' and len(parts) >= 4:
                    if parts[3] == 'response':
                        try:
                            data = json.loads(payload)
                            self.data_store.update_command_response(data.get('cmd_id'), data)
                        except:
                            pass
                else:
                    self.data_store.update_device_status(device_id, 'online')
            elif len(parts) >= 3 and parts[0] == 'rk3568':
                self._handle_legacy_rk3568_message(parts, payload)
        except Exception as e:
            logger.error(f"MQTT message error: {e}")

    def _handle_legacy_rk3568_message(self, parts, payload):
        device_id = parts[1]
        msg_type = parts[2]
        try:
            data = json.loads(payload)
        except json.JSONDecodeError:
            data = {'raw': payload}
        if not isinstance(data, dict):
            data = {'value': data}

        online = data.get('online')
        status = 'offline' if online is False else 'online'
        data.setdefault('device_id', device_id)
        data['legacy_topic'] = '/'.join(parts)
        data['source'] = 'rk3568_telemetry'

        if msg_type == 'status':
            self.data_store.update_device_status(device_id, status, {'status': data})
        elif msg_type == 'metrics':
            self.data_store.update_device_status(device_id, 'online', {'telemetry': data})
        else:
            self.data_store.update_device_status(device_id, 'online')

    def send_command(self, device_id, cmd_type, payload=None, priority='normal', prepared=None):
        if not self.connected:
            return None, "MQTT not connected"

        if prepared is None:
            now_ms = int(time.time() * 1000)
            prepared = {
                'cmd_id': f"cmd_{uuid.uuid4().hex[:12]}",
                'device_id': device_id,
                'cmd_type': cmd_type,
                'priority': priority,
                'timestamp': now_ms,
                'issued_at': now_ms,
                'expires_at': now_ms + 300000,
                'nonce': uuid.uuid4().hex,
                'payload': payload or {}
            }

        command = sanitize_command_for_storage(prepared)
        command['status'] = 'dispatching'
        self.data_store.add_command(command)

        mqtt_msg = dict(prepared)

        topic = f"{CONFIG['device_topic_prefix']}/{device_id}/command"
        result = self.client.publish(topic, json.dumps(mqtt_msg, ensure_ascii=False), qos=1)

        if result.rc == mqtt.MQTT_ERR_SUCCESS:
            self.data_store.update_command_dispatch(prepared['cmd_id'], 'sent')
            with self._lock:
                self.pending_commands[prepared['cmd_id']] = command
            return prepared['cmd_id'], None
        else:
            self.data_store.update_command_dispatch(
                prepared['cmd_id'], 'send_failed', f'Publish failed: {result.rc}')
            return prepared['cmd_id'], f"Publish failed: {result.rc}"

    def wait_for_result(self, cmd_id, timeout=30):
        start = time.time()
        while time.time() - start < timeout:
            with self._lock:
                if cmd_id in self.pending_commands:
                    cmd = self.pending_commands[cmd_id]
                    if 'result' in cmd:
                        return cmd['result']
            time.sleep(0.5)
        return None

# =============================================================================
# OTA 包管理
# =============================================================================
class OTAPackageManager:
    def __init__(self, package_dir, signing_private_key=''):
        self.package_dir = package_dir
        self.signing_private_key = signing_private_key
        self._lock = threading.Lock()
        os.makedirs(package_dir, exist_ok=True)
        os.makedirs(f"{package_dir}/models", exist_ok=True)
        os.makedirs(f"{package_dir}/configs", exist_ok=True)
        os.makedirs(f"{package_dir}/apps", exist_ok=True)
        os.makedirs(f"{package_dir}/labels", exist_ok=True)

    def list_packages(self, pkg_type=None):
        packages = []
        types = ['models', 'configs', 'apps', 'labels'] if pkg_type is None else [self._plural_type(pkg_type)]

        for t in types:
            if not t:
                continue
            pkg_type_key = t.rstrip('s')  # models -> model
            if os.path.exists(f"{self.package_dir}/{t}"):
                for f in os.listdir(f"{self.package_dir}/{t}"):
                    if f.startswith('.') or f.endswith('.manifest.json'):
                        continue
                    path = f"{self.package_dir}/{t}/{f}"
                    if os.path.isfile(path):
                        packages.append(self.package_info(pkg_type_key, f))
        return packages

    def upload_package(self, pkg_type, filename, content, metadata=None):
        return self.upload_package_stream(
            pkg_type, filename, io.BytesIO(content), len(content), metadata,
            max_bytes=max(len(content), 1))

    def upload_package_stream(self, pkg_type, filename, stream, content_length,
                              metadata=None, max_bytes=500 * 1024 * 1024):
        pkg_type, filename, error = self._validate_package_ref(pkg_type, filename)
        if error:
            return None, error
        metadata = metadata if isinstance(metadata, dict) else {}
        version = str(metadata.get('version') or os.path.splitext(filename)[0])[:80]
        target_platform = str(metadata.get('target_platform') or 'rk3568-aarch64')
        formats = {
            'app': 'rk3568-app-v1',
            'model': 'rknn-v1',
            'config': 'rk3568-config-v1',
            'label': 'rk3568-label-v1',
        }
        package_format = str(metadata.get('package_format') or formats[pkg_type])
        if not re.fullmatch(r'[A-Za-z0-9._-]{1,80}', version):
            return None, 'invalid package version'
        if target_platform != 'rk3568-aarch64':
            return None, 'invalid target platform'
        if package_format != formats[pkg_type]:
            return None, 'invalid package format'
        max_bytes = max(1, int(max_bytes))
        if content_length is not None and int(content_length) > max_bytes:
            return None, 'package exceeds upload size limit'

        path = f"{self.package_dir}/{pkg_type}s/{filename}"
        temp_path = path + f'.tmp-{os.getpid()}-{uuid.uuid4().hex[:8]}'
        digest = hashlib.sha256()
        total = 0
        with self._lock:
            if os.path.exists(path):
                return None, 'package filename already exists'
            try:
                with open(temp_path, 'xb') as output:
                    while True:
                        chunk = stream.read(1024 * 1024)
                        if not chunk:
                            break
                        total += len(chunk)
                        if total > max_bytes:
                            raise ValueError('package exceeds upload size limit')
                        digest.update(chunk)
                        output.write(chunk)
                    if total == 0:
                        raise ValueError('empty package is not allowed')
                    output.flush()
                    os.fsync(output.fileno())
                os.replace(temp_path, path)
            except (OSError, ValueError) as upload_error:
                try:
                    os.remove(temp_path)
                except OSError:
                    pass
                return None, str(upload_error)

        manifest = {
            'type': pkg_type,
            'filename': filename,
            'size': total,
            'sha256': digest.hexdigest(),
            'version': version,
            'target_platform': target_platform,
            'package_format': package_format,
            'created_at': int(time.time()),
        }
        signature, sign_error = self._sign_manifest(manifest)
        sidecar = {'manifest': manifest, 'signature': signature, 'signed': bool(signature)}
        manifest_path = self._manifest_path(pkg_type, filename)
        manifest_temp = manifest_path + f'.tmp-{os.getpid()}'
        with open(manifest_temp, 'w', encoding='utf-8') as output:
            json.dump(sidecar, output, ensure_ascii=False, sort_keys=True, separators=(',', ':'))
            output.flush()
            os.fsync(output.fileno())
        os.replace(manifest_temp, manifest_path)
        package = self.package_info(pkg_type, filename)
        if sign_error:
            package['signing_error'] = sign_error
        return package, None

    def delete_package(self, pkg_type, filename):
        pkg_type, filename, error = self._validate_package_ref(pkg_type, filename)
        if error:
            return False
        path = f"{self.package_dir}/{pkg_type}s/{filename}"
        if os.path.exists(path):
            os.remove(path)
            manifest_path = self._manifest_path(pkg_type, filename)
            if os.path.exists(manifest_path):
                os.remove(manifest_path)
            return True
        return False

    def package_path(self, pkg_type, filename):
        pkg_type, filename, error = self._validate_package_ref(pkg_type, filename)
        if error:
            return None, error
        return f"{self.package_dir}/{pkg_type}s/{filename}", None

    def package_info(self, pkg_type, filename):
        path, error = self.package_path(pkg_type, filename)
        if error or not os.path.isfile(path):
            return None
        sidecar = {}
        try:
            with open(self._manifest_path(pkg_type, filename), 'r', encoding='utf-8') as source:
                sidecar = json.load(source)
        except (OSError, ValueError):
            sidecar = {}
        manifest = sidecar.get('manifest') if isinstance(sidecar.get('manifest'), dict) else {}
        return {
            'type': pkg_type,
            'filename': filename,
            'size': os.path.getsize(path),
            'sha256': self._compute_sha256(path),
            'uploaded': datetime.fromtimestamp(os.path.getmtime(path)).strftime('%Y-%m-%d %H:%M:%S'),
            'version': manifest.get('version', 'unknown'),
            'target_platform': manifest.get('target_platform', 'unknown'),
            'package_format': manifest.get('package_format', 'unknown'),
            'manifest': manifest,
            'signature': sidecar.get('signature', ''),
            'signed': bool(sidecar.get('signature')),
        }

    def package_artifact(self, pkg_type, filename, url):
        package = self.package_info(pkg_type, filename)
        if not package:
            return None, 'package not found'
        if not package.get('signed'):
            return None, 'package is unsigned and cannot be deployed'
        return {
            'filename': package['filename'],
            'url': url,
            'size': package['size'],
            'sha256': package['sha256'],
            'manifest': package['manifest'],
            'signature': package['signature'],
        }, None

    def _manifest_path(self, pkg_type, filename):
        return f"{self.package_dir}/{pkg_type}s/.{filename}.manifest.json"

    def _sign_manifest(self, manifest):
        if not self.signing_private_key:
            return '', 'RK3568_OTA_SIGNING_PRIVATE_KEY is not configured'
        if not os.path.isfile(self.signing_private_key):
            return '', 'OTA signing private key does not exist'
        with tempfile.TemporaryDirectory(prefix='rk3568-ota-sign-') as temp_dir:
            manifest_path = os.path.join(temp_dir, 'manifest.json')
            signature_path = os.path.join(temp_dir, 'manifest.sig')
            with open(manifest_path, 'w', encoding='utf-8') as output:
                output.write(json.dumps(
                    manifest, sort_keys=True, separators=(',', ':'), ensure_ascii=False))
            completed = subprocess.run([
                'openssl', 'dgst', '-sha256', '-sign', self.signing_private_key,
                '-out', signature_path, manifest_path,
            ], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=30, check=False)
            if completed.returncode != 0:
                return '', 'openssl package signing failed'
            with open(signature_path, 'rb') as source:
                return base64.b64encode(source.read()).decode('ascii'), ''

    def _plural_type(self, pkg_type):
        normalized = self._normalize_type(pkg_type)
        return f'{normalized}s' if normalized else ''

    def _normalize_type(self, pkg_type):
        pkg_type = (pkg_type or '').rstrip('s')
        return pkg_type if pkg_type in ['model', 'config', 'app', 'label'] else ''

    def _validate_package_ref(self, pkg_type, filename):
        pkg_type = self._normalize_type(pkg_type)
        safe_name, error = sanitize_package_name(pkg_type, filename)
        if error:
            return pkg_type, filename, error
        return pkg_type, safe_name, None

    def _compute_sha256(self, filepath):
        h = hashlib.sha256()
        with open(filepath, 'rb') as f:
            for chunk in iter(lambda: f.read(8192), b''):
                h.update(chunk)
        return h.hexdigest()

# =============================================================================
# 初始化全局对象
# =============================================================================
data_store = DataStore(CONFIG['device_db_file'], CONFIG['telemetry_history_dir'])
mqtt_client = MQTTClient(CONFIG['mqtt_broker'], CONFIG['mqtt_port'], data_store)
ota_manager = OTAPackageManager(
    CONFIG['ota_package_dir'], CONFIG['ota_signing_private_key'])
recording_store = RecordingStore(
    CONFIG['recordings_dir'], CONFIG['recordings_max_per_device'],
    max(0, CONFIG['recordings_max_size_gb']) * 1024 * 1024 * 1024)
security = SecurityService(
    os.path.join(SERVER_DIR, 'data'),
    os.path.join(SERVER_DIR, 'logs'),
)
start_time = time.time()

# =============================================================================
# API 路由
# =============================================================================

PUBLIC_ENDPOINTS = {'index', 'login', 'healthz'}


def request_meta():
    return {
        'method': request.method,
        'path': request.path,
        'remote_addr': request.headers.get('X-Forwarded-For', request.remote_addr or ''),
        'request_id': request.headers.get('X-Request-Id', ''),
    }


def bearer_token():
    header = request.headers.get('Authorization', '')
    if header.lower().startswith('bearer '):
        return header.split(' ', 1)[1].strip()
    return ''


def mqtt_config_findings():
    findings = []
    if CONFIG['mqtt_port'] <= 0 or CONFIG['mqtt_port'] > 65535:
        findings.append('RK3568_MQTT_PORT must be between 1 and 65535')
    if security.mode == 'production':
        if not CONFIG['mqtt_tls_enable']:
            findings.append('RK3568_MQTT_TLS_ENABLE must be true in production')
        if CONFIG['mqtt_tls_insecure']:
            findings.append('RK3568_MQTT_TLS_INSECURE must be false in production')
        if CONFIG['mqtt_tls_enable']:
            if not CONFIG['mqtt_ca_file']:
                findings.append('RK3568_MQTT_CA_FILE is required when MQTT TLS is enabled')
            elif not os.path.exists(CONFIG['mqtt_ca_file']):
                findings.append('RK3568_MQTT_CA_FILE does not exist')
        if not CONFIG['mqtt_username']:
            findings.append('RK3568_MQTT_USERNAME is required in production')
        if not CONFIG['mqtt_password'] and not (
                CONFIG['mqtt_cert_file'] and CONFIG['mqtt_key_file']):
            findings.append('MQTT production auth requires password or client certificate/key')
    return findings


def production_findings():
    findings = security.production_findings() + mqtt_config_findings()
    signing_key = CONFIG['ota_signing_private_key']
    if not signing_key:
        findings.append('RK3568_OTA_SIGNING_PRIVATE_KEY is required for signed OTA packages')
    elif not os.path.isfile(signing_key):
        findings.append('RK3568_OTA_SIGNING_PRIVATE_KEY does not exist')
    if not CONFIG['public_base_url']:
        findings.append('RK3568_CLOUD_PUBLIC_BASE_URL is required for device-reachable downloads')
    if security.mode != 'production':
        findings.append('RK3568_CLOUD_SECURITY_MODE is development; production gate is not enabled')
    return findings


def production_ready():
    return not production_findings()


@app.before_request
def enforce_security():
    if request.method == 'OPTIONS':
        return None
    if request.endpoint in PUBLIC_ENDPOINTS or request.path.startswith('/static/'):
        return None

    if request.endpoint == 'download_package':
        pkg_type = request.view_args.get('pkg_type', '') if request.view_args else ''
        filename = request.view_args.get('filename', '') if request.view_args else ''
        token = request.args.get('download_token', '')
        if security.verify_download_token(token, pkg_type.rstrip('s'), filename):
            g.current_user = {'username': 'signed-download', 'role': 'device'}
            g.signed_download = True
            return None

    if request.endpoint == 'download_recording':
        device_id = request.view_args.get('device_id', '') if request.view_args else ''
        filename = request.view_args.get('filename', '') if request.view_args else ''
        token = request.args.get('download_token', '')
        if security.verify_recording_download_token(token, device_id, filename):
            g.current_user = {'username': 'signed-recording-download', 'role': 'viewer'}
            g.signed_recording_download = True
            return None

    rate_key = f"api:{request.remote_addr or ''}"
    if not security.api_limiter.allow(rate_key):
        security.audit('api_rate_limited', None, False, request_meta())
        return jsonify({'success': False, 'error': 'rate_limited'}), 429

    if request.endpoint == 'upload_recording':
        user, error = security.authenticate_recording_upload(
            request.headers, request.content_length, request.method, request.path)
        if not user:
            security.audit(
                'recording_upload_auth_rejected', None, False, request_meta(),
                {'device_id': request.headers.get('X-Device-Id', '')[:80], 'error': error},
            )
            return jsonify({'success': False, 'error': 'device_authentication_required'}), 401
        g.current_user = user
        g.device_upload_authenticated = True
        return None

    user = security.verify_token(bearer_token())
    if not user:
        security.audit('api_auth_rejected', None, False, request_meta())
        return jsonify({'success': False, 'error': 'authentication_required'}), 401

    g.current_user = user
    if not security.authorize_api(user, request.method, request.path):
        security.audit('api_authorization_rejected', user, False, request_meta())
        return jsonify({'success': False, 'error': 'forbidden'}), 403
    return None


def current_user():
    return getattr(g, 'current_user', {'username': 'anonymous', 'role': ''})


def command_envelope(device_id, cmd_type, payload, priority, timeout_ms=300000):
    now_ms = int(time.time() * 1000)
    command = {
        'cmd_id': f"cmd_{uuid.uuid4().hex[:12]}",
        'device_id': device_id,
        'cmd_type': cmd_type,
        'priority': priority,
        'timestamp': now_ms,
        'issued_at': now_ms,
        'expires_at': now_ms + int(timeout_ms),
        'nonce': secrets.token_urlsafe(18),
        'actor': current_user().get('username', ''),
        'payload': payload or {},
    }
    command['signature'] = security.sign_command(command)
    return command


def dispatch_command(device_id, cmd_type, payload=None, priority='normal', timeout_ms=300000):
    payload = payload or {}
    user = current_user()
    try:
        timeout_ms = max(5000, min(int(timeout_ms), 3600000))
    except (TypeError, ValueError):
        return jsonify({'success': False, 'error': 'invalid timeout_ms'}), 400

    if not security.authorize_command(user, cmd_type):
        security.audit(
            'command_authorization_rejected',
            user,
            False,
            request_meta(),
            {'device_id': device_id, 'cmd_type': cmd_type},
        )
        return jsonify({'success': False, 'error': 'command_forbidden'}), 403

    confirmation_error = security.high_risk_confirmation_error(
        cmd_type, device_id, request.headers, payload)
    if confirmation_error:
        security.audit(
            'command_confirmation_rejected',
            user,
            False,
            request_meta(),
            {'device_id': device_id, 'cmd_type': cmd_type, 'error': confirmation_error},
        )
        return jsonify({'success': False, 'error': confirmation_error}), 409

    idempotency_key = request.headers.get('Idempotency-Key', '').strip()
    existing = data_store.find_idempotent_command(device_id, cmd_type, idempotency_key)
    if existing:
        security.audit(
            'command_idempotent_replay',
            user,
            True,
            request_meta(),
            {'device_id': device_id, 'cmd_type': cmd_type, 'cmd_id': existing.get('cmd_id')},
        )
        return jsonify({
            'success': True,
            'cmd_id': existing.get('cmd_id'),
            'idempotent_replay': True,
        })

    prepared = command_envelope(device_id, cmd_type, payload, priority, timeout_ms)
    if idempotency_key:
        prepared['idempotency_key'] = idempotency_key
        prepared['signature'] = security.sign_command(prepared)
    cmd_id, error = mqtt_client.send_command(
        device_id, cmd_type, payload, priority, prepared=prepared)
    security.audit(
        'command_sent' if not error else 'command_send_failed',
        user,
        error is None,
        request_meta(),
        {'device_id': device_id, 'cmd_type': cmd_type, 'cmd_id': cmd_id, 'error': error},
    )
    if error:
        return jsonify({'success': False, 'cmd_id': cmd_id, 'error': error}), 500
    return jsonify({'success': True, 'cmd_id': cmd_id, 'message': f'Command sent to {device_id}'})


def signed_package_url(pkg_type, filename):
    path, error = ota_manager.package_path(pkg_type, filename)
    if error:
        return None, error
    if not os.path.exists(path):
        return None, 'package not found'

    normalized = ota_manager._normalize_type(pkg_type)
    token = security.issue_download_token(normalized, filename)
    base_url = CONFIG['public_base_url'] or request.host_url.rstrip('/')
    return f"{base_url}/api/packages/{normalized}s/{filename}?download_token={token}", None


def signed_package_artifact(pkg_type, filename):
    url, error = signed_package_url(pkg_type, filename)
    if error:
        return None, error
    return ota_manager.package_artifact(pkg_type.rstrip('s'), filename, url)

@app.route('/')
def index():
    return render_template('index.html')


@app.route('/api/healthz')
def healthz():
    return jsonify({
        'success': True,
        'uptime': time.time() - start_time,
        'production_ready': production_ready(),
        'findings': production_findings(),
        'mqtt': {
            'host': CONFIG['mqtt_broker'],
            'port': CONFIG['mqtt_port'],
            'connected': mqtt_client.connected,
            'tls': CONFIG['mqtt_tls_enable'],
            'username_configured': bool(CONFIG['mqtt_username']),
            'topic_prefix': CONFIG['device_topic_prefix'],
        },
    })


@app.route('/api/auth/login', methods=['POST'])
def login():
    data = request.get_json(silent=True) or {}
    username = str(data.get('username', ''))
    password = str(data.get('password', ''))
    user, error = security.authenticate_password(
        username, password, request.remote_addr or '')
    if error:
        security.audit(
            'login_failed',
            {'username': username, 'role': ''},
            False,
            request_meta(),
            {'error': error},
        )
        return jsonify({'success': False, 'error': error}), 401
    token, claims = security.issue_token(user)
    security.audit('login_success', user, True, request_meta())
    return jsonify({'success': True, 'token': token, 'user': user, 'expires_at': claims['exp']})


@app.route('/api/auth/me')
def auth_me():
    return jsonify({'success': True, 'user': current_user()})


@app.route('/api/audit')
def audit_tail():
    user = current_user()
    if user.get('role') != ROLE_ADMIN:
        return jsonify({'success': False, 'error': 'forbidden'}), 403
    limit = request.args.get('limit', 200, type=int)
    limit = max(1, min(limit, 1000))
    records = []
    if security.audit_log.exists():
        with security.audit_log.open('r', encoding='utf-8') as f:
            lines = f.readlines()[-limit:]
        for line in lines:
            try:
                records.append(json.loads(line))
            except json.JSONDecodeError:
                continue
    return jsonify({'success': True, 'records': records})


@app.route('/api/status')
def get_status():
    return jsonify({
        'success': True,
        'mqtt_connected': mqtt_client.connected,
        'device_count': len(data_store.get_devices()),
        'online_count': len([d for d in data_store.get_devices() if d.get('status') == 'online']),
        'uptime': time.time() - start_time,
        'version': '1.0.0'
    })

# ---- 设备管理 ----

@app.route('/api/devices', methods=['GET'])
def get_devices():
    return jsonify({'success': True, 'devices': data_store.get_devices()})

@app.route('/api/devices/<device_id>', methods=['GET'])
def get_device(device_id):
    device = data_store.get_device(device_id)
    if device:
        return jsonify({'success': True, 'device': device})
    return jsonify({'success': False, 'error': 'Device not found'}), 404


@app.route('/api/devices/<device_id>/telemetry', methods=['GET'])
def get_device_telemetry(device_id):
    if not re.fullmatch(r'[A-Za-z0-9._-]{1,80}', device_id):
        return jsonify({'success': False, 'error': 'invalid device_id'}), 400
    window_sec = max(10, min(request.args.get('window', 900, type=int), 86400))
    limit = max(10, min(request.args.get('limit', 450, type=int), 2000))
    since_ms = int(time.time() * 1000) - window_sec * 1000
    points = data_store.get_telemetry(device_id, since_ms, limit)
    return jsonify({
        'success': True,
        'device_id': device_id,
        'window_sec': window_sec,
        'points': points,
    })

@app.route('/api/devices', methods=['POST'])
def register_device():
    data = request.get_json(silent=True) or {}
    device_id = data.get('device_id')
    if not device_id:
        return jsonify({'success': False, 'error': 'device_id required'}), 400
    device = data_store.register_device(device_id, data.get('info', {}))
    security.audit(
        'device_registered',
        current_user(),
        True,
        request_meta(),
        {'device_id': device_id},
    )
    return jsonify({'success': True, 'device': device})

@app.route('/api/devices/<device_id>/status', methods=['POST'])
def update_device_status(device_id):
    data = request.get_json(silent=True) or {}
    data_store.update_device_status(device_id, data.get('status', 'online'), data)
    return jsonify({'success': True})

# ---- 命令下发 ----

@app.route('/api/devices/<device_id>/commands', methods=['POST'])
def send_command(device_id):
    data = request.get_json(silent=True) or {}
    cmd_type = data.get('cmd_type')
    payload = data.get('payload', {})
    priority = data.get('priority', 'normal')
    timeout_ms = data.get('timeout_ms', 300000)

    if not cmd_type:
        return jsonify({'success': False, 'error': 'cmd_type required'}), 400
    if cmd_type == 'model_update' and isinstance(payload, dict) and payload.get('filename'):
        artifact, error = signed_package_artifact('model', payload['filename'])
        if error:
            return jsonify({'success': False, 'error': error}), 400
        payload = dict(payload)
        payload['artifact'] = artifact
        payload.setdefault('apply_mode', 'restart')
    if cmd_type == 'app_upgrade' and isinstance(payload, dict) and payload.get('filename'):
        artifact, error = signed_package_artifact('app', payload['filename'])
        if error:
            return jsonify({'success': False, 'error': error}), 400
        payload = dict(payload)
        payload['artifact'] = artifact
    return dispatch_command(device_id, cmd_type, payload, priority, timeout_ms)

@app.route('/api/devices/<device_id>/commands', methods=['GET'])
def get_commands(device_id):
    limit = request.args.get('limit', 100, type=int)
    return jsonify({'success': True, 'commands': data_store.get_commands(device_id, limit)})

@app.route('/api/commands/<cmd_id>/wait', methods=['GET'])
def wait_command_result(cmd_id):
    timeout = request.args.get('timeout', 30, type=int)
    result = mqtt_client.wait_for_result(cmd_id, timeout)
    if result:
        return jsonify({'success': True, 'result': result})
    return jsonify({'success': False, 'error': 'Timeout'}), 408

# ---- OTA 包管理 ----

@app.route('/api/packages', methods=['GET'])
def list_packages():
    pkg_type = request.args.get('type')
    return jsonify({'success': True, 'packages': ota_manager.list_packages(pkg_type)})

@app.route('/api/packages/<pkg_type>/<filename>', methods=['POST'])
def upload_package(pkg_type, filename):
    metadata = {
        'version': request.headers.get('X-Package-Version', ''),
        'target_platform': request.headers.get('X-Target-Platform', 'rk3568-aarch64'),
        'package_format': request.headers.get('X-Package-Format', ''),
    }
    pkg, error = ota_manager.upload_package_stream(
        pkg_type, filename, request.stream, request.content_length, metadata,
        max_bytes=CONFIG['ota_max_package_bytes'])
    if error:
        security.audit(
            'package_upload_rejected',
            current_user(),
            False,
            request_meta(),
            {'pkg_type': pkg_type, 'filename': filename, 'error': error},
        )
        return jsonify({'success': False, 'error': error}), 400
    security.audit(
        'package_uploaded',
        current_user(),
        True,
        request_meta(),
        {
            'pkg_type': pkg['type'],
            'filename': pkg['filename'],
            'size': pkg['size'],
            'sha256': pkg['sha256'],
            'signed': pkg.get('signed', False),
            'version': pkg.get('version', 'unknown'),
        },
    )
    return jsonify({'success': True, 'package': pkg})

@app.route('/api/packages/<pkg_type>/<filename>', methods=['DELETE'])
def delete_package(pkg_type, filename):
    if ota_manager.delete_package(pkg_type, filename):
        security.audit(
            'package_deleted',
            current_user(),
            True,
            request_meta(),
            {'pkg_type': pkg_type, 'filename': filename},
        )
        return jsonify({'success': True})
    security.audit(
        'package_delete_rejected',
        current_user(),
        False,
        request_meta(),
        {'pkg_type': pkg_type, 'filename': filename},
    )
    return jsonify({'success': False, 'error': 'Package not found'}), 404

@app.route('/api/packages/<pkg_type>/<filename>/download-token', methods=['POST'])
def package_download_token(pkg_type, filename):
    url, error = signed_package_url(pkg_type, filename)
    if error:
        security.audit(
            'package_download_token_rejected',
            current_user(),
            False,
            request_meta(),
            {'pkg_type': pkg_type, 'filename': filename, 'error': error},
        )
        return jsonify({'success': False, 'error': error}), 400
    security.audit(
        'package_download_token_issued',
        current_user(),
        True,
        request_meta(),
        {'pkg_type': pkg_type, 'filename': filename},
    )
    return jsonify({'success': True, 'url': url})

@app.route('/api/packages/<pkg_type>/<filename>', methods=['GET'])
def download_package(pkg_type, filename):
    path, error = ota_manager.package_path(pkg_type, filename)
    if error:
        return jsonify({'success': False, 'error': error}), 400
    if not os.path.exists(path):
        return jsonify({'success': False, 'error': 'Package not found'}), 404
    security.audit(
        'package_downloaded',
        current_user(),
        True,
        request_meta(),
        {'pkg_type': pkg_type, 'filename': filename},
    )
    return send_from_directory(os.path.dirname(path), os.path.basename(path))

# ---- 便捷命令接口 ----

@app.route('/api/devices/<device_id>/config-update', methods=['POST'])
def cmd_config_update(device_id):
    data = request.get_json(silent=True) or {}
    payload = {
        'content': data.get('content'),
        'sha256': data.get('sha256'),
        'version': data.get('version', datetime.now().strftime('%Y%m%d%H%M')),
        'apply_mode': data.get('apply_mode', 'restart'),
        'reason': data.get('reason', ''),
        'ticket_id': data.get('ticket_id', ''),
    }
    return dispatch_command(device_id, 'config_update', payload)

@app.route('/api/devices/<device_id>/model-update', methods=['POST'])
def cmd_model_update(device_id):
    data = request.get_json(silent=True) or {}
    model_type = data.get('model_type')
    if model_type not in ['coco', 'fire', 'ppe']:
        return jsonify({'success': False, 'error': 'Invalid model_type'}), 400

    filename = data.get('filename')
    url = data.get('url')

    if not filename and not url:
        return jsonify({'success': False, 'error': 'url or filename required'}), 400

    if filename:
        artifact, error = signed_package_artifact('model', filename)
        if error:
            return jsonify({'success': False, 'error': error}), 400
    else:
        artifact = {
            'url': url,
            'size': data.get('size'),
            'sha256': data.get('sha256'),
            'manifest': data.get('manifest', {}),
            'signature': data.get('signature', ''),
        }

    payload = {
        'model_type': model_type,
        'artifact': artifact,
        'apply_mode': data.get('apply_mode', 'restart'),
        'reason': data.get('reason', ''),
        'ticket_id': data.get('ticket_id', ''),
    }

    return dispatch_command(device_id, 'model_update', payload)


@app.route('/api/devices/<device_id>/app-upgrade', methods=['POST'])
def cmd_app_upgrade(device_id):
    data = request.get_json(silent=True) or {}
    filename = data.get('filename')
    if not filename:
        return jsonify({'success': False, 'error': 'filename required'}), 400
    artifact, error = signed_package_artifact('app', filename)
    if error:
        return jsonify({'success': False, 'error': error}), 400
    return dispatch_command(device_id, 'app_upgrade', {
        'artifact': artifact,
        'reason': data.get('reason', ''),
        'ticket_id': data.get('ticket_id', ''),
    }, timeout_ms=3600000)


@app.route('/api/devices/<device_id>/app-rollback', methods=['POST'])
def cmd_app_rollback(device_id):
    data = request.get_json(silent=True) or {}
    return dispatch_command(device_id, 'app_rollback', {
        'reason': data.get('reason', ''),
        'ticket_id': data.get('ticket_id', ''),
    }, timeout_ms=900000)

@app.route('/api/devices/<device_id>/label-update', methods=['POST'])
def cmd_label_update(device_id):
    data = request.get_json(silent=True) or {}
    model_type = data.get('model_type')
    if model_type not in ['coco', 'fire', 'ppe']:
        return jsonify({'success': False, 'error': 'Invalid model_type'}), 400

    payload = {
        'model_type': model_type,
        'labels': data.get('labels', []),
        'labels_text': data.get('labels_text', ''),
        'reason': data.get('reason', ''),
        'ticket_id': data.get('ticket_id', ''),
    }

    return dispatch_command(device_id, 'label_update', payload)

@app.route('/api/devices/<device_id>/restart', methods=['POST'])
def cmd_restart(device_id):
    data = request.get_json(silent=True) or {}
    return dispatch_command(device_id, 'restart_service', {
        'reason': data.get('reason', ''),
        'ticket_id': data.get('ticket_id', ''),
    })

@app.route('/api/devices/<device_id>/reboot', methods=['POST'])
def cmd_reboot(device_id):
    data = request.get_json(silent=True) or {}
    return dispatch_command(device_id, 'reboot_device', {
        'reason': data.get('reason', ''),
        'ticket_id': data.get('ticket_id', ''),
    })

@app.route('/api/devices/<device_id>/diagnostics', methods=['POST'])
def cmd_diagnostics(device_id):
    data = request.get_json(silent=True) or {}
    return dispatch_command(device_id, 'collect_diagnostics', data.get('payload', {}))

# ---- 批量操作 ----

@app.route('/api/batch/commands', methods=['POST'])
def batch_commands():
    """批量向多个设备发送命令"""
    data = request.get_json(silent=True) or {}
    device_ids = data.get('device_ids', [])
    cmd_type = data.get('cmd_type')
    payload = data.get('payload', {})
    priority = data.get('priority', 'normal')

    if not device_ids or not cmd_type:
        return jsonify({'success': False, 'error': 'device_ids and cmd_type required'}), 400
    if not isinstance(device_ids, list) or len(device_ids) > 100:
        return jsonify({'success': False, 'error': 'device_ids must be a list with at most 100 items'}), 400
    if cmd_type in HIGH_RISK_COMMANDS or cmd_type not in SAFE_COMMANDS:
        security.audit(
            'batch_command_rejected',
            current_user(),
            False,
            request_meta(),
            {'cmd_type': cmd_type, 'reason': 'high-risk batch requires rollout workflow'},
        )
        return jsonify({
            'success': False,
            'error': 'high-risk or unknown batch commands require the OTA rollout workflow',
        }), 409
    if not security.authorize_command(current_user(), cmd_type):
        return jsonify({'success': False, 'error': 'command_forbidden'}), 403

    results = []
    batch_id = f"batch_{uuid.uuid4().hex[:12]}"
    for device_id in device_ids:
        prepared = command_envelope(device_id, cmd_type, payload, priority)
        cmd_id, error = mqtt_client.send_command(
            device_id, cmd_type, payload, priority, prepared=prepared)
        results.append({
            'device_id': device_id,
            'cmd_id': cmd_id,
            'error': error
        })

    security.audit(
        'batch_command_sent',
        current_user(),
        all(not r['error'] for r in results),
        request_meta(),
        {'batch_id': batch_id, 'cmd_type': cmd_type, 'device_count': len(device_ids)},
    )
    return jsonify({'success': True, 'batch_id': batch_id, 'results': results})

# ---- 录制文件管理 ----

@app.route('/api/recordings', methods=['GET'])
def list_recordings():
    """列出录制文件"""
    device_id = request.args.get('device_id')
    limit = max(1, min(request.args.get('limit', 100, type=int), 1000))
    since_ms = request.args.get('since_ms', 0, type=int)
    if device_id and not re.fullmatch(r'[A-Za-z0-9._-]{1,80}', device_id):
        return jsonify({'success': False, 'error': 'invalid device_id'}), 400

    recordings = recording_store.list_recordings(device_id, limit, since_ms)
    return jsonify({'success': True, 'recordings': recordings})


@app.route('/api/recordings/stats', methods=['GET'])
def recordings_stats():
    """获取录制存储统计"""
    return jsonify({'success': True, 'stats': recording_store.get_stats()})


@app.route('/api/recordings/upload', methods=['POST'])
def upload_recording():
    """接收录制文件上传"""
    device_id = getattr(g, 'current_user', {}).get('device_id', '')
    if not device_id:
        return jsonify({'success': False, 'error': 'device authentication required'}), 401

    metadata = {
        'id': request.headers.get('X-Recording-Id', ''),
        'file_path': request.headers.get('X-File-Name', ''),
        'event_types': request.headers.get('X-Event-Types', ''),
        'start_real_ms': request.headers.get('X-Start-Ms', 0, type=int),
        'end_real_ms': request.headers.get('X-End-Ms', 0, type=int),
        'trigger_real_ms': request.headers.get('X-Trigger-Ms', 0, type=int),
        'camera_id': request.headers.get('X-Camera-Id', -1, type=int),
        'duration_sec': request.headers.get('X-Duration-Sec', 0, type=int),
    }

    content_length = request.content_length
    if not content_length or content_length > CONFIG['recording_max_upload_bytes']:
        return jsonify({'success': False, 'error': 'file too large'}), 413

    result, error = recording_store.add_recording(
        device_id, metadata, request.stream, content_length,
        request.headers.get('X-Content-Sha256', ''),
        CONFIG['recording_max_upload_bytes'])

    if error:
        security.audit(
            'recording_upload_rejected', current_user(), False, request_meta(),
            {'device_id': device_id, 'recording_id': metadata.get('id', ''), 'error': error},
        )
        status = 409 if 'already exists' in error else 400
        return jsonify({'success': False, 'error': error}), status

    logger.info(f"Recording uploaded: {device_id}/{metadata.get('id')} ({result['file_size_bytes']} bytes)")
    security.audit(
        'recording_uploaded',
        current_user(),
        True,
        request_meta(),
        {'device_id': device_id, 'recording_id': metadata.get('id')},
    )
    return jsonify({'success': True, 'recording': result})


@app.route('/api/recordings/<device_id>/<filename>/access-token', methods=['GET'])
def recording_access_token(device_id, filename):
    """Issue a short-lived URL for browser media playback/download."""
    if not re.fullmatch(r'[A-Za-z0-9._-]{1,80}', device_id):
        return jsonify({'success': False, 'error': 'invalid device_id'}), 400
    _, error = recording_store.get_recording_path(device_id, filename)
    if error:
        return jsonify({'success': False, 'error': error}), 404
    token = security.issue_recording_download_token(device_id, filename)
    security.audit(
        'recording_download_token_issued', current_user(), True, request_meta(),
        {'device_id': device_id, 'filename': filename},
    )
    return jsonify({'success': True, 'download_token': token})


@app.route('/api/recordings/<device_id>/<filename>', methods=['GET'])
def download_recording(device_id, filename):
    """下载录制文件"""
    if not re.fullmatch(r'[A-Za-z0-9._-]{1,80}', device_id):
        return jsonify({'success': False, 'error': 'invalid device_id'}), 400

    if not getattr(g, 'signed_recording_download', False) and not current_user().get('role'):
        return jsonify({'success': False, 'error': 'authentication_required'}), 401

    filepath, error = recording_store.get_recording_path(device_id, filename)
    if error:
        return jsonify({'success': False, 'error': error}), 404

    security.audit(
        'recording_downloaded',
        current_user(),
        True,
        request_meta(),
        {'device_id': device_id, 'filename': filename},
    )
    return send_from_directory(os.path.dirname(filepath), os.path.basename(filepath))


@app.route('/api/recordings/<device_id>/<filename>', methods=['DELETE'])
def delete_recording(device_id, filename):
    """删除录制文件"""
    if not re.fullmatch(r'[A-Za-z0-9._-]{1,80}', device_id):
        return jsonify({'success': False, 'error': 'invalid device_id'}), 400

    if not security.authorize_api(current_user(), 'DELETE', '/api/recordings'):
        return jsonify({'success': False, 'error': 'forbidden'}), 403

    if recording_store.delete_recording(device_id, filename):
        security.audit(
            'recording_deleted',
            current_user(),
            True,
            request_meta(),
            {'device_id': device_id, 'filename': filename},
        )
        return jsonify({'success': True})

    return jsonify({'success': False, 'error': 'not found'}), 404


@app.route('/api/recordings/<device_id>/<filename>/meta', methods=['GET'])
def recording_meta(device_id, filename):
    """获取录制文件元数据"""
    if not re.fullmatch(r'[A-Za-z0-9._-]{1,80}', device_id):
        return jsonify({'success': False, 'error': 'invalid device_id'}), 400

    meta = recording_store.get_recording(device_id, filename)
    if meta:
        return jsonify({'success': True, 'meta': meta})

    return jsonify({'success': False, 'error': 'not found'}), 404

# =============================================================================
# 应用工厂函数 (用于 Gunicorn)
# =============================================================================
def create_app():
    """创建 Flask 应用实例"""
    # MQTT 客户端启动延迟到首次请求时
    # Gunicorn 预加载时不要在这里启动 MQTT

    @app.before_request
    def ensure_mqtt_started():
        """确保 MQTT 客户端已启动"""
        if os.getenv("RK3568_CLOUD_DISABLE_MQTT_START") == "1":
            return
        if not mqtt_client.connected and not mqtt_client._started:
            mqtt_client._started = True
            mqtt_client.start()

    return app

def signal_handler(sig, frame):
    """信号处理"""
    logger.info("收到退出信号，正在关闭...")
    mqtt_client.stop()
    sys.exit(0)

# =============================================================================
# 主程序 (直接运行模式)
# =============================================================================
def main():
    signal.signal(signal.SIGINT, signal_handler)
    signal.signal(signal.SIGTERM, signal_handler)

    # 解析命令行参数
    parser = argparse.ArgumentParser(description='RK3568 OTA Cloud Server')
    parser.add_argument('--host', default=CONFIG['listen_host'], help='Listen host')
    parser.add_argument('--port', type=int, default=CONFIG['listen_port'], help='Listen port')
    parser.add_argument('--mqtt-host', default=CONFIG['mqtt_broker'], help='MQTT broker host')
    parser.add_argument('--mqtt-port', type=int, default=CONFIG['mqtt_port'], help='MQTT broker port')
    parser.add_argument('--log-level', default=CONFIG['log_level'], choices=['DEBUG', 'INFO', 'WARNING', 'ERROR'])
    args = parser.parse_args()

    # 更新配置
    CONFIG['listen_host'] = args.host
    CONFIG['listen_port'] = args.port
    CONFIG['mqtt_broker'] = args.mqtt_host
    CONFIG['mqtt_port'] = args.mqtt_port
    mqtt_client.broker = CONFIG['mqtt_broker']
    mqtt_client.port = CONFIG['mqtt_port']

    # 设置日志级别
    logging.getLogger().setLevel(getattr(logging, args.log_level))

    logger.info("=" * 50)
    logger.info("RK3568 OTA Cloud Server Starting...")
    logger.info(f"HTTP API: http://{args.host}:{args.port}")
    logger.info(f"MQTT Broker: {args.mqtt_host}:{args.mqtt_port}")
    logger.info("=" * 50)

    # 启动 MQTT 客户端
    if os.getenv("RK3568_CLOUD_DISABLE_MQTT_START") == "1":
        logger.info("MQTT client startup disabled by RK3568_CLOUD_DISABLE_MQTT_START")
    else:
        mqtt_client.start()
        mqtt_client._started = True

    # 启动 Flask
    app.run(
        host=args.host,
        port=args.port,
        debug=False,
        threaded=True
    )

if __name__ == '__main__':
    main()
