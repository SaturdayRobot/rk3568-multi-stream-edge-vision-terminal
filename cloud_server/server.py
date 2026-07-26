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
import logging
import argparse
import threading
import signal
from datetime import datetime
from flask import Flask, request, jsonify, render_template, send_from_directory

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
    'mqtt_keepalive': 60,
    'device_topic_prefix': 'devices',
    'ota_package_dir': './data/packages',
    'device_db_file': './data/devices.json',
    'command_history_file': './data/commands.json',
    'listen_host': '0.0.0.0',
    'listen_port': 5000,
    'log_file': './logs/server.log',
    'log_level': 'INFO',
}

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
app.config['MAX_CONTENT_LENGTH'] = 500 * 1024 * 1024  # 500MB max

# =============================================================================
# 数据存储
# =============================================================================
class DataStore:
    def __init__(self, db_file):
        self.db_file = db_file
        os.makedirs(os.path.dirname(db_file), exist_ok=True)
        self.data = self._load()

    def _load(self):
        if os.path.exists(self.db_file):
            try:
                with open(self.db_file, 'r') as f:
                    return json.load(f)
            except:
                pass
        return {'devices': {}, 'commands': []}

    def _save(self):
        with open(self.db_file, 'w') as f:
            json.dump(self.data, f, indent=2, ensure_ascii=False)

    def get_devices(self):
        return list(self.data['devices'].values())

    def get_device(self, device_id):
        return self.data['devices'].get(device_id)

    def register_device(self, device_id, info):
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
        if device_id in self.data['devices']:
            self.data['devices'][device_id]['status'] = status
            self.data['devices'][device_id]['last_seen'] = time.time()
            if data:
                if 'status' in data:
                    self.data['devices'][device_id]['last_status'] = data['status']
                if 'telemetry' in data:
                    self.data['devices'][device_id]['last_telemetry'] = data['telemetry']
            self._save()

    def add_command(self, cmd):
        self.data['commands'].append(cmd)
        if len(self.data['commands']) > 5000:
            self.data['commands'] = self.data['commands'][-5000:]
        self._save()

    def get_commands(self, device_id=None, limit=500):
        cmds = self.data['commands']
        if device_id:
            cmds = [c for c in cmds if c.get('device_id') == device_id]
        return cmds[-limit:]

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

        self.client = mqtt.Client(
            callback_api_version=CallbackAPIVersion.VERSION2,
            client_id=f"cloud_server_{uuid.uuid4().hex[:8]}"
        )
        self.client.on_connect = self._on_connect
        self.client.on_disconnect = self._on_disconnect
        self.client.on_message = self._on_message

        try:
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
            client.subscribe(f"{CONFIG['device_topic_prefix']}/+/command/response")
        else:
            logger.error(f"MQTT connect failed: {rc}")

    def _on_disconnect(self, client, userdata, packet, properties):
        self.connected = False

    def _on_message(self, client, userdata, message):
        try:
            topic = message.topic
            payload = message.payload.decode('utf-8')
            parts = topic.split('/')

            if len(parts) >= 3:
                device_id = parts[1]
                msg_type = parts[2]
                self.data_store.update_device_status(device_id, 'online')

                if msg_type in ['status', 'telemetry']:
                    try:
                        data = json.loads(payload)
                        self.data_store.update_device_status(device_id, 'online', {msg_type: data})
                    except:
                        pass

                elif msg_type == 'ota' and len(parts) >= 5:
                    cmd_id = parts[4]
                    with self._lock:
                        if cmd_id in self.pending_commands:
                            self.pending_commands[cmd_id]['result'] = json.loads(payload)
                            self.pending_commands[cmd_id]['received_at'] = time.time()

                elif msg_type == 'command' and len(parts) >= 4:
                    if parts[3] == 'response':
                        try:
                            data = json.loads(payload)
                            for cmd in reversed(self.data_store.data['commands']):
                                if cmd.get('cmd_id') == data.get('cmd_id'):
                                    cmd['response'] = data
                                    cmd['responded_at'] = time.time()
                                    self.data_store._save()
                                    break
                        except:
                            pass
        except Exception as e:
            logger.error(f"MQTT message error: {e}")

    def send_command(self, device_id, cmd_type, payload=None, priority='normal'):
        if not self.connected:
            return None, "MQTT not connected"

        cmd_id = f"cmd_{uuid.uuid4().hex[:12]}"
        command = {
            'cmd_id': cmd_id,
            'device_id': device_id,
            'cmd_type': cmd_type,
            'priority': priority,
            'timestamp': time.time() * 1000,
            'status': 'sent',
            'payload': payload or {}
        }

        self.data_store.add_command(command)

        mqtt_msg = {
            'cmd_id': cmd_id,
            'cmd_type': cmd_type,
            'timestamp': command['timestamp'],
            'priority': priority,
            'payload': payload or {}
        }

        topic = f"{CONFIG['device_topic_prefix']}/{device_id}/command"
        result = self.client.publish(topic, json.dumps(mqtt_msg, ensure_ascii=False), qos=1)

        if result.rc == mqtt.MQTT_ERR_SUCCESS:
            with self._lock:
                self.pending_commands[cmd_id] = command
            return cmd_id, None
        else:
            return None, f"Publish failed: {result.rc}"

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
    def __init__(self, package_dir):
        self.package_dir = package_dir
        os.makedirs(package_dir, exist_ok=True)
        os.makedirs(f"{package_dir}/models", exist_ok=True)
        os.makedirs(f"{package_dir}/configs", exist_ok=True)
        os.makedirs(f"{package_dir}/apps", exist_ok=True)
        os.makedirs(f"{package_dir}/labels", exist_ok=True)

    def list_packages(self, pkg_type=None):
        packages = []
        types = ['models', 'configs', 'apps', 'labels'] if pkg_type is None else [f'{pkg_type}s']

        for t in types:
            pkg_type_key = t.rstrip('s')  # models -> model
            if os.path.exists(f"{self.package_dir}/{t}"):
                for f in os.listdir(f"{self.package_dir}/{t}"):
                    path = f"{self.package_dir}/{t}/{f}"
                    if os.path.isfile(path):
                        packages.append({
                            'type': pkg_type_key,
                            'filename': f,
                            'path': path,
                            'size': os.path.getsize(path),
                            'sha256': self._compute_sha256(path),
                            'uploaded': datetime.fromtimestamp(os.path.getmtime(path)).strftime('%Y-%m-%d %H:%M:%S')
                        })
        return packages

    def upload_package(self, pkg_type, filename, content):
        valid_types = ['model', 'config', 'app', 'label']
        if pkg_type not in valid_types:
            return None, "Invalid package type"

        path = f"{self.package_dir}/{pkg_type}s/{filename}"
        with open(path, 'wb') as f:
            f.write(content)

        return {
            'type': pkg_type,
            'filename': filename,
            'path': path,
            'size': len(content),
            'sha256': self._compute_sha256(path)
        }, None

    def delete_package(self, pkg_type, filename):
        path = f"{self.package_dir}/{pkg_type}s/{filename}"
        if os.path.exists(path):
            os.remove(path)
            return True
        return False

    def _compute_sha256(self, filepath):
        h = hashlib.sha256()
        with open(filepath, 'rb') as f:
            for chunk in iter(lambda: f.read(8192), b''):
                h.update(chunk)
        return h.hexdigest()

