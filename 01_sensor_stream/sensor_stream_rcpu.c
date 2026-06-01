/*
 * Spacemit K3 RCPU 端 RPMsg 传感器流示例。
 *
 * RCPU 周期生成确定性的 IMU/温度数据并推送给 Linux；Linux 可下发控制包
 * 修改采样周期或启停数据流，模拟“小核采样、大核消费”的传感器 Hub 架构。
 */

#include <openamp/remoteproc.h>
#include <openamp/rpmsg.h>
#include <rtdef.h>
#include <rtthread.h>
#include <string.h>

#define SENSOR_STREAM_SERVICE_NAME      "rpmsg:sensor_stream"
#define SENSOR_STREAM_ADDR_SRC          1020U
#define SENSOR_STREAM_ADDR_DST          1021U
#define SENSOR_STREAM_MAGIC             0x53544D31U /* STM1 */
#define SENSOR_STREAM_THREAD_STACK_SIZE 4096U
#define SENSOR_STREAM_DEFAULT_PERIOD_MS 20U
#define SENSOR_STREAM_MIN_PERIOD_MS     5U
#define SENSOR_STREAM_MAX_PERIOD_MS     1000U

#define SENSOR_STREAM_MSG_CMD           1U
#define SENSOR_STREAM_MSG_SAMPLE        2U
#define SENSOR_STREAM_MSG_ACK           3U

#define SENSOR_STREAM_CMD_STOP          0U
#define SENSOR_STREAM_CMD_START         1U
#define SENSOR_STREAM_CMD_SET_PERIOD    2U

extern struct rpmsg_device *rpdev;

/* 与 Linux 端完全一致的消息格式。 */
struct sensor_stream_msg {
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
            rt_int16_t accel_mg[3];
            rt_int16_t gyro_mdps[3];
            rt_int16_t temperature_cdeg;
            rt_uint16_t status;
        } sample;
        struct {
            rt_uint32_t command;
            rt_int32_t result;
        } ack;
    } payload;
};

struct sensor_stream_ctx {
    char *service_name;
    struct rpmsg_endpoint endp;
    rt_thread_t worker;
    rt_bool_t endpoint_ready;
    rt_bool_t running;
    rt_uint32_t period_ms;
    rt_uint32_t seq;
    volatile rt_uint32_t rx_cmds;
    volatile rt_uint32_t tx_samples;
    volatile rt_uint32_t tx_errors;
    rt_mutex_t lock;
};

static struct sensor_stream_ctx sensor_ctx;

static void sensor_stream_fill_sample(struct sensor_stream_msg *msg)
{
    rt_uint32_t phase = sensor_ctx.seq % 200U;

    /* 构造可重复的模拟采样，便于验证序号、周期和数据完整性。 */
    rt_memset(msg, 0, sizeof(*msg));
    msg->magic = SENSOR_STREAM_MAGIC;
    msg->msg_type = SENSOR_STREAM_MSG_SAMPLE;
    msg->length = sizeof(msg->payload.sample);
    msg->seq = sensor_ctx.seq++;
    msg->timestamp_ms = rt_tick_get_millisecond();

    msg->payload.sample.accel_mg[0] = (rt_int16_t)(phase - 100);
    msg->payload.sample.accel_mg[1] = (rt_int16_t)(100 - phase);
    msg->payload.sample.accel_mg[2] = 1000;
    msg->payload.sample.gyro_mdps[0] = (rt_int16_t)(phase * 10);
    msg->payload.sample.gyro_mdps[1] = (rt_int16_t)(phase * -5);
    msg->payload.sample.gyro_mdps[2] = 20;
    msg->payload.sample.temperature_cdeg = (rt_int16_t)(2500 + (phase % 30U));
    msg->payload.sample.status = 0U;
}

static void sensor_stream_send_ack(rt_uint32_t command, rt_int32_t result)
{
    struct sensor_stream_msg ack;

    /* 端点未绑定时不能发送，直接丢弃应答。 */
    if (!sensor_ctx.endpoint_ready) {
        return;
    }

    rt_memset(&ack, 0, sizeof(ack));
    ack.magic = SENSOR_STREAM_MAGIC;
    ack.msg_type = SENSOR_STREAM_MSG_ACK;
    ack.length = sizeof(ack.payload.ack);
    ack.seq = sensor_ctx.seq;
    ack.timestamp_ms = rt_tick_get_millisecond();
    ack.payload.ack.command = command;
    ack.payload.ack.result = result;

    if (rpmsg_send(&sensor_ctx.endp, &ack, sizeof(ack)) < 0) {
        sensor_ctx.tx_errors++;
    }
}

static void sensor_stream_apply_command(rt_uint32_t command, rt_uint32_t value)
{
    rt_int32_t result = 0;

    /* 命令修改共享状态，必须加锁保护。 */
    rt_mutex_take(sensor_ctx.lock, RT_WAITING_FOREVER);
    switch (command) {
    case SENSOR_STREAM_CMD_START:
        sensor_ctx.running = RT_TRUE;
        break;
    case SENSOR_STREAM_CMD_STOP:
        sensor_ctx.running = RT_FALSE;
        break;
    case SENSOR_STREAM_CMD_SET_PERIOD:
        if (value < SENSOR_STREAM_MIN_PERIOD_MS || value > SENSOR_STREAM_MAX_PERIOD_MS) {
            result = -RT_EINVAL;
        } else {
            sensor_ctx.period_ms = value;
        }
        break;
    default:
        result = -RT_EINVAL;
        break;
    }
    rt_mutex_release(sensor_ctx.lock);

    sensor_stream_send_ack(command, result);
}

