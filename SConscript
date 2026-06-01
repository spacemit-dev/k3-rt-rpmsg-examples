Import('RTT_ROOT')
Import('rtconfig')
from building import *

cwd = GetCurrentDir()

if rtconfig.BOARD == 'os0_rcpu':
	src = [
		'rt-rpmsg-examples/main.c',
	]
	CPPPATH = [
		cwd,
	]
elif rtconfig.BOARD == 'os1_rcpu':
	src = [
		'rt-rpmsg-examples/01_sensor_stream/sensor_stream_rcpu.c',
		'rt-rpmsg-examples/02_motor_control/motor_control_rcpu.c',
		'rt-rpmsg-examples/03_log_upload/log_upload_rcpu.c',
		'rt-rpmsg-examples/main.c',
	]
	CPPPATH = [
		cwd,
	]
else:
	src = Glob('*.c')
	CPPPATH = [
		cwd,
	]

CCFLAGS = ' -c -ffunction-sections'

group = DefineGroup('Applications', src, depend = [''], CPPPATH = CPPPATH, CCFLAGS = CCFLAGS)

Return('group')
