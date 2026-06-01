/*
 * Spacemit K3 Linux 端 RPMsg 日志上传示例。
 *
 * 接收 RCPU 周期诊断记录，也可请求立即快照；实际产品中可写入文件、
 * syslog 或上传遥测服务。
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

#define DEFAULT_RPMSG_CTRL_DEV "/dev/rpmsg_ctrl0"
#define DEFAULT_RPMSG_DATA_DEV "/dev/rpmsg0"
#define DEFAULT_SERVICE_NAME   "rpmsg:log_upload"
#define DEFAULT_LOCAL_ADDR     1041U
#define DEFAULT_REMOTE_ADDR    1040U
#define LOG_UPLOAD_MAGIC       0x4C4F4731U
#define LOG_UPLOAD_TEXT_MAX    96U

#define LOG_UPLOAD_MSG_COMMAND 1U
#define LOG_UPLOAD_MSG_RECORD  2U
#define LOG_UPLOAD_MSG_ACK     3U

#define LOG_UPLOAD_CMD_SNAPSHOT   1U
#define LOG_UPLOAD_CMD_CLEAR      2U
#define LOG_UPLOAD_CMD_SET_PERIOD 3U

struct rpmsg_endpoint_info {
    char name[32];
    uint32_t src;
    uint32_t dst;
};

/* rpmsg_char 端点管理接口。 */
#define RPMSG_CREATE_EPT_IOCTL _IOW(0xb5, 0x1, struct rpmsg_endpoint_info)
#define RPMSG_DESTROY_EPT_IOCTL _IO(0xb5, 0x2)

/* 日志上传线协议：命令、日志记录、应答三类消息。 */
struct log_upload_msg {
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
            uint32_t level;
            char text[LOG_UPLOAD_TEXT_MAX];
        } record;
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

static int rpmsg_open(const char *ctrl_dev, const char *data_dev,
                      int *ctrl_fd, int *data_fd)
{
    struct rpmsg_endpoint_info epinfo;

    /* 建立与 RCPU 日志服务匹配的 RPMsg 端点。 */
    *ctrl_fd = open(ctrl_dev, O_RDWR);
    if (*ctrl_fd < 0) {
        fprintf(stderr, "open %s failed: %s\n", ctrl_dev, strerror(errno));
        return -1;
    }

    memset(&epinfo, 0, sizeof(epinfo));
    strncpy(epinfo.name, DEFAULT_SERVICE_NAME, sizeof(epinfo.name) - 1);
    epinfo.src = DEFAULT_LOCAL_ADDR;
    epinfo.dst = DEFAULT_REMOTE_ADDR;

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

    printf("RPMsg ready: service=%s src=%u dst=%u\n",
           DEFAULT_SERVICE_NAME, DEFAULT_LOCAL_ADDR, DEFAULT_REMOTE_ADDR);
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
    struct log_upload_msg msg;

    /* value 用于携带周期等命令参数。 */
    memset(&msg, 0, sizeof(msg));
    msg.magic = LOG_UPLOAD_MAGIC;
    msg.msg_type = LOG_UPLOAD_MSG_COMMAND;
    msg.length = sizeof(msg.payload.cmd);
    msg.payload.cmd.command = command;
    msg.payload.cmd.value = value;

    if (write(fd, &msg, sizeof(msg)) != (ssize_t)sizeof(msg)) {
        fprintf(stderr, "send command failed: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *ctrl_dev = DEFAULT_RPMSG_CTRL_DEV;
    const char *data_dev = DEFAULT_RPMSG_DATA_DEV;
    uint32_t count = 20;
    uint32_t period_ms = 1000;
    int ctrl_fd = -1;
    int data_fd = -1;
    uint32_t records = 0;
    int i;

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            count = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            period_ms = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            ctrl_dev = argv[++i];
        } else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            data_dev = argv[++i];
        } else {
            printf("Usage: %s [-n records] [-p period_ms] [-c ctrl] [-d data]\n", argv[0]);
            return 1;
        }
    }

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    if (rpmsg_open(ctrl_dev, data_dev, &ctrl_fd, &data_fd) != 0) {
        return 1;
    }

    /* 设置上报周期，并立即拉取一次快照。 */
    send_cmd(data_fd, LOG_UPLOAD_CMD_SET_PERIOD, period_ms);
    send_cmd(data_fd, LOG_UPLOAD_CMD_SNAPSHOT, 0);

    while (!stop_requested && records < count) {
        struct pollfd pfd;
        struct log_upload_msg msg;
        int ret;

        memset(&pfd, 0, sizeof(pfd));
        pfd.fd = data_fd;
        pfd.events = POLLIN;
        /* 日志周期较长，超时时间放宽到 5 秒。 */
        ret = poll(&pfd, 1, 5000);
        if (ret <= 0) {
            fprintf(stderr, "poll failed or timeout: %s\n", ret < 0 ? strerror(errno) : "timeout");
            break;
        }

        ret = (int)read(data_fd, &msg, sizeof(msg));
        if (ret != (int)sizeof(msg) || msg.magic != LOG_UPLOAD_MAGIC) {
            fprintf(stderr, "invalid message len=%d\n", ret);
            continue;
        }

        if (msg.msg_type == LOG_UPLOAD_MSG_RECORD) {
            /* 打印日志序号、时间戳、级别和文本内容。 */
            printf("log seq=%u t=%u level=%u %s\n",
                   msg.seq, msg.timestamp_ms, msg.payload.record.level,
                   msg.payload.record.text);
            records++;
        } else if (msg.msg_type == LOG_UPLOAD_MSG_ACK) {
            printf("ack command=%u result=%d\n", msg.payload.ack.command, msg.payload.ack.result);
        }
    }

    rpmsg_close(ctrl_fd, data_fd);
    return 0;
}