static int sensor_stream_endpoint_cb(struct rpmsg_endpoint *ept, void *data,
                                     size_t len, uint32_t src, void *priv)
{
    struct sensor_stream_msg *msg = (struct sensor_stream_msg *)data;

    (void)ept;
    (void)src;
    (void)priv;

    if (len < sizeof(*msg) || msg->magic != SENSOR_STREAM_MAGIC ||
        msg->msg_type != SENSOR_STREAM_MSG_CMD) {
        /* 非本协议消息直接忽略，保持回调轻量。 */
        return 0;
    }

    sensor_ctx.rx_cmds++;
    sensor_stream_apply_command(msg->payload.cmd.command, msg->payload.cmd.value);
    return 0;
}

static void sensor_stream_unbind(struct rpmsg_endpoint *ept)
{
    (void)ept;
    sensor_ctx.endpoint_ready = RT_FALSE;
    rt_kprintf("[SENSOR_STREAM] Service unbound\n");
}

static void sensor_stream_worker_entry(void *parameter)
{
    (void)parameter;

    while (1) {
        rt_bool_t running;
        rt_uint32_t period_ms;

        /* 快速拷贝运行参数，减少锁占用时间。 */
        rt_mutex_take(sensor_ctx.lock, RT_WAITING_FOREVER);
        running = sensor_ctx.running;
        period_ms = sensor_ctx.period_ms;
        rt_mutex_release(sensor_ctx.lock);

        if (sensor_ctx.endpoint_ready && running) {
            struct sensor_stream_msg sample;
            /* 端点就绪且业务运行时，按周期推送采样。 */
            sensor_stream_fill_sample(&sample);
            if (rpmsg_send(&sensor_ctx.endp, &sample, sizeof(sample)) < 0) {
                sensor_ctx.tx_errors++;
            } else {
                sensor_ctx.tx_samples++;
            }
        }

        rt_thread_mdelay(period_ms);
    }
}

static void sensor_stream_init_thread_entry(void *parameter)
{
    int ret;

    (void)parameter;

    /* 等 OpenAMP RPMsg 设备就绪后再创建端点。 */
    while (rpdev == RT_NULL) {
        rt_thread_delay(10);
    }

    sensor_ctx.service_name = SENSOR_STREAM_SERVICE_NAME;
    ret = rpmsg_create_ept(&sensor_ctx.endp, rpdev, sensor_ctx.service_name,
                           SENSOR_STREAM_ADDR_SRC, SENSOR_STREAM_ADDR_DST,
                           sensor_stream_endpoint_cb, sensor_stream_unbind);
    if (ret) {
        rt_kprintf("[SENSOR_STREAM] Create endpoint failed, ret=%d\n", ret);
        return;
    }

    sensor_ctx.endpoint_ready = RT_TRUE;
    rt_kprintf("[SENSOR_STREAM] Endpoint ready: %s src=%u dst=%u\n",
               sensor_ctx.service_name, SENSOR_STREAM_ADDR_SRC, SENSOR_STREAM_ADDR_DST);
}

int sensor_stream_start(void)
{
    rt_thread_t init_tid;

    if (sensor_ctx.worker != RT_NULL) {
        rt_kprintf("[SENSOR_STREAM] Already started, samples=%u cmds=%u err=%u\n",
                   sensor_ctx.tx_samples, sensor_ctx.rx_cmds, sensor_ctx.tx_errors);
        return 0;
    }

    rt_memset(&sensor_ctx, 0, sizeof(sensor_ctx));
    sensor_ctx.period_ms = SENSOR_STREAM_DEFAULT_PERIOD_MS;
    sensor_ctx.running = RT_TRUE;
    /* worker 负责周期发送，init 负责等待并创建 RPMsg 端点。 */
    sensor_ctx.lock = rt_mutex_create("ss_lock", RT_IPC_FLAG_PRIO);
    if (sensor_ctx.lock == RT_NULL) {
        return -RT_ENOMEM;
    }

    sensor_ctx.worker = rt_thread_create("sensor_s", sensor_stream_worker_entry,
                                         RT_NULL, SENSOR_STREAM_THREAD_STACK_SIZE,
                                         RT_THREAD_PRIORITY_MAX / 3, 20);
    if (sensor_ctx.worker == RT_NULL) {
        return -RT_ENOMEM;
    }
    rt_thread_startup(sensor_ctx.worker);

    init_tid = rt_thread_create("sensor_i", sensor_stream_init_thread_entry,
                                RT_NULL, SENSOR_STREAM_THREAD_STACK_SIZE,
                                RT_THREAD_PRIORITY_MAX / 3, 20);
    if (init_tid == RT_NULL) {
        return -RT_ENOMEM;
    }
    rt_thread_startup(init_tid);

    rt_kprintf("[SENSOR_STREAM] Service starting, default period=%u ms\n", sensor_ctx.period_ms);
    return 0;
}

static int cmd_sensor_stream(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    return sensor_stream_start();
}

#include <finsh.h>
MSH_CMD_EXPORT_ALIAS(cmd_sensor_stream, rpmsg_sensor_stream, RPMsg sensor stream example);
