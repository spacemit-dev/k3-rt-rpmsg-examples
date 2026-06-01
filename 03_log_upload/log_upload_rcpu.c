/*
 * Spacemit K3 RCPU 端 RPMsg 日志上传示例。
 *
 * RCPU 按需或周期上传关键运行事件，模拟“小核运行控制、大核落盘/联网”
 * 的现场诊断方案。
 */

#include <openamp/remoteproc.h>
#include <openamp/rpmsg.h>
#include <rtdef.h>
#include <rtthread.h>
#include <string.h>

#define LOG_UPLOAD_SERVICE_NAME      "rpmsg:log_upload"
#define LOG_UPLOAD_ADDR_SRC          1040U
#define LOG_UPLOAD_ADDR_DST          1041U
#define LOG_UPLOAD_MAGIC             0x4C4F4731U /* LOG1 */
#define LOG_UPLOAD_THREAD_STACK_SIZE 4096U
#define LOG_UPLOAD_TEXT_MAX          96U

#define LOG_UPLOAD_MSG_COMMAND       1U
#define LOG_UPLOAD_MSG_RECORD        2U
#define LOG_UPLOAD_MSG_ACK           3U

#define LOG_UPLOAD_CMD_SNAPSHOT      1U
#define LOG_UPLOAD_CMD_CLEAR         2U
#define LOG_UPLOAD_CMD_SET_PERIOD    3U

extern struct rpmsg_device *rpdev;

/* 与 Linux 端共享的日志上传消息格式。 */
struct log_upload_msg {
    rt_uint32_t magic;
    rt_uint16_t msg_type;
    rt_uint16_t length;
    rt_uint32_t seq;
    rt_uint32_t timestamp_ms;
    union {
        struct {
            rt_uint32_t command;
            rt_uint32_t value;
        } cmd;
        struct {
            rt_uint32_t level;
            char text[LOG_UPLOAD_TEXT_MAX];
        } record;
        struct {
            rt_uint32_t command;
            rt_int32_t result;
        } ack;
    } payload;
};

struct log_upload_ctx {
    char *service_name;
    struct rpmsg_endpoint endp;
    rt_thread_t worker;
    rt_bool_t endpoint_ready;
    rt_uint32_t period_ms;
    rt_uint32_t seq;
    rt_uint32_t generated;
    volatile rt_uint32_t rx_cmds;
    volatile rt_uint32_t tx_records;
    volatile rt_uint32_t tx_errors;
    rt_mutex_t lock;
};

static struct log_upload_ctx log_ctx;

static void log_upload_send_ack(rt_uint32_t command, rt_int32_t result)
{
    struct log_upload_msg msg;

    /* 端点未绑定时无法回包。 */
    if (!log_ctx.endpoint_ready) {
        return;
    }

    rt_memset(&msg, 0, sizeof(msg));
    msg.magic = LOG_UPLOAD_MAGIC;
    msg.msg_type = LOG_UPLOAD_MSG_ACK;
    msg.length = sizeof(msg.payload.ack);
    msg.seq = log_ctx.seq++;
    msg.timestamp_ms = rt_tick_get_millisecond();
    msg.payload.ack.command = command;
    msg.payload.ack.result = result;

    if (rpmsg_send(&log_ctx.endp, &msg, sizeof(msg)) < 0) {
        log_ctx.tx_errors++;
    }
}

static void log_upload_send_record(const char *reason, rt_uint32_t level)
{
    struct log_upload_msg msg;

    /* 构造一条可读诊断记录，便于 Linux 侧展示和验证。 */
    if (!log_ctx.endpoint_ready) {
        return;
    }

    rt_memset(&msg, 0, sizeof(msg));
    msg.magic = LOG_UPLOAD_MAGIC;
    msg.msg_type = LOG_UPLOAD_MSG_RECORD;
    msg.length = sizeof(msg.payload.record);
    msg.seq = log_ctx.seq++;
    msg.timestamp_ms = rt_tick_get_millisecond();
    msg.payload.record.level = level;
    rt_snprintf(msg.payload.record.text, sizeof(msg.payload.record.text),
                "event=%u reason=%s tick=%u load=%u%%",
                log_ctx.generated++, reason, msg.timestamp_ms,
                20U + (log_ctx.generated % 50U));

    if (rpmsg_send(&log_ctx.endp, &msg, sizeof(msg)) < 0) {
        log_ctx.tx_errors++;
    } else {
        log_ctx.tx_records++;
    }
}

