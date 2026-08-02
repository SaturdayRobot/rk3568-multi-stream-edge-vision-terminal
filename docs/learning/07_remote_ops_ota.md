# 远程运维与 OTA 模块学习文档

> 模块范围：云端控制台、MQTT 命令链路、板端远程管理、配置/模型/标签 OTA、诊断与回滚。  
> 主要源码：`docs/REMOTE_MANAGEMENT.md`、`include/remote/`、`src/remote/`、`cloud_server/`。  
> 主要配置：`config/sensors.ini` 中 `device`、`mqtt`、远程运维相关路径配置。

## 第一部分：实现与数据流

### 1. 模块定位

远程运维模块负责让设备通过出站连接接受云端命令，完成状态上报、配置更新、模型更新、标签更新、诊断收集、服务重启等操作。

它不是视频主链的一部分，所有远程操作都应满足：

- 默认出站连接，不把 SSH、MQTT、RTSP 或管理 API 直接暴露公网。
- MQTT/TLS 与设备身份校验。
- 高危命令需要授权、审计和回滚。
- OTA 包需要校验大小、SHA256 和签名能力。
- 配置先 validate/dry-run，再应用。
- 模型更新失败要保持旧版本可用。

### 2. 总体架构

```text
Web 控制台 cloud_server/www
  -> REST API cloud_server/server.py
  -> package repository cloud_server/data/packages
  -> MQTT broker
  -> devices/{device_id}/command
  -> MQTTCommandListener
  -> CommandHandler
      -> ConfigManager
      -> ModelManager
      -> LabelManager
      -> DiagnosticsCollector
      -> RemoteManager IPC / callbacks
  -> devices/{device_id}/ota/progress/{cmd_id}
  -> devices/{device_id}/ota/result/{cmd_id}
  -> devices/{device_id}/status / telemetry / events
  -> Web 控制台展示结果
```

### 3. MQTT Topic 设计

下行 topic：

```text
devices/{device_id}/command
devices/{device_id}/config
```

上行 topic：

```text
devices/{device_id}/status
devices/{device_id}/telemetry
devices/{device_id}/events
devices/{device_id}/command/response
devices/{device_id}/ota/progress/{cmd_id}
devices/{device_id}/ota/result/{cmd_id}
```

topic 以 `device_id` 隔离设备。云端下发命令时必须发到指定设备 topic，设备上报时也必须带自己的身份。

### 4. 命令格式

远程命令 JSON 典型字段：

```json
{
  "cmd_id": "cmd-20260730-001",
  "cmd_type": "config_update",
  "timestamp": 1785400000,
  "priority": 5,
  "timeout_ms": 300000,
  "payload": {}
}
```

关键字段：

- `cmd_id`：命令唯一标识，用于响应、进度和幂等控制。
- `cmd_type`：命令类型。
- `timestamp`：下发时间。
- `priority`：优先级。
- `timeout_ms`：超时。
- `payload`：命令业务参数。

工程上还应关注 `issued_at`、`expires_at`、`nonce`、签名和审计字段。

### 5. `RemoteManager`：板端远程运维总入口

`RemoteManager` 负责组装远程运维子模块：

- `ConfigManager`
- `ModelManager`
- `LabelManager`
- `CommandHandler`
- `MQTTCommandListener`
- `DiagnosticsCollector`
- `RemoteIPCServer`

#### 5.1 配置加载与安全校验

`initializeFromConfig()` 从 INI 读取 `[device]` 和 `[mqtt]`：

- `device_id`
- broker host/port
- username/password
- TLS 配置
- CA 文件
- 匿名访问开关
- insecure TLS 开关

`validateMQTTConfig()` 采用 fail-closed 思路：

- MQTT enabled 时 host 不能为空。
- port 必须在 1 到 65535。
- 非 loopback broker 必须启用 TLS。
- TLS 启用时需要 CA 文件。
- `tls_insecure` 不能打开。
- `allow_anonymous` 不能打开。

这能避免设备在生产中无意连接到明文或匿名 broker。

#### 5.2 目录和模型 generation

