/*
 * Spacemit K3 Linux 端 RPMsg 电机控制示例。
 *
 * 向 RCPU 下发简短转速目标曲线，并打印闭环反馈。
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
#define DEFAULT_SERVICE_NAME   "rpmsg:motor_ctrl"
#define DEFAULT_LOCAL_ADDR     1031U
#define DEFAULT_REMOTE_ADDR    1030U
#define MOTOR_CTRL_MAGIC       0x4D435431U

#define MOTOR_CTRL_MSG_COMMAND  1U
#define MOTOR_CTRL_MSG_FEEDBACK 2U
#define MOTOR_CTRL_MSG_FAULT    3U

#define MOTOR_CTRL_CMD_STOP       0U
#define MOTOR_CTRL_CMD_SET_TARGET 1U
#define MOTOR_CTRL_CMD_CLEAR_FAULT 2U

struct rpmsg_endpoint_info {
    char name[32];
    uint32_t src;
    uint32_t dst;
};

/* 通过 rpmsg_char 控制节点创建/销毁端点。 */
#define RPMSG_CREATE_EPT_IOCTL _IOW(0xb5, 0x1, struct rpmsg_endpoint_info)
#define RPMSG_DESTROY_EPT_IOCTL _IO(0xb5, 0x2)

/* 电机控制线协议：Linux 下发命令，RCPU 返回反馈或故障。 */
struct motor_ctrl_msg {
    uint32_t magic;
    uint16_t msg_type;
    uint16_t length;
    uint32_t seq;
    union {
        struct {
            uint32_t command;
            int32_t left_rpm;
            int32_t right_rpm;
        } cmd;
        struct {
            int32_t target_left_rpm;
            int32_t target_right_rpm;
            int32_t measured_left_rpm;
            int32_t measured_right_rpm;
            uint32_t fault_flags;
        } feedback;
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

    /* 固定服务名和地址，必须与 RCPU 端匹配。 */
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

static int send_motor_cmd(int fd, uint32_t command, int32_t left, int32_t right)
{
    struct motor_ctrl_msg msg;

    /* 每条命令携带左右轮目标转速，STOP 时目标为 0。 */
    memset(&msg, 0, sizeof(msg));
    msg.magic = MOTOR_CTRL_MAGIC;
    msg.msg_type = MOTOR_CTRL_MSG_COMMAND;
    msg.length = sizeof(msg.payload.cmd);
    msg.payload.cmd.command = command;
    msg.payload.cmd.left_rpm = left;
    msg.payload.cmd.right_rpm = right;

    if (write(fd, &msg, sizeof(msg)) != (ssize_t)sizeof(msg)) {
        fprintf(stderr, "send motor command failed: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

static void drain_feedback(int fd, unsigned seconds)
{
    unsigned loops = seconds * 10U;

    /* 以 100ms 为节拍读取反馈，持续指定秒数。 */
    while (!stop_requested && loops-- > 0U) {
        struct pollfd pfd;
        struct motor_ctrl_msg msg;
        int ret;

        memset(&pfd, 0, sizeof(pfd));
        pfd.fd = fd;
        pfd.events = POLLIN;
        ret = poll(&pfd, 1, 100);
        if (ret <= 0) {
            continue;
        }

        ret = (int)read(fd, &msg, sizeof(msg));
        if (ret != (int)sizeof(msg) || msg.magic != MOTOR_CTRL_MAGIC) {
            continue;
        }

        printf("fb seq=%u type=%u target=(%d,%d) measured=(%d,%d) fault=0x%x\n",
               msg.seq, msg.msg_type,
               msg.payload.feedback.target_left_rpm,
               msg.payload.feedback.target_right_rpm,
               msg.payload.feedback.measured_left_rpm,
               msg.payload.feedback.measured_right_rpm,
               msg.payload.feedback.fault_flags);
    }
}

int main(int argc, char **argv)
{
    const char *ctrl_dev = DEFAULT_RPMSG_CTRL_DEV;
    const char *data_dev = DEFAULT_RPMSG_DATA_DEV;
    int ctrl_fd = -1;
    int data_fd = -1;
    int i;

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            ctrl_dev = argv[++i];
        } else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            data_dev = argv[++i];
        } else {
            printf("Usage: %s [-c ctrl] [-d data]\n", argv[0]);
            return 1;
        }
    }

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    if (rpmsg_open(ctrl_dev, data_dev, &ctrl_fd, &data_fd) != 0) {
        return 1;
    }

    /* 演示：清故障、直行、原地转向、停车。 */
    send_motor_cmd(data_fd, MOTOR_CTRL_CMD_CLEAR_FAULT, 0, 0);
    send_motor_cmd(data_fd, MOTOR_CTRL_CMD_SET_TARGET, 800, 800);
    drain_feedback(data_fd, 3);
    send_motor_cmd(data_fd, MOTOR_CTRL_CMD_SET_TARGET, 1200, -1200);
    drain_feedback(data_fd, 3);
    send_motor_cmd(data_fd, MOTOR_CTRL_CMD_SET_TARGET, 0, 0);
    drain_feedback(data_fd, 2);
    send_motor_cmd(data_fd, MOTOR_CTRL_CMD_STOP, 0, 0);

    rpmsg_close(ctrl_fd, data_fd);
    return 0;
}
