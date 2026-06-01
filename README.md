# RPMsg 大小核通信场景化示例

本目录提供 Spacemit K3 大核 Linux 与小核 ESOS/RT-Thread 的 RPMsg 通信示例。每个示例各自使用独立 service name 与地址，便于单独启停和组合调试。

| 目录 | 场景 | 小核 MSH 命令 | Linux 程序 | Service | 小核/大核地址 |
| --- | --- | --- | --- | --- | --- |
| `01_sensor_stream` | 传感器 Hub 周期采样上报，Linux 下发采样周期/启停 | `rpmsg_sensor_stream` | `k3_sensor_stream` | `rpmsg:sensor_stream` | `1020/1021` |
| `02_motor_control` | Linux 下发电机目标转速，小核执行实时控制并反馈状态 | `rpmsg_motor_ctrl` | `k3_motor_control` | `rpmsg:motor_ctrl` | `1030/1031` |
| `03_log_upload` | 小核运行日志/诊断事件周期上传，Linux 可请求快照 | `rpmsg_log_upload` | `k3_log_upload` | `rpmsg:log_upload` | `1040/1041` |

## 独立构建入口

本目录提供了独立的 `main.c` 和 `SConscript`，用于只构建 RPMsg 场景化示例，避免同时带入 `rt-perf-test` 等其他应用。

实际使用时，可用本目录的 `SConscript` 替换应用目录下的构建脚本：

```bash
cp bsp/spacemit/applications/rt-rpmsg-examples/SConscript bsp/spacemit/applications/SConscript
```

替换后，`os1_rcpu` 构建会包含：

- `rt-rpmsg-examples/main.c`
- `rt-rpmsg-examples/01_sensor_stream/sensor_stream_rcpu.c`
- `rt-rpmsg-examples/02_motor_control/motor_control_rcpu.c`
- `rt-rpmsg-examples/03_log_upload/log_upload_rcpu.c`

`main.c` 启动后会打印可用的 MSH 命令提示。若后续需要恢复原应用构建脚本，请提前备份原 `bsp/spacemit/applications/SConscript`。

## 小核侧

小核示例源码可通过上面的独立 `SConscript` 加入 `os1_rcpu` 构建。启动小核后，在 MSH 中运行对应命令：

```text
rpmsg_sensor_stream
rpmsg_motor_ctrl
rpmsg_log_upload
```

## 大核侧编译

在 K3 Linux 目标环境中分别编译：

```bash
cd rt-rpmsg-examples/01_sensor_stream
gcc -Wall -Wextra -O2 -o k3_sensor_stream k3_sensor_stream.c

cd rt-rpmsg-examples/02_motor_control
gcc -Wall -Wextra -O2 -o k3_motor_control k3_motor_control.c

cd rt-rpmsg-examples/03_log_upload
gcc -Wall -Wextra -O2 -o k3_log_upload k3_log_upload.c
```

如果交叉编译，将 `gcc` 替换为目标 Linux 工具链。

## 大核侧运行

先在小核启动对应服务，再在 Linux 执行：

```bash
sudo ./k3_sensor_stream -n 100 -p 20
sudo ./k3_motor_control
sudo ./k3_log_upload -n 20 -p 1000
```

常用参数：

- `-c <device>`：RPMsg control 设备，默认 `/dev/rpmsg_ctrl0`
- `-d <device>`：RPMsg data 设备，默认 `/dev/rpmsg0`
- `-n <count>`：接收样本/日志数量（传感器、日志示例）
- `-p <ms>`：小核上报周期（传感器、日志示例）

## 设计说明

这些示例更接近真实产品里的大小核分工：

1. 小核负责实时性强、周期稳定的任务，例如采样、控制闭环、日志缓存。
2. 大核负责策略、交互、存储和网络，例如调整参数、下发目标、持久化日志。
3. 消息均带 `magic`、`msg_type`、`seq`，便于定位协议错误和抓包分析。