RemoteManager 初始化时会创建运行目录、包目录、备份目录等，并维护模型 generation map。模型热更新或重载时，generation 是结果隔离的重要维度。

### 6. `MQTTCommandListener`：连接、订阅和发布

`MQTTCommandListener` 基于 mosquitto 客户端实现：

启动时：

1. 初始化 mosquitto。
2. 配置 TLS、用户名密码、遗嘱消息。
3. 设置 connect/disconnect/message 回调。
4. 连接 broker。
5. 订阅 command/config topic。
6. 启动 worker loop 和状态上报 loop。

收到消息后：

- command topic：解析为远程命令，调用 `CommandHandler::handleCommand()`。
- config topic：包装成 config update 命令处理。
- 处理结果发布到 `command/response`。

状态、telemetry、events 和 OTA progress/result 都通过对应 topic 发布。

### 7. `CommandHandler`：命令解析和分发

`CommandHandler` 识别并执行多类命令：

- `config_update`
- `config_get`
- `config_rollback`
- `model_update`
- `model_rollback`
- `model_get_info`
- `label_update`
- `restart_service`
- `reboot_device`
- `get_status`
- `get_device_info`
- `collect_diagnostics`

每个命令会产生：

- 即时 command response。
- 长任务 progress。
- 最终 OTA result。

高危命令例如 restart/reboot 在真实部署中必须有人工授权和审计，不能由 Agent 或普通远程请求随意执行。

### 8. 配置 OTA：`ConfigManager`

配置更新支持 URL 或内容两种形式。

典型流程：

```text
收到 config_update
  -> 下载或接收配置内容到 staging
  -> 校验 SHA256
  -> 解析 INI 语法
  -> 语义校验 / restart required 判断
  -> 备份当前配置
  -> 写入新配置
  -> 更新版本和 hash
  -> 清理旧备份
  -> 发布 progress/result
```

rollback 流程：

```text
选择备份
  -> 校验备份配置
  -> 备份当前配置
  -> 写回备份
  -> 标记是否需要重启
  -> 发布结果
```

配置 OTA 的核心不是“能写文件”，而是写之前要能验证，写失败要能回滚，写后要能知道是否需要重启。

### 9. 模型 OTA：`ModelManager`

模型管理支持：

- COCO/FIRE/PPE 模型类型。
- manifest。
- URL 下载。
- SHA256 校验。
- 模型验证。
- rollback。
- hot swap 接口。

学习时要特别注意当前工程状态：`ModelManager` 头文件支持 `hotSwapModel`，`RemoteManager` 也提供创建/warm-up/atomic switch 的窄接口；但当前初始化中可以看到 `ModelManager` 与实际 `InferenceService` 的绑定需要结合具体实现和编译状态继续核对。生产上不能只因为存在接口就宣称热切换已经闭环验证。

安全的模型更新应满足：

1. 下载到 staging。
2. 校验大小、SHA256 和签名。
3. 创建新 RKNN context。
4. 固定样本自检。
5. warm-up。
6. 原子切换 generation。
7. 旧 context 保留到新版本稳定。
8. 失败回滚旧版本。

### 10. 标签 OTA 与诊断

标签更新用于替换类别标签或显示文本，应与模型版本保持一致，避免检测类别和显示标签错位。

诊断收集通常包括：

- metrics JSON。
- 最近日志。
- 配置摘要。
- 模型版本/hash。
- 系统信息。
- 网络状态。
- 关键队列和错误统计。

诊断包必须脱敏，不能包含密码、token、私钥或生产凭据。

### 11. 云端 REST/API

`docs/REMOTE_MANAGEMENT.md` 描述云端包含：

- Web 控制台。
- REST API。
- 包仓库。
- MQTT broker。

典型 REST API 包括：

- 设备列表和状态。
- 命令下发。
- 配置包上传和更新。
- 模型包上传和更新。
- 标签包更新。
- restart/reboot。
- diagnostics。
- batch 操作。

云端负责把文件包保存到 repository，计算 SHA256，然后通过 MQTT 把 URL 和校验信息下发给设备。

### 12. 安全与运维边界

必须坚持的边界：

