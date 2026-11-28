import os
import sys
import time

seed = 47
startTime = 60
stopTime = 120

# prepare trace files
print('-' * 50)
print("Prepare trace files")
print('-' * 50)
TRACE_CMD = './tools/exportTrace scene-{mode}'

modes = ['low', 'medium', 'high']

for mode in modes:
    if os.system(TRACE_CMD.format(mode=mode)) != 0:
        print("./tools/exportTrace failed")
        sys.exit()
    print()

# execute simulation
CMD = './tools/sim "scene --RngRun=47 --startTime=60 --stopTime=120 --mode={mode} --forwarding={forwarding}{enableHello}{disableRsu}" "log/{outFile}"'

def prepare(mode, enableHello, disableRsu, outFile, forwarding):
    enableHello = " --enableHello" if enableHello else ''
    disableRsu = " --disableRsu" if disableRsu else ''

    return CMD.format(mode=mode, forwarding=forwarding, enableHello=enableHello, disableRsu=disableRsu, outFile=outFile)

cases = [
    ['low', False, False, 'broadcast-low.log', 'broadcast'],
    ['medium', False, False, 'broadcast-medium.log', 'broadcast'],
    ['high', False, False, 'broadcast-high.log', 'broadcast'],
    ['low', False, False, 'v2v-low.log', 'geocast'],
    ['medium', False, False, 'v2v-medium.log', 'geocast'],
    ['high', False, False, 'v2v-high.log', 'geocast'],
    ['low', True, False, 'v2i-low.log', 'geocast'],
    ['medium', True, False, 'v2i-medium.log', 'geocast'],
    ['high', True, False, 'v2i-high.log', 'geocast'],
    ['low', True, True, 'hybrid-low.log', 'geocast'],
    ['medium', True, True, 'hybrid-medium.log', 'geocast'],
    ['high', True, True, 'hybrid-high.log', 'geocast'],
]

for case in cases:
    cmd = prepare(*case)
    print('-' * 50)
    print("Execute:", cmd)
    print('-' * 50)

    start_time = time.perf_counter()
    if os.system(cmd) != 0:
        break
    end_time = time.perf_counter()
    elapsed_time = end_time - start_time

    print('-' * 50)
    print(f"Took: {elapsed_time:.4f} seconds")
    print('-' * 50)
