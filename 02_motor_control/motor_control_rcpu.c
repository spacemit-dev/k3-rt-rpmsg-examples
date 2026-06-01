/*
 * Spacemit K3 RCPU 端 RPMsg 电机控制示例。
 *
 * Linux 下发高层电机目标，RCPU 负责安全检查、实时控制循环和状态回传，
 * 模拟移动机器人或云台控制部署方式。
 */

#include <openamp/remoteproc.h>
#include <openamp/rpmsg.h>
#include <rtdef.h>
#include <rtthread.h>
#include <string.h>

#define MOTOR_CTRL_SERVICE_NAME      "rpmsg:motor_ctrl"
#define MOTOR_CTRL_ADDR_SRC          1030U
#define MOTOR_CTRL_ADDR_DST          1031U
#define MOTOR_CTRL_MAGIC             0x4D435431U /* MCT1 */
#define MOTOR_CTRL_THREAD_STACK_SIZE 4096U
#define MOTOR_CTRL_LOOP_PERIOD_MS    10U
#define MOTOR_CTRL_MAX_RPM           3000

#define MOTOR_CTRL_MSG_COMMAND       1U
#define MOTOR_CTRL_MSG_FEEDBACK      2U
#define MOTOR_CTRL_MSG_FAULT         3U

#define MOTOR_CTRL_CMD_STOP          0U
#define MOTOR_CTRL_CMD_SET_TARGET    1U
#define MOTOR_CTRL_CMD_CLEAR_FAULT   2U

extern struct rpmsg_device *rpdev;

/* 与 Linux 端共享的电机控制消息格式。 */
struct motor_ctrl_msg {
    rt_uint32_t magic;
    rt_uint16_t msg_type;
    rt_uint16_t length;
    rt_uint32_t seq;
    union {
        struct {
            rt_uint32_t command;
            rt_int32_t left_rpm;
            rt_int32_t right_rpm;
        } cmd;
        struct {
            rt_int32_t target_left_rpm;
            rt_int32_t target_right_rpm;
            rt_int32_t measured_left_rpm;
            rt_int32_t measured_right_rpm;
            rt_uint32_t fault_flags;
        } feedback;
    } payload;
};

struct motor_ctrl_ctx {
    char *service_name;
    struct rpmsg_endpoint endp;
    rt_thread_t worker;
    rt_bool_t endpoint_ready;
    rt_bool_t enabled;
    rt_int32_t target_left_rpm;
    rt_int32_t target_right_rpm;
    rt_int32_t measured_left_rpm;
    rt_int32_t measured_right_rpm;
    rt_uint32_t fault_flags;
    rt_uint32_t seq;
    volatile rt_uint32_t rx_commands;
    volatile rt_uint32_t tx_feedback;
    volatile rt_uint32_t tx_errors;
    rt_mutex_t lock;
};

static struct motor_ctrl_ctx motor_ctx;

static rt_int32_t clamp_rpm(rt_int32_t rpm)
{
    /* 限幅保护，防止异常目标值进入控制环。 */
    if (rpm > MOTOR_CTRL_MAX_RPM) {
        return MOTOR_CTRL_MAX_RPM;
    }
    if (rpm < -MOTOR_CTRL_MAX_RPM) {
        return -MOTOR_CTRL_MAX_RPM;
    }
    return rpm;
}

static rt_int32_t ramp_to_target(rt_int32_t current, rt_int32_t target)
{
    const rt_int32_t step = 80;

    /* 简单斜坡，模拟电机惯性并避免突变。 */
    if (current + step < target) {
        return current + step;
    }
    if (current - step > target) {
        return current - step;
    }
    return target;
}

static void motor_ctrl_send_feedback(rt_uint16_t msg_type)
{
    struct motor_ctrl_msg msg;

    /* 端点未就绪时不发送，避免 OpenAMP 报错。 */
    if (!motor_ctx.endpoint_ready) {
        return;
    }

    rt_memset(&msg, 0, sizeof(msg));
    msg.magic = MOTOR_CTRL_MAGIC;
    msg.msg_type = msg_type;
    msg.length = sizeof(msg.payload.feedback);
    msg.seq = motor_ctx.seq++;

    /* 快照共享状态后再发送反馈。 */
    rt_mutex_take(motor_ctx.lock, RT_WAITING_FOREVER);
    msg.payload.feedback.target_left_rpm = motor_ctx.target_left_rpm;
    msg.payload.feedback.target_right_rpm = motor_ctx.target_right_rpm;
    msg.payload.feedback.measured_left_rpm = motor_ctx.measured_left_rpm;
    msg.payload.feedback.measured_right_rpm = motor_ctx.measured_right_rpm;
    msg.payload.feedback.fault_flags = motor_ctx.fault_flags;
    rt_mutex_release(motor_ctx.lock);

    if (rpmsg_send(&motor_ctx.endp, &msg, sizeof(msg)) < 0) {
        motor_ctx.tx_errors++;
    } else {
        motor_ctx.tx_feedback++;
    }
}

static void motor_ctrl_handle_command(const struct motor_ctrl_msg *msg)
{
    /* 命令入口统一更新目标、使能和故障标志。 */
    rt_mutex_take(motor_ctx.lock, RT_WAITING_FOREVER);
    switch (msg->payload.cmd.command) {
    case MOTOR_CTRL_CMD_STOP:
        motor_ctx.enabled = RT_FALSE;
        motor_ctx.target_left_rpm = 0;
        motor_ctx.target_right_rpm = 0;
        break;
    case MOTOR_CTRL_CMD_SET_TARGET:
        motor_ctx.enabled = RT_TRUE;
        motor_ctx.target_left_rpm = clamp_rpm(msg->payload.cmd.left_rpm);
        motor_ctx.target_right_rpm = clamp_rpm(msg->payload.cmd.right_rpm);
        break;
    case MOTOR_CTRL_CMD_CLEAR_FAULT:
        motor_ctx.fault_flags = 0;
        break;
    default:
        motor_ctx.fault_flags |= 0x1U;
        break;
    }
    rt_mutex_release(motor_ctx.lock);

    motor_ctrl_send_feedback(motor_ctx.fault_flags ? MOTOR_CTRL_MSG_FAULT : MOTOR_CTRL_MSG_FEEDBACK);
}