- 默认出站连接。
- 每设备独立身份和 topic ACL。
- 命令必须有 `device_id`、时间、过期、nonce、cmd_id。
- 重复 `cmd_id` 不应重复执行。
- 包必须校验 SHA256 和签名。
- 配置必须先 schema/语义/dry-run。
- 高危命令必须授权、审计和可回滚。
- 诊断包脱敏。
- 生产重启、证书、防火墙、公网访问变更必须人工授权。

### 13. 常见问题定位

| 现象 | 优先检查 |
|---|---|
| 设备不上线 | MQTT enable、host/port、TLS/CA、device_id、网络、防火墙 |
| 命令无响应 | topic 是否正确、cmd_id、CommandHandler 日志、response topic |
| 配置更新失败 | SHA256、INI 语法、语义校验、写权限、备份目录 |
| 模型更新后无推理 | 模型 hash、RKNN context、generation、InferenceService 绑定、rollback |
| progress 有但 result 没有 | 长任务线程、超时、异常路径是否发布最终结果 |
| 诊断包敏感信息 | 脱敏规则、配置过滤、日志 token 检查 |

### 14. 源码走读路线

远程运维建议按“总入口 -> 传输 -> 命令 -> 具体管理器”的顺序读：

1. `docs/REMOTE_MANAGEMENT.md`  
   先看云端、topic、命令类型、OTA 流程和 REST API。

2. `include/remote/remote_manager.h` 与 `src/remote/remote_manager.cpp`  
   看 RemoteManager 如何初始化 MQTT、CommandHandler、ConfigManager、ModelManager、LabelManager、DiagnosticsCollector。

3. `include/remote/transport/mqtt_command_listener.h` 与 `.cpp`  
   看 MQTT 连接、TLS、订阅、消息回调、状态上报和 result 发布。

4. `include/remote/command/command_types.h`  
   看命令结构、命令类型、progress/result 数据模型。

5. `include/remote/command/command_handler.h` 与 `.cpp`  
   看命令如何解析、分发和回执。

6. `include/remote/update/config_manager.h` 与 `.cpp`  
   看配置下载、校验、备份、写入、rollback。

7. `include/remote/update/model_manager.h` 与 `.cpp`  
   看模型包、manifest、校验、热切换接口和 rollback。

8. `include/remote/diagnostics/`  
   看诊断包收集和脱敏边界。

### 15. 命令生命周期状态机

一个远程命令可以按下面状态理解：

```text
Received
  -> Parsed
  -> Authenticated / Authorized
  -> Deduplicated
  -> Accepted
  -> Running
      -> Progress(0..100)
  -> Succeeded
  -> Failed
  -> RolledBack
  -> ResultPublished
```

当前学习代码时要特别关注哪些状态已经在代码中显式实现，哪些只是设计要求：

- 解析和分发通常已经有。
- TLS 配置校验已有明显实现。
- progress/result topic 已有实现。
- 去重、签名、授权、审计需要结合当前代码继续核对，不能默认已经完整。

### 16. 配置 OTA 安全门

配置更新至少要经过这些门：

```text
下载/接收
  -> 大小限制
  -> SHA256
  -> 签名
  -> INI 语法
  -> schema
  -> 语义约束
      -> 不降分辨率
      -> 不降 FPS
      -> 不降码率下限
      -> 不改危险网络暴露
  -> dry-run
  -> 备份 current
  -> 写 staging/current
  -> 健康检查
  -> result
```

学习时要区分“代码当前做了什么”和“生产必须做到什么”。如果只做 SHA256 和语法校验，仍不能说满足完整远程运维安全闭环。

### 17. 模型 OTA 安全门

模型 OTA 的风险比配置更高，因为它直接影响推理结果：

```text
下载模型包
  -> 校验大小/SHA256/签名
  -> 解析 manifest
  -> 检查 model_type 与任务绑定
  -> 创建新 RKNN context
  -> 检查 tensor attr
  -> 固定样本自检
  -> warm-up
  -> 准备 generation + 1
  -> 原子切换
  -> ResultStore 按 generation 隔离
  -> 观察健康窗口
  -> 删除或归档旧版本
```

