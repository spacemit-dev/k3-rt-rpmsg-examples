#include <rtthread.h>

int main(void)
{
    /* 启动提示：列出三个 RPMsg 场景入口。 */
    rt_kprintf("########## RPMsg Scenario Examples ##########\n");
    rt_kprintf("Use 'rpmsg_sensor_stream' to start the sensor stream service.\n");
    rt_kprintf("Use 'rpmsg_motor_ctrl' to start the motor control service.\n");
    rt_kprintf("Use 'rpmsg_log_upload' to start the log upload service.\n");
    rt_kprintf("Start the matching Linux program after the RCPU service is ready.\n");
    return 0;
}
