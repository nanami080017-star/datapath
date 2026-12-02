"""Choose a complete protected premap netlist by Liberty cover area. Lower index wins a tie."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import time

ROOT = Path(__file__).resolve().parents[2]
LIBRARY = ROOT / 'benchmarks/rtl/MutexShare-Case-Set/lib/gscl45nm.lib'
METRICS = re.compile(r'^MODULE_WHOLE_COST fixed_u=(\d+) logic_u=(\d+) total_u=(\d+) fixed_cells=(\d+) runtime_s=([\d.]+)', re.M)

def price(path, env, *, run=None):
    path = Path(path).resolve()
    script = (f'scratchpad -set datapath.liberty {LIBRARY}; read_liberty -lib "{LIBRARY}"; '
              f'read_verilog "{path}"; hierarchy -top tc; simplemap tc; module_whole_cost')
    start = time.monotonic()
    cmd = [ROOT/'tools/local/bin/yosys','-QT','-m',ROOT/'build/native_share/native_share.so',
           '-m',ROOT/'build/module_binding/whole_cost.so','-p',script]
    if run is None:
        result = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, text=True)
        code, output = result.returncode, result.stdout
    else:
        code, output = run(cmd, env)
    if code:
        raise RuntimeError(f'{path}: {output[-1200:]}')
    fixed,logic,total,count,elapsed = METRICS.search(output).groups()
    return dict(fixed_u=int(fixed),logic_u=int(logic),total_u=int(total),fixed_cells=int(count),
                score_s=float(elapsed),read_and_score_s=time.monotonic()-start)

def choose(rows):
    return min(rows, key=lambda row:row['total_u'])

if __name__ == '__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('premaps',nargs='+',type=Path)
    args=parser.parse_args()
    settings=subprocess.check_output(['bash','-c','source "$1" >/dev/null && env -0','bash',ROOT/'tools/env.sh'])
    env=dict(line.split('=',1) for line in settings.decode().rstrip('\0').split('\0'))
    rows=[dict(path=str(path),**price(path,env)) for path in args.premaps]
    print(json.dumps(dict(selected=choose(rows)['path'],candidates=rows),indent=2))