如果热切换未完全闭环，可以采用更保守的策略：

- 下载和校验模型。
- 更新 staging。
- 要求人工确认重启服务。
- 启动后自检。
- 失败回滚 previous。

### 18. Topic 与 REST 的对应关系

| 云端动作 | REST/API 侧 | MQTT 下行 | MQTT 上行 |
|---|---|---|---|
| 查看设备 | `/api/devices`、status | 无 | `status`、`telemetry` |
| 下发命令 | `/api/commands` | `command` | `command/response` |
| 配置更新 | config package/upload | `command: config_update` 或 `config` | `ota/progress`、`ota/result` |
| 模型更新 | model package/upload | `command: model_update` | `ota/progress`、`ota/result` |
| 标签更新 | label package/upload | `command: label_update` | `ota/progress`、`ota/result` |
| 收集诊断 | diagnostics API | `command: collect_diagnostics` | result + package URL/metadata |
| 重启服务 | restart API | `command: restart_service` | response/result |

这张表能帮助新人理解：Web 控制台不是直接 SSH 到板端，而是通过 REST 生成命令，再经 MQTT 到设备。

### 19. 远程运维与实时主链的隔离

远程模块可能做网络、磁盘、压缩、下载、校验，这些都不应该进入视频实时路径。

隔离原则：

- MQTT worker 只负责收发和分发。
- OTA 下载写 staging，不直接覆盖 current。
- 诊断打包异步执行，限速限大小。
- 配置和模型切换要通过窄接口。
- 高危操作走授权和审计。
- 远程命令失败不能阻塞视频主链。

### 20. 安全检查清单

上线前至少检查：

- broker 是否启用 TLS。
- CA 文件是否存在且权限合理。
- `tls_insecure=false`。
- `allow_anonymous=false`。
- 每设备 username/password 或证书是否独立。
- topic ACL 是否限制到 `devices/{device_id}/...`。
- 命令是否校验 device_id。
- 命令是否有过期时间。
- `cmd_id` 是否幂等。
- 包是否校验 SHA256 和签名。
- 诊断包是否脱敏。
- restart/reboot 是否人工授权。

### 21. 手工排障实验

1. MQTT 连接实验  
   使用测试 broker，分别验证 TLS 正常、CA 缺失、匿名打开、insecure 打开时的行为。

2. 命令回执实验  
   下发 `get_status`，确认 command response topic 有对应 `cmd_id`。

3. 配置 OTA 失败实验  
   下发错误 SHA256，确认不会写入 current，并发布失败 result。

4. rollback 实验  
   应用错误配置后执行 rollback，确认备份可用且状态记录完整。

5. 诊断脱敏实验  
   在配置中放测试 token，确认诊断包不会包含明文 token。

6. 重复命令实验  
   重复下发同一 `cmd_id`，验证是否重复执行；如果当前代码未实现，要记录为待补齐风险。

### 22. 模块验收检查表

- MQTT 配置 fail-closed。
- 设备 topic 使用 `device_id` 隔离。
- command response、progress、result 都带 `cmd_id`。
- 配置更新失败不覆盖 current。
- 配置 rollback 真实可执行。
- 模型更新有 hash、manifest 和 generation 设计。
- hot swap 是否生产可用有明确证据边界。
- 诊断包脱敏。
- 高危命令需要授权和审计。
- 远程任务不阻塞视频实时主链。

## 第二部分：笔试与面试题

### 笔试题

1. 远程运维为什么默认采用出站连接？  
   参考要点：减少公网暴露面，避免直接暴露 SSH/MQTT/RTSP/管理 API。

2. MQTT topic 为什么要包含 `device_id`？  
   参考要点：设备隔离、权限控制、命令和状态路由。

3. `cmd_id` 的作用是什么？  
   参考要点：唯一标识命令、关联进度/结果、支持幂等和审计。

4. 配置 OTA 写入前至少要做哪些校验？  
   参考要点：SHA256、INI schema、语义、dry-run、权限和路径安全。

5. 模型 OTA 为什么要有 generation？  
   参考要点：隔离新旧模型结果，支持原子切换和回滚。

