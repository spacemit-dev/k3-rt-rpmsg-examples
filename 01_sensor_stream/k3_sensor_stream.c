/*
 * Spacemit K3 Linux 端 RPMsg 传感器流示例。
 *
 * 创建 "rpmsg:sensor_stream" 端点，控制 RCPU 启停采样，并打印类 IMU 数据。
 * 代码刻意保持简单，便于改造成真实传感器融合或数据记录链路。
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define DEFAULT_RPMSG_CTRL_DEV   "/dev/rpmsg_ctrl0"
#define DEFAULT_RPMSG_DATA_DEV   "/dev/rpmsg0"
#define DEFAULT_SERVICE_NAME     "rpmsg:sensor_stream"
#define DEFAULT_LOCAL_ADDR       1021U
#define DEFAULT_REMOTE_ADDR      1020U
#define SENSOR_STREAM_MAGIC      0x53544D31U

#define SENSOR_STREAM_MSG_CMD    1U
#define SENSOR_STREAM_MSG_SAMPLE 2U
#define SENSOR_STREAM_MSG_ACK    3U

#define SENSOR_STREAM_CMD_STOP       0U
#define SENSOR_STREAM_CMD_START      1U
#define SENSOR_STREAM_CMD_SET_PERIOD 2U

struct rpmsg_endpoint_info {
    char name[32];
    uint32_t src;
    uint32_t dst;
};

/* 与 Linux rpmsg_char 驱动保持一致的端点管理 ioctl。 */
#define RPMSG_CREATE_EPT_IOCTL _IOW(0xb5, 0x1, struct rpmsg_endpoint_info)
#define RPMSG_DESTROY_EPT_IOCTL _IO(0xb5, 0x2)

/* Linux 与 RCPU 共用的线协议，字段必须两端一致。 */
struct sensor_stream_msg {
    uint32_t magic;
    uint16_t msg_type;
    uint16_t length;
    uint32_t seq;
    uint32_t timestamp_ms;
    union {
        struct {
            uint32_t command;
            uint32_t value;
        } cmd;
        struct {
            int16_t accel_mg[3];
            int16_t gyro_mdps[3];
            int16_t temperature_cdeg;
            uint16_t status;
        } sample;
        struct {
            uint32_t command;
            int32_t result;
        } ack;
    } payload;
};

static volatile sig_atomic_t stop_requested;

