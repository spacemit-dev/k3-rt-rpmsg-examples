Import('RTT_ROOT')
Import('rtconfig')
from building import *

cwd = GetCurrentDir()

# 根据当前板级配置选择需要参与编译的应用源码。
# os0_rcpu 使用默认 main.c
if rtconfig.BOARD == 'os0_rcpu':
	src = [
		'main.c',
	]
	# 将 applications 当前目录加入头文件搜索路径，便于示例源码引用公共头文件。
	CPPPATH = [
		cwd,
	]
elif rtconfig.BOARD == 'os1_rcpu':
	# os1_rcpu 会同时编译传感器流、马达控制、日志上传等多个 rpmsg 示例。
	src = [
		'k3-rt-rpmsg-examples/01_sensor_stream/sensor_stream_rcpu.c',
		'k3-rt-rpmsg-examples/02_motor_control/motor_control_rcpu.c',
		'k3-rt-rpmsg-examples/03_log_upload/log_upload_rcpu.c',
		'k3-rt-rpmsg-examples/main.c',
	]
	CPPPATH = [
		cwd,
	]
else:
	# 默认路径保持通用行为：自动收集当前目录的所有 C 源文件。
	src = Glob('*.c')
	CPPPATH = [
		cwd,
	]

# -ffunction-sections 让每个函数进入独立 section，便于链接阶段按需裁剪未使用代码。
CCFLAGS = ' -c -ffunction-sections'

# 定义 Applications 构建组，供上层 SCons 构建系统统一收集和链接。
group = DefineGroup('Applications', src, depend = [''], CPPPATH = CPPPATH, CCFLAGS = CCFLAGS)

Return('group')