6. progress topic 和 result topic 分开有什么好处？  
   参考要点：长任务可持续反馈；最终状态明确；云端 UI 更容易展示。

7. 为什么 TLS insecure 不能在生产中打开？  
   参考要点：会破坏证书校验，容易遭受中间人攻击。

8. 诊断包为什么必须脱敏？  
   参考要点：防止密码、token、证书私钥和生产配置泄漏。

9. restart/reboot 为什么属于高危命令？  
   参考要点：会中断业务；可能影响生产现场；需要授权、审计和回滚计划。

10. 云端计算 SHA256 后再下发给设备有什么意义？  
    参考要点：设备下载后可验证完整性，防止传输损坏或包被替换。

### 相关八股题

1. TLS 主要解决哪三类安全问题？  
   参考要点：身份认证、传输加密、完整性校验。

2. 对称加密、非对称加密、摘要算法分别适合什么场景？  
   参考要点：对称加密快；非对称用于密钥交换/签名；摘要用于完整性校验。

3. 数字签名和哈希校验有什么区别？  
   参考要点：哈希只能证明内容未变；签名还能证明来源可信。

4. 什么是重放攻击？nonce 和 expires_at 如何缓解？  
   参考要点：攻击者重复旧命令；随机数、过期时间和已执行记录能阻断重复执行。

5. 幂等性是什么意思？为什么远程命令需要幂等？  
   参考要点：重复请求结果一致；网络重试和消息重复不会造成重复副作用。

6. MQTT QoS 0/1/2 有什么区别？  
   参考要点：最多一次、至少一次、恰好一次；可靠性越高开销越大。

7. 最小权限原则在设备运维中如何体现？  
   参考要点：Topic ACL、命令白名单、文件路径限制、按设备身份授权。

8. A/B OTA 和 staging/current/previous 目录方案各自解决什么问题？  
   参考要点：保留可启动旧版本，支持健康检查失败后回滚。

9. 配置下发为什么要区分 schema 校验和语义校验？  
   参考要点：schema 检查类型/必填；语义检查范围、依赖关系和安全边界。

10. 审计日志应该记录哪些关键字段？  
    参考要点：操作者、设备、cmd_id、时间、参数摘要、结果、版本、错误原因。

### 面试题

1. 如果某设备 MQTT 连接不上，你会如何排查？  
   参考要点：网络连通、broker 地址、端口、TLS CA、用户名密码、device_id、topic ACL、mosquitto 日志。

2. 如何设计远程命令幂等？  
   参考要点：cmd_id 去重表、状态持久化、执行中/已完成记录、重复请求返回已有结果。

3. 配置更新成功写入但服务重启后失败，如何回滚？  
   参考要点：启动前备份、健康门控、失败自动恢复 previous、记录 rollback 结果。

4. 模型热更新最容易出问题的地方是什么？  
   参考要点：新 context warm-up、tensor 属性不匹配、generation 切换、旧结果污染、资源释放和并发访问。

5. 如果云端下发了错误设备的命令，板端如何防护？  
   参考要点：topic ACL、payload device_id 校验、签名覆盖 device_id、审计拒绝。

6. 如何保证 OTA 下载包没有被篡改？  
   参考要点：HTTPS/TLS、SHA256、签名、公钥验证、大小限制。

7. 远程诊断为什么不能在视频主线程里打包？  
   参考要点：磁盘和压缩耗时可能阻塞实时视频；应异步、限速、低优先级。

8. 如果 OTA progress 到 80% 后没有 result，系统应该怎么设计超时？  
   参考要点：命令 timeout、后台任务 watchdog、最终失败结果、清理 staging、允许重试。

9. 如何验证远程配置更新不会降低视频质量？  
   参考要点：schema 禁止降低分辨率/FPS/码率/模型输入；dry-run 比较关键字段；应用后实测。

10. 当前代码存在 hot swap 接口时，为什么仍不能直接宣称“模型热更新已生产可用”？  
    参考要点：需要确认 InferenceService 真实绑定、板端功能测试、故障注入、旧版本回滚和长时间稳定性证据。
