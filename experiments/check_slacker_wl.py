"""Check paired WL178 baseline / Slacker-WL replay directories."""
import json
import sys
from pathlib import Path


def check(folder):
    cases = Path(folder) / 'cases'
    paths = sorted(cases.glob('*/*/*/baseline/metrics.json'))
    if not paths or len(paths) != len(list(cases.glob('*/*/*/slacker-wl/metrics.json'))):
        raise ValueError(f'{folder}: missing replay pairs')
    for path in paths:
        other = path.parents[1] / 'slacker-wl' / 'metrics.json'
        base, run = [json.loads(p.read_text()) for p in (path, other)]
        for key in ('trace', 'factor', 'temperature_condition', 'input_sha256', 'initial_block_pe',
                    'initial_invalid_pages', 'coefficients_sha256', 'simulator_sha256',
                    'reads', 'writes', 'requests_completed', 'host_write_page_transactions'):
            if base[key] != run[key]:
                raise ValueError(f'{other}: mismatch in {key}')
        if 'slacker_wl' in base or run['reads'] + run['writes'] != run['requests_completed']:
            raise ValueError(f'{other}: incorrect baseline or incomplete replay')
        s = run['slacker_wl']
        jumps = s['Read_Bypasses'] + s['Write_Bypasses']
        if (min(s.values()) < 0 or s['Positive_Slack'] > s['Reads'] + s['Writes']
                or bool(jumps) != bool(s['Spent_ns']) or (jumps and not s['Positive_Slack'])):
            raise ValueError(f'{other}: inconsistent slack accounting')
        print(path.parents[1].relative_to(cases), 'GC', run['gc_executions'], s)


if __name__ == '__main__':
    if not sys.argv[1:]:
        raise SystemExit('Usage: check_slacker_wl.py REPLAY_DIRECTORY ...')
    for directory in sys.argv[1:]:
        check(directory)
