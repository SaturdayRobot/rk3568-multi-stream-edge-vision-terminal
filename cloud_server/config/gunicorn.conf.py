# Gunicorn 配置文件
# RK3568 OTA Cloud Server

import multiprocessing

# 绑定地址
bind = "unix:/tmp/ota_server.sock"

# 工作进程数
workers = 4
worker_class = "sync"
worker_connections = 1000
max_requests = 1000
max_requests_jitter = 50

# 超时设置
timeout = 120
keepalive = 5
graceful_timeout = 30

# 日志
accesslog = "./logs/gunicorn_access.log"
errorlog = "./logs/gunicorn_error.log"
loglevel = "info"
access_log_format = '%(h)s %(l)s %(u)s %(t)s "%(r)s" %(s)s %(b)s "%(f)s" "%(a)s" %(D)s'

# 进程名
proc_name = "ota_cloud_server"

# 守护进程模式（由systemd管理，关闭）
daemon = False

# 预加载应用
preload_app = True

# 重启信号
reload = False

def on_starting(server):
    """服务器启动时"""
    pass

def on_reload(server):
    """服务器重载时"""
    pass

def when_ready(server):
    """服务器就绪时"""
    pass

def on_exit(server):
    """服务器退出时"""
    pass