# =============================================================================
# 初始化全局对象
# =============================================================================
data_store = DataStore(CONFIG['device_db_file'])
mqtt_client = MQTTClient(CONFIG['mqtt_broker'], CONFIG['mqtt_port'], data_store)
ota_manager = OTAPackageManager(CONFIG['ota_package_dir'])
start_time = time.time()

# =============================================================================
# API 路由
# =============================================================================

@app.route('/')
def index():
    return render_template('index.html')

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

@app.route('/api/devices', methods=['POST'])
def register_device():
    data = request.json
    device_id = data.get('device_id')
    if not device_id:
        return jsonify({'success': False, 'error': 'device_id required'}), 400
    device = data_store.register_device(device_id, data.get('info', {}))
    return jsonify({'success': True, 'device': device})

@app.route('/api/devices/<device_id>/status', methods=['POST'])
def update_device_status(device_id):
    data = request.json
    data_store.update_device_status(device_id, data.get('status', 'online'), data)
    return jsonify({'success': True})

# ---- 命令下发 ----

@app.route('/api/devices/<device_id>/commands', methods=['POST'])
def send_command(device_id):
    data = request.json
    cmd_type = data.get('cmd_type')
    payload = data.get('payload', {})
    priority = data.get('priority', 'normal')

    if not cmd_type:
        return jsonify({'success': False, 'error': 'cmd_type required'}), 400

    cmd_id, error = mqtt_client.send_command(device_id, cmd_type, payload, priority)

    if error:
        return jsonify({'success': False, 'error': error}), 500

    return jsonify({'success': True, 'cmd_id': cmd_id, 'message': f'Command sent to {device_id}'})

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
    content = request.data
    pkg, error = ota_manager.upload_package(pkg_type, filename, content)
    if error:
        return jsonify({'success': False, 'error': error}), 400
    return jsonify({'success': True, 'package': pkg})

@app.route('/api/packages/<pkg_type>/<filename>', methods=['DELETE'])
def delete_package(pkg_type, filename):
    if ota_manager.delete_package(pkg_type, filename):
        return jsonify({'success': True})
    return jsonify({'success': False, 'error': 'Package not found'}), 404