static void log_upload_handle_command(const struct log_upload_msg *msg)
{
    rt_int32_t result = 0;

    /* 支持快照、清计数和调整周期三类命令。 */
    switch (msg->payload.cmd.command) {
    case LOG_UPLOAD_CMD_SNAPSHOT:
        log_upload_send_record("snapshot", 1U);
        break;
    case LOG_UPLOAD_CMD_CLEAR:
        rt_mutex_take(log_ctx.lock, RT_WAITING_FOREVER);
        log_ctx.generated = 0;
        rt_mutex_release(log_ctx.lock);
        break;
    case LOG_UPLOAD_CMD_SET_PERIOD:
        if (msg->payload.cmd.value < 100U || msg->payload.cmd.value > 10000U) {
            result = -RT_EINVAL;
        } else {
            rt_mutex_take(log_ctx.lock, RT_WAITING_FOREVER);
            log_ctx.period_ms = msg->payload.cmd.value;
            rt_mutex_release(log_ctx.lock);
        }
        break;
    default:
        result = -RT_EINVAL;
        break;
    }

    log_upload_send_ack(msg->payload.cmd.command, result);
}

static int log_upload_endpoint_cb(struct rpmsg_endpoint *ept, void *data,
                                  size_t len, uint32_t src, void *priv)
{
    struct log_upload_msg *msg = (struct log_upload_msg *)data;

    (void)ept;
    (void)src;
    (void)priv;

    if (len < sizeof(*msg) || msg->magic != LOG_UPLOAD_MAGIC ||
        msg->msg_type != LOG_UPLOAD_MSG_COMMAND) {
        /* 非日志上传命令直接忽略。 */
        return 0;
    }

    log_ctx.rx_cmds++;
    log_upload_handle_command(msg);
    return 0;
}

static void log_upload_unbind(struct rpmsg_endpoint *ept)
{
    (void)ept;
    log_ctx.endpoint_ready = RT_FALSE;
    rt_kprintf("[LOG_UPLOAD] Service unbound\n");
}

static void log_upload_worker_entry(void *parameter)
{
    (void)parameter;

    while (1) {
        rt_uint32_t period_ms;

        /* 周期可被 Linux 动态调整，读取时加锁。 */
        rt_mutex_take(log_ctx.lock, RT_WAITING_FOREVER);
        period_ms = log_ctx.period_ms;
        rt_mutex_release(log_ctx.lock);

        if (log_ctx.endpoint_ready) {
            /* 端点就绪后按周期上传心跳式日志。 */
            log_upload_send_record("periodic", 0U);
        }
        rt_thread_mdelay(period_ms);
    }
}

static void log_upload_init_thread_entry(void *parameter)
{
    int ret;

    (void)parameter;

    /* OpenAMP 初始化完成后才能注册 RPMsg 服务。 */
    while (rpdev == RT_NULL) {
        rt_thread_delay(10);
    }

    log_ctx.service_name = LOG_UPLOAD_SERVICE_NAME;
    ret = rpmsg_create_ept(&log_ctx.endp, rpdev, log_ctx.service_name,
                           LOG_UPLOAD_ADDR_SRC, LOG_UPLOAD_ADDR_DST,
                           log_upload_endpoint_cb, log_upload_unbind);
    if (ret) {
        rt_kprintf("[LOG_UPLOAD] Create endpoint failed, ret=%d\n", ret);
        return;
    }

    log_ctx.endpoint_ready = RT_TRUE;
    rt_kprintf("[LOG_UPLOAD] Endpoint ready: %s src=%u dst=%u\n",
               log_ctx.service_name, LOG_UPLOAD_ADDR_SRC, LOG_UPLOAD_ADDR_DST);
}

int log_upload_start(void)
{
    rt_thread_t init_tid;

    if (log_ctx.worker != RT_NULL) {
        rt_kprintf("[LOG_UPLOAD] Already started, cmd=%u records=%u err=%u\n",
                   log_ctx.rx_cmds, log_ctx.tx_records, log_ctx.tx_errors);
        return 0;
    }

    rt_memset(&log_ctx, 0, sizeof(log_ctx));
    log_ctx.period_ms = 1000U;
    log_ctx.lock = rt_mutex_create("lu_lock", RT_IPC_FLAG_PRIO);
    if (log_ctx.lock == RT_NULL) {
        return -RT_ENOMEM;
    }

    /* worker 负责周期产生日志，init 负责端点创建。 */
    log_ctx.worker = rt_thread_create("log_u", log_upload_worker_entry,
                                      RT_NULL, LOG_UPLOAD_THREAD_STACK_SIZE,
                                      RT_THREAD_PRIORITY_MAX / 3 + 1, 20);
    if (log_ctx.worker == RT_NULL) {
        return -RT_ENOMEM;
    }
    rt_thread_startup(log_ctx.worker);

    init_tid = rt_thread_create("log_i", log_upload_init_thread_entry,
                                RT_NULL, LOG_UPLOAD_THREAD_STACK_SIZE,
                                RT_THREAD_PRIORITY_MAX / 3, 20);
    if (init_tid == RT_NULL) {
        return -RT_ENOMEM;
    }
    rt_thread_startup(init_tid);

    rt_kprintf("[LOG_UPLOAD] Service starting\n");
    return 0;
}

static int cmd_log_upload(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    return log_upload_start();
}

#include <finsh.h>
MSH_CMD_EXPORT_ALIAS(cmd_log_upload, rpmsg_log_upload, RPMsg log upload example);
