#!/usr/bin/env python3
"""Summarize a checkpoint or completed benchmark JSON into Markdown."""
import json
from pathlib import Path
import sys


def print_configuration_table(runs):
    print('| 阶段 | 模式 | bytes | 线程/接收者 | 窗口 | 目标/s | 实测/s | p50/p95/p99 µs | 发送/接收 | 通过 |')
    print('|---|---|---:|---:|---:|---:|---:|---|---|---|')
    for run in runs:
        config = run['config']
        result = run.get('result', {})
        latency = '/'.join(f"{result.get(key, 0):.0f}" for key in ('p50_us', 'p95_us', 'p99_us'))
        print(
            f"| {run['label']} | {config['mode']} | {config['bytes']} | "
            f"{config['threads']}/{config['peers']} | {config['window']} | {config['rate']} | "
            f"{result.get('messages_per_second', 0):.0f} | {latency} | "
            f"{result.get('sent', 0)}/{result.get('received', 0)} | {run['pass']} |"
        )


def print_integrity_summary(runs):
    print('## 完整性与清理\n')
    for key in ('sent', 'received', 'corrupt', 'duplicates', 'gaps'):
        total = sum(run.get('result', {}).get(key, 0) for run in runs)
        print(f'- {key}: {total}')
    failures = sum(not run['pass'] for run in runs)
    leaks = sum(len(run['leaked_queues']) for run in runs)
    print(f'- 已结束配置数：{len(runs)}；失败数：{failures}。')
    print(f'- 残留已观察临时队列：{leaks}。\n')


def average(items, key):
    return sum(item[key] for item in items) / len(items) if items else 0


def print_soak_resources(run):
    duration = run['config']['seconds']
    samples = [
        sample for sample in run['samples']
        if sample['process'] and sample['process']['rss_kib'] > 0
        and 30 <= sample['seconds'] <= duration
    ]
    if not samples:
        return
    early = [sample['process'] for sample in samples if sample['seconds'] <= 90]
    late = [sample['process'] for sample in samples if sample['seconds'] >= duration - 60]
    first, last = samples[0], samples[-1]
    elapsed = last['seconds'] - first['seconds']
    cpu = (last['process']['cpu_seconds'] - first['process']['cpu_seconds']) / elapsed * 100
    fds = [sample['process']['fds'] for sample in samples]
    threads = [sample['process']['threads'] for sample in samples]
    print(
        f"- {run['config']['mode']}: 平均CPU {cpu:.1f}%（100%=单核）；"
        f"RSS早期/末期均值 {average(early, 'rss_kib'):.0f}/{average(late, 'rss_kib'):.0f} KiB；"
        f"FD范围 {min(fds)}–{max(fds)}；线程范围 {min(threads)}–{max(threads)}；"
        f"最终观察unacked={run['drain_unacked']}。"
    )


def print_report(report):
    print('# RabbitMQ 压测结果\n')
    print(
        f"Broker: {report['broker_version']}；开始：{report['started']}；"
        f"结束：{report.get('finished', '运行中')}；整体通过：{report.get('pass', '待定')}。\n"
    )
    print_configuration_table(report['runs'])
    print('\n速率0表示不限速；广播接收计数为所有订阅者之和。延迟为每64条采样、最多保留最近65536个样本的分位数。每组单独建立连接，吞吐不包括建连及结束后6秒指标观察。\n')
    print_integrity_summary(report['runs'])
    print('## 混合稳定性资源\n')
    for run in report['runs']:
        if run['label'] == 'mixed-soak':
            print_soak_resources(run)
    print('\n资源每2秒采样。broker资源原始值包含本机其他流量，不能完全归因于本测试。通过标准是完整交付、无损坏/重复/序号缺口、最终unacked归零、观察到的临时队列清理；吞吐不设预先门槛。该结果不覆盖未开发的上层图、故障注入或长时重连测试。')


def main():
    print_report(json.loads(Path(sys.argv[1]).read_text()))


if __name__ == '__main__':
    main()
