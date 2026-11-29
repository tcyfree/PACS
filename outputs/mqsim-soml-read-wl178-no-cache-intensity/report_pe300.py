from statistics import median

from run_pe300 import FACTORS, MODES, OUTPUT, read
from scale_traces import file_sha256


METRICS = (
    ('average_write_latency_ms', '平均写延迟'),
    ('p99_write_latency_ms', '写 P99 延迟'),
    ('p999_write_latency_ms', '写 P99.9 延迟'),
)
LABELS = {'baseline': 'Baseline', 'lepa': 'LEPA', 'pacs-nowl': 'PACS-NoWL', 'pacs-full': 'PACS-Full'}


def percent(value):
    if value == 0:
        return '0%'
    digits = 3 if abs(value) < 0.01 else 2
    return f'{value:+.{digits}f}%'


def change(case, reference, metric):
    return 100 * (case['latency'][metric] / reference['latency'][metric] - 1)


def changes(data, factor, mode, reference, metric):
    policies = [trace['factors'][str(factor)]['policies'] for trace in data['per_trace'].values()]
    return [change(case[mode], case[reference], metric) for case in policies]


def table(head, rows, labels=1):
    separator = ['---'] * labels + ['---:'] * (len(head) - labels)
    return ['| ' + ' | '.join(row) + ' |' for row in (head, separator, *rows)]


def write_report(data, old):
    settings = data['settings']
    doc = [
        '# P/E 300 的七倍率写延迟对照', '',
        f"{data['trace_count']} 条 trace，{data['run_count']} 组新回放。4 通道、16 KiB TLC，关闭写缓存，PACS 使用 β=1。",
        f"P/E 300 模型的 256 项 tPROG 均值为 {settings['program_mean_ns']/1000:.6f} µs，"
        f"最小值为 {settings['program_min_ns']/1000:.3f} µs，最大值为 {settings['program_max_ns']/1000:.3f} µs。", '',
        '每个百分比先将同一条 trace、同一倍率下的该策略延迟除以 LEPA 延迟并减 1，再取 16 条 trace 的中位数。负值表示延迟更低。', '',
    ]
    for metric, label in METRICS:
        rows = []
        for factor in FACTORS:
            cells = [percent(median(changes(data, factor, mode, 'lepa', metric))) for mode in MODES]
            rows.append([f'{factor}×', *cells])
        doc += [f'## {label}', '', *table(['请求间隔倍率', *[LABELS[mode] for mode in MODES]], rows), '']

    doc += ['## PACS-Full 相对 LEPA 与上一轮的对照', '',
            '每格从上一轮 WL 时延表的结果过渡到 P/E 300 时延表的结果。', '']
    rows = []
    for factor in FACTORS:
        row = [f'{factor}×']
        for metric, _ in METRICS:
            before = median(changes(old, factor, 'pacs-full', 'lepa', metric))
            after = median(changes(data, factor, 'pacs-full', 'lepa', metric))
            row.append(f'{percent(before)} → {percent(after)}')
        wins = [sum(value < 0 for value in changes(batch, factor, 'pacs-full', 'lepa', METRICS[0][0]))
                for batch in (old, data)]
        row.append(f'{wins[0]}/16 → {wins[1]}/16')
        rows.append(row)
    doc += table(['请求间隔倍率', *(label for _, label in METRICS), '平均写低于 LEPA 的 trace 数'], rows)

    doc += ['', '## PACS-Full 相对 PACS-NoWL', '',
            '两种 PACS 使用相同的 NAND 时延表。PACS-NoWL 用全表均值预测，PACS-Full 用具体 WL 时延预测。', '']
    rows = []
    for factor in FACTORS:
        cells = [percent(median(changes(data, factor, 'pacs-full', 'pacs-nowl', metric))) for metric, _ in METRICS]
        rows.append([f'{factor}×', *cells])
    doc += table(['请求间隔倍率', *(label for _, label in METRICS)], rows)

    for trace, block in data['per_trace'].items():
        doc += ['', f'## {trace}', '', '延迟单位为 ms，括号内为相对同倍率 LEPA 的变化。', '']
        rows = []
        for factor in FACTORS:
            policies = block['factors'][str(factor)]['policies']
            for mode in MODES:
                case = policies[mode]
                cells = [f"{case['latency'][metric]:.4f} ({percent(change(case, policies['lepa'], metric))})"
                         for metric, _ in METRICS]
                rows.append([f'{factor}×', LABELS[mode], *cells])
        doc += table(['倍率', '策略', *(label for _, label in METRICS)], rows, labels=2)
    (OUTPUT / 'comparison.md').write_text('\n'.join(doc) + '\n', encoding='utf-8')


if __name__ == '__main__':
    data = read(OUTPUT / 'metrics.json')
    manifest = read(OUTPUT / 'experiment.json')
    old = OUTPUT / manifest['comparison_metrics']
    assert file_sha256(old) == manifest['comparison_sha256']
    assert (data['run_count'], data['trace_count'], data['factors']) == (448, 16, FACTORS)
    write_report(data, read(old))