@app.route('/api/packages/<pkg_type>/<filename>', methods=['GET'])
def download_package(pkg_type, filename):
    directory = f"{CONFIG['ota_package_dir']}/{pkg_type}s"
    return send_from_directory(directory, filename)

# ---- 便捷命令接口 ----

@app.route('/api/devices/<device_id>/config-update', methods=['POST'])
def cmd_config_update(device_id):
    data = request.json
    payload = {
        'content': data.get('content'),
        'sha256': data.get('sha256'),
        'version': data.get('version', datetime.now().strftime('%Y%m%d%H%M')),
        'apply_mode': data.get('apply_mode', 'restart')
    }
    cmd_id, error = mqtt_client.send_command(device_id, 'config_update', payload)
    if error:
        return jsonify({'success': False, 'error': error}), 500
    return jsonify({'success': True, 'cmd_id': cmd_id})

@app.route('/api/devices/<device_id>/model-update', methods=['POST'])
def cmd_model_update(device_id):
    data = request.json
    model_type = data.get('model_type')
    if model_type not in ['coco', 'fire', 'ppe']:
        return jsonify({'success': False, 'error': 'Invalid model_type'}), 400

    filename = data.get('filename')
    url = data.get('url')

    if not filename and not url:
        return jsonify({'success': False, 'error': 'url or filename required'}), 400

    if filename:
        url = f"/api/packages/models/{filename}"

    payload = {
        'model_type': model_type,
        'url': url,
        'sha256': data.get('sha256'),
        'apply_mode': data.get('apply_mode', 'hot_swap'),
        'manifest': data.get('manifest', {})
    }

    cmd_id, error = mqtt_client.send_command(device_id, 'model_update', payload)
    if error:
        return jsonify({'success': False, 'error': error}), 500
    return jsonify({'success': True, 'cmd_id': cmd_id})

@app.route('/api/devices/<device_id>/label-update', methods=['POST'])
def cmd_label_update(device_id):
    data = request.json
    model_type = data.get('model_type')
    if model_type not in ['coco', 'fire', 'ppe']:
        return jsonify({'success': False, 'error': 'Invalid model_type'}), 400

    payload = {
        'model_type': model_type,
        'labels': data.get('labels', []),
        'labels_text': data.get('labels_text', '')
    }

    cmd_id, error = mqtt_client.send_command(device_id, 'label_update', payload)
    if error:
        return jsonify({'success': False, 'error': error}), 500
    return jsonify({'success': True, 'cmd_id': cmd_id})

@app.route('/api/devices/<device_id>/restart', methods=['POST'])
def cmd_restart(device_id):
    cmd_id, error = mqtt_client.send_command(device_id, 'restart_service', {})
    if error:
        return jsonify({'success': False, 'error': error}), 500
    return jsonify({'success': True, 'cmd_id': cmd_id})

@app.route('/api/devices/<device_id>/reboot', methods=['POST'])
def cmd_reboot(device_id):
    cmd_id, error = mqtt_client.send_command(device_id, 'reboot_device', {})
    if error:
        return jsonify({'success': False, 'error': error}), 500
    return jsonify({'success': True, 'cmd_id': cmd_id})

@app.route('/api/devices/<device_id>/diagnostics', methods=['POST'])
def cmd_diagnostics(device_id):
    cmd_id, error = mqtt_client.send_command(device_id, 'collect_diagnostics', {})
    if error:
        return jsonify({'success': False, 'error': error}), 500
    return jsonify({'success': True, 'cmd_id': cmd_id})

# ---- 批量操作 ----

@app.route('/api/batch/commands', methods=['POST'])
def batch_commands():
    """批量向多个设备发送命令"""
    data = request.json
    device_ids = data.get('device_ids', [])
    cmd_type = data.get('cmd_type')
    payload = data.get('payload', {})

    if not device_ids or not cmd_type:
        return jsonify({'success': False, 'error': 'device_ids and cmd_type required'}), 400

    results = []
    for device_id in device_ids:
        cmd_id, error = mqtt_client.send_command(device_id, cmd_type, payload)
        results.append({
            'device_id': device_id,
            'cmd_id': cmd_id,
            'error': error
        })

    return jsonify({'success': True, 'results': results})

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

    # 设置日志级别
    logging.getLogger().setLevel(getattr(logging, args.log_level))

    logger.info("=" * 50)
    logger.info("RK3568 OTA Cloud Server Starting...")
    logger.info(f"HTTP API: http://{args.host}:{args.port}")
    logger.info(f"MQTT Broker: {args.mqtt_host}:{args.mqtt_port}")
    logger.info("=" * 50)

    # 启动 MQTT 客户端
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
