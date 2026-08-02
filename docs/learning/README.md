# RK3568 六路 AI 项目学习文档索引

> 生成日期：2026-07-30  
> 文档性质：学习文档，不修改运行逻辑。  
> TODO 映射：当前仓库未找到 `docs/six_stream_inference/` 下的方案与 TODO 文件，因此本组文档暂未绑定具体任务编号。

本目录把项目按工程模块拆成独立学习文档。每篇文档前半部分讲模块如何实现、采用了哪些方案、数据流怎么走；后半部分给出项目笔试题、相关八股题和面试题，便于复习和考核。

## 模块拆分

| 顺序 | 文档 | 学习重点 |
|---|---|---|
| 0 | [端到端总体架构](00_end_to_end_architecture_learning.md) | 六路身份、进程/线程、队列、DMA-BUF 生命周期、推理结果闭环、延迟观测 |
| 1 | [RTSP 拉流管线](01_rtsp_pull_pipeline.md) | 外部 5 路 RTSP、FFmpeg 低延迟拉流、MPP 硬解、DMA-BUF 帧描述符、推理任务提交 |
| 2 | [V4L2/IMX415 管线](02_v4l2_imx415_pipeline.md) | 本地 IMX415、V4L2 MMAP、DMA-BUF 导出、buffer lease、最新帧策略 |
| 3 | [FrameHub、马赛克合成与输出](03_framehub_mosaic_output.md) | 六路帧汇聚、同步/快照选择、RGA DMA 合成、MPP 编码、RTSP 输出、事件录像入口 |
| 4 | [AI 推理调度与结果隔离](04_inference_scheduler_result_store.md) | `InferenceJob`、EDF+DRR 调度、单 NPU worker、RKNN 执行、`ResultStore` 隔离 |
| 5 | [板端监控与运行统计](05_board_monitoring_runtime_stats.md) | 系统指标采集、健康监督、metrics JSON、watchdog/systemd、运行验证 |
| 6 | [Qt 上位机监控模块](06_qt_monitor.md) | Qt dashboard、metrics 文件读取、历史曲线、竖屏适配、linuxfb 部署 |
| 7 | [远程运维与 OTA 模块](07_remote_ops_ota.md) | MQTT 命令、云端 REST/API、配置/模型/标签 OTA、诊断包、回滚和安全约束 |

## 推荐阅读路径

1. 先读端到端总体架构，建立六路身份、线程和数据流全景。
2. 再读输入链路：RTSP 拉流和 V4L2/IMX415。
3. 接着读公共核心：FrameHub 合成输出和 AI 推理调度。
4. 然后读可观测性：板端监控和 Qt 上位机。
5. 最后读远程闭环：远程运维、OTA 和诊断。

## 跨模块主线

项目的核心目标不是“能跑一路视频”，而是让六个逻辑视频源都以独立身份进入视频链、推理链、结果链和运维链：

- `camera1` 到 `camera5` 来自外部 RTSP。
- `IMX415` 来自本地 V4L2 摄像头。
- 六路都需要独立执行 Person/COCO 与 PPE 固定任务。
- `Specific` 是每路独立占位任务，默认关闭。
- 检测结果必须带 `stream_id + task_class + model_id + model_version + frame_id`，不能跨路复用。
- 视频主链不等待推理结果，推理只提供最近可用结果用于叠加。
- 队列、缓存和对象池都应有容量上限、丢弃策略和统计。
- 未经实机测量，不能把编译或代码推断表述成板端性能结论。

## 重要源码入口

| 领域 | 主要路径 |
|---|---|
| 配置 | `config/sensors.ini` |
| 视频输入 | `include/video/input/`, `src/video/input/` |
| 帧汇聚与合成 | `include/video/core/`, `src/video/core/`, `include/video/composition/`, `src/video/composition/` |
| 编码输出 | `include/video/output/`, `src/video/output/`, `include/video/codec/` |
| 推理调度 | `include/inference/scheduling/`, `src/inference/scheduling/` |
| 推理运行时 | `include/inference/runtime/`, `src/inference/runtime/` |
| 结果存储 | `include/inference/results/`, `src/inference/results/` |
| 监控统计 | `include/monitoring/`, `src/monitoring/`, `include/app/runtime_monitor.h`, `src/app/runtime_monitor.cpp` |
| Qt 上位机 | `qt_monitor/` |
| 远程运维 | `include/remote/`, `src/remote/`, `docs/REMOTE_MANAGEMENT.md`, `cloud_server/` |

## 扩写说明

这组文档按“从能看懂，到能排障，到能接受面试追问”的层次组织：

- 第一层：端到端总览，先知道每一帧、每个结果、每条状态从哪里来到哪里去。
- 第二层：模块实现，理解每个类为什么存在、线程如何协作、资源怎么归还。
- 第三层：工程约束，特别关注六路隔离、有界队列、低延迟、模型 generation 和远程运维安全。
- 第四层：题库训练，用项目题检查代码理解，用相关八股题补基础原理，用面试题检查排障和设计能力。