static void signal_handler(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void usage(const char *prog)
{
    printf("Usage: %s [-n samples] [-p period_ms] [-c ctrl] [-d data]\n", prog);
}

static int rpmsg_open(const char *ctrl_dev, const char *data_dev,
                      const char *service, uint32_t local_addr,
                      uint32_t remote_addr, int *ctrl_fd, int *data_fd)
{
    struct rpmsg_endpoint_info epinfo;

    /* 先通过控制节点创建端点，再打开数据节点收发消息。 */
    *ctrl_fd = open(ctrl_dev, O_RDWR);
    if (*ctrl_fd < 0) {
        fprintf(stderr, "open %s failed: %s\n", ctrl_dev, strerror(errno));
        return -1;
    }

    memset(&epinfo, 0, sizeof(epinfo));
    strncpy(epinfo.name, service, sizeof(epinfo.name) - 1);
    epinfo.src = local_addr;
    epinfo.dst = remote_addr;

    if (ioctl(*ctrl_fd, RPMSG_CREATE_EPT_IOCTL, &epinfo) < 0) {
        fprintf(stderr, "create endpoint failed: %s\n", strerror(errno));
        close(*ctrl_fd);
        return -1;
    }

    *data_fd = open(data_dev, O_RDWR);
    if (*data_fd < 0) {
        fprintf(stderr, "open %s failed: %s\n", data_dev, strerror(errno));
        ioctl(*ctrl_fd, RPMSG_DESTROY_EPT_IOCTL);
        close(*ctrl_fd);
        return -1;
    }

    printf("RPMsg ready: service=%s src=%u dst=%u\n", service, local_addr, remote_addr);
    return 0;
}

static void rpmsg_close(int ctrl_fd, int data_fd)
{
    if (data_fd >= 0) {
        close(data_fd);
    }
    if (ctrl_fd >= 0) {
        ioctl(ctrl_fd, RPMSG_DESTROY_EPT_IOCTL);
        close(ctrl_fd);
    }
}

static int send_cmd(int fd, uint32_t command, uint32_t value)
{
    struct sensor_stream_msg msg;

    /* 命令包只填 cmd 负载，其他字段清零，便于对端校验。 */
    memset(&msg, 0, sizeof(msg));
    msg.magic = SENSOR_STREAM_MAGIC;
    msg.msg_type = SENSOR_STREAM_MSG_CMD;
    msg.length = sizeof(msg.payload.cmd);
    msg.payload.cmd.command = command;
    msg.payload.cmd.value = value;

    if (write(fd, &msg, sizeof(msg)) != (ssize_t)sizeof(msg)) {
        fprintf(stderr, "send command %u failed: %s\n", command, strerror(errno));
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *ctrl_dev = DEFAULT_RPMSG_CTRL_DEV;
    const char *data_dev = DEFAULT_RPMSG_DATA_DEV;
    uint32_t max_samples = 50;
    uint32_t period_ms = 20;
    int ctrl_fd = -1;
    int data_fd = -1;
    uint32_t samples = 0;
    int i;

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            max_samples = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            period_ms = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            ctrl_dev = argv[++i];
        } else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            data_dev = argv[++i];
        } else {
            usage(argv[0]);
            return 1;
        }
    }

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    /* RCPU 服务就绪后，Linux 端创建匹配端点。 */
    if (rpmsg_open(ctrl_dev, data_dev, DEFAULT_SERVICE_NAME, DEFAULT_LOCAL_ADDR,
                   DEFAULT_REMOTE_ADDR, &ctrl_fd, &data_fd) != 0) {
        return 1;
    }

    /* 先配置周期，再启动数据流。 */
    send_cmd(data_fd, SENSOR_STREAM_CMD_SET_PERIOD, period_ms);
    send_cmd(data_fd, SENSOR_STREAM_CMD_START, 0);

    while (!stop_requested && samples < max_samples) {
        struct pollfd pfd;
        struct sensor_stream_msg msg;
        int ret;

        memset(&pfd, 0, sizeof(pfd));
        pfd.fd = data_fd;
        pfd.events = POLLIN;
        /* 最多等待 3 秒，避免对端异常时永久阻塞。 */
        ret = poll(&pfd, 1, 3000);
        if (ret <= 0) {
            fprintf(stderr, "poll failed or timeout: %s\n", ret < 0 ? strerror(errno) : "timeout");
            break;
        }

        ret = (int)read(data_fd, &msg, sizeof(msg));
        if (ret != (int)sizeof(msg) || msg.magic != SENSOR_STREAM_MAGIC) {
            fprintf(stderr, "invalid message len=%d\n", ret);
            continue;
        }

        if (msg.msg_type == SENSOR_STREAM_MSG_SAMPLE) {
            /* 收到采样包：打印序号、时间戳和三轴数据。 */
            printf("sample #%u t=%u ax=%d ay=%d az=%d gx=%d gy=%d gz=%d temp=%.2fC\n",
                   msg.seq, msg.timestamp_ms,
                   msg.payload.sample.accel_mg[0], msg.payload.sample.accel_mg[1],
                   msg.payload.sample.accel_mg[2], msg.payload.sample.gyro_mdps[0],
                   msg.payload.sample.gyro_mdps[1], msg.payload.sample.gyro_mdps[2],
                   msg.payload.sample.temperature_cdeg / 100.0);
            samples++;
        } else if (msg.msg_type == SENSOR_STREAM_MSG_ACK) {
            printf("ack command=%u result=%d\n", msg.payload.ack.command, msg.payload.ack.result);
        }
    }

    send_cmd(data_fd, SENSOR_STREAM_CMD_STOP, 0);
    rpmsg_close(ctrl_fd, data_fd);
    return 0;
}