static int motor_ctrl_endpoint_cb(struct rpmsg_endpoint *ept, void *data,
                                  size_t len, uint32_t src, void *priv)
{
    struct motor_ctrl_msg *msg = (struct motor_ctrl_msg *)data;

    (void)ept;
    (void)src;
    (void)priv;

    if (len < sizeof(*msg) || msg->magic != MOTOR_CTRL_MAGIC ||
        msg->msg_type != MOTOR_CTRL_MSG_COMMAND) {
        /* 丢弃非电机控制命令。 */
        return 0;
    }

    motor_ctx.rx_commands++;
    motor_ctrl_handle_command(msg);
    return 0;
}

static void motor_ctrl_unbind(struct rpmsg_endpoint *ept)
{
    (void)ept;
    motor_ctx.endpoint_ready = RT_FALSE;
    rt_kprintf("[MOTOR_CTRL] Service unbound\n");
}

static void motor_ctrl_worker_entry(void *parameter)
{
    rt_uint32_t tick = 0;

    (void)parameter;

    while (1) {
        /* 控制环固定 10ms 运行，周期性逼近目标转速。 */
        rt_mutex_take(motor_ctx.lock, RT_WAITING_FOREVER);
        if (motor_ctx.enabled && motor_ctx.fault_flags == 0) {
            motor_ctx.measured_left_rpm = ramp_to_target(motor_ctx.measured_left_rpm,
                                                         motor_ctx.target_left_rpm);
            motor_ctx.measured_right_rpm = ramp_to_target(motor_ctx.measured_right_rpm,
                                                          motor_ctx.target_right_rpm);
        } else {
            motor_ctx.measured_left_rpm = ramp_to_target(motor_ctx.measured_left_rpm, 0);
            motor_ctx.measured_right_rpm = ramp_to_target(motor_ctx.measured_right_rpm, 0);
        }
        rt_mutex_release(motor_ctx.lock);

        if (motor_ctx.endpoint_ready && (++tick % 10U) == 0U) {
            /* 每 100ms 上报一次状态，减少通信压力。 */
            motor_ctrl_send_feedback(MOTOR_CTRL_MSG_FEEDBACK);
        }
        rt_thread_mdelay(MOTOR_CTRL_LOOP_PERIOD_MS);
    }
}

static void motor_ctrl_init_thread_entry(void *parameter)
{
    int ret;

    (void)parameter;

    /* 等待 rpmsg_device 初始化完成。 */
    while (rpdev == RT_NULL) {
        rt_thread_delay(10);
    }

    motor_ctx.service_name = MOTOR_CTRL_SERVICE_NAME;
    ret = rpmsg_create_ept(&motor_ctx.endp, rpdev, motor_ctx.service_name,
                           MOTOR_CTRL_ADDR_SRC, MOTOR_CTRL_ADDR_DST,
                           motor_ctrl_endpoint_cb, motor_ctrl_unbind);
    if (ret) {
        rt_kprintf("[MOTOR_CTRL] Create endpoint failed, ret=%d\n", ret);
        return;
    }

    motor_ctx.endpoint_ready = RT_TRUE;
    rt_kprintf("[MOTOR_CTRL] Endpoint ready: %s src=%u dst=%u\n",
               motor_ctx.service_name, MOTOR_CTRL_ADDR_SRC, MOTOR_CTRL_ADDR_DST);
}

int motor_ctrl_start(void)
{
    rt_thread_t init_tid;

    if (motor_ctx.worker != RT_NULL) {
        rt_kprintf("[MOTOR_CTRL] Already started, cmd=%u fb=%u err=%u\n",
                   motor_ctx.rx_commands, motor_ctx.tx_feedback, motor_ctx.tx_errors);
        return 0;
    }

    rt_memset(&motor_ctx, 0, sizeof(motor_ctx));
    motor_ctx.lock = rt_mutex_create("mc_lock", RT_IPC_FLAG_PRIO);
    if (motor_ctx.lock == RT_NULL) {
        return -RT_ENOMEM;
    }

    /* 控制线程先启动，端点线程随后等待并绑定服务。 */
    motor_ctx.worker = rt_thread_create("motor_c", motor_ctrl_worker_entry,
                                        RT_NULL, MOTOR_CTRL_THREAD_STACK_SIZE,
                                        RT_THREAD_PRIORITY_MAX / 4, 20);
    if (motor_ctx.worker == RT_NULL) {
        return -RT_ENOMEM;
    }
    rt_thread_startup(motor_ctx.worker);

    init_tid = rt_thread_create("motor_i", motor_ctrl_init_thread_entry,
                                RT_NULL, MOTOR_CTRL_THREAD_STACK_SIZE,
                                RT_THREAD_PRIORITY_MAX / 3, 20);
    if (init_tid == RT_NULL) {
        return -RT_ENOMEM;
    }
    rt_thread_startup(init_tid);

    rt_kprintf("[MOTOR_CTRL] Service starting\n");
    return 0;
}

static int cmd_motor_ctrl(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    return motor_ctrl_start();
}

#include <finsh.h>
MSH_CMD_EXPORT_ALIAS(cmd_motor_ctrl, rpmsg_motor_ctrl, RPMsg motor control example);
