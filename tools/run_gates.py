"""Run the required parity gates with bounded child processes."""
import argparse
import collections
import hashlib
import json
import math
import os
import pathlib
import shlex
import signal
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[1]
# Fixture partitions keep each fixture child inside the per-child bound even
# on slow runners: under full-plan load a child runs several times slower
# than standalone, so the split must be fine enough to keep that margin.
# 32 keeps the largest fixture child near 42 s standalone, which stays
# inside the 300 s bound even at a several-fold load slowdown, while
# keeping the fixed per-child overhead that eight shard slices must share
# small enough for the slowest slice to fit its invocation budget.
PARTITIONS = 32

# Balance hints: rough standalone seconds per plan row. They spread shard
# slices evenly (see sharded_plan); a stale hint only shifts rows between
# shards and never changes which rows run.
GATE_WEIGHTS = {
    'tools/catalog/check-catalog.mjs': 3,
    'tools/generate-kit-compat.mjs': 2,
    'parity/check_func_bodies_differential.mjs': 4,
    'parity/check_frontend.mjs': {
        'tokens': 2, 'ast': 3, 'validated': 11, 'expanded': 29,
        'graph': 25, 'graph-normalized': 26,
    },
    'parity/check_wgsl.mjs': 7,
    'parity/check_uniforms.mjs': 5,
    'parity/check_backend.mjs': 21,
    'parity/check_js_math.mjs': 6,
    'parity/check_pipeline.mjs': 99,
    'parity/check_registry.mjs': 3,
    'parity/check_midi_state.mjs': 3,
    'parity/check_audio_state.mjs': 2,
    'parity/check_obj_parser.mjs': 11,
}
SUITE_WEIGHTS = {
    'edge_transform.json': 15, 'edge_unparser.json': 16,
    'sync_stable_1_5_11.json': 14, 'fixtures_format_value.json': 84,
    'reference-tests.json': 17, 'test_transform.json': 9,
}
FIRST_SHARD_LEAD = 60.0
DEFAULT_SUITE_WEIGHT = 4
# Fixture child cost per group: fixed startup plus seconds per fixture file.
FIXTURE_WEIGHTS = {'dsl-tools': (4.0, 0.5), 'program-state': (5.0, 0.2)}


def effective_cpus():
    """Concurrent CPU budget: the cgroup quota when set, else the core count.

    A runner can expose many cores while its cgroup grants far fewer, so
    sizing the pool from os.cpu_count alone oversubscribes the quota and
    stalls children in throttle windows. Prefer the quota; fall back to the
    cgroup v1 files and finally the core count.
    """
    cgroup = pathlib.Path('/sys/fs/cgroup')
    try:
        quota, period = (cgroup / 'cpu.max').read_text(encoding='utf-8').split()[:2]
        if quota != 'max' and int(quota) > 0 and int(period) > 0:
            return max(1.0, int(quota) / int(period))
    except (OSError, ValueError):
        pass
    try:
        quota = int((cgroup / 'cpu/cpu.cfs_quota_us').read_text(encoding='utf-8').strip())
        period = int((cgroup / 'cpu/cpu.cfs_period_us').read_text(encoding='utf-8').strip())
        if quota > 0 and period > 0:
            return max(1.0, quota / period)
    except (OSError, ValueError):
        pass
    return float(os.cpu_count() or 2)


def bounded(command, seconds=300, env=None):
    if not math.isfinite(seconds) or not 0 < seconds <= 300:
        raise ValueError('gate timeout must be positive and at most 300 seconds')
    started = time.monotonic()
    words = [str(word) for word in command]
    line = shlex.join(words)
    # Giant echoed commands can wedge the runner's output capture when the
    # stream stalls; keep the echoed start line short.
    if len(line) > 400:
        shown = 0
        kept = []
        for word in words:
            width = len(shlex.quote(word)) + 1
            if shown + width > 400:
                break
            kept.append(word)
            shown += width
        line = shlex.join(kept) + f' ... [truncated, {len(words)} args, {len(line)} chars]'
    print('[gate] start: ' + line, flush=True)
    windows = os.name == 'nt'
    process = subprocess.Popen(command, env=env, start_new_session=not windows,
                               creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if windows else 0)
    try:
        result = process.wait(timeout=seconds)
    except subprocess.TimeoutExpired:
        if windows:
            subprocess.run(['taskkill', '/PID', str(process.pid), '/T', '/F'], check=True,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=5)
        else:
            os.killpg(process.pid, signal.SIGKILL)
        process.wait()
        print('[gate] timeout: child process group stopped', flush=True)
        result = 124
    print(f'[gate] end: exit={result} seconds={time.monotonic() - started:.3f}', flush=True)
    return result


def fixture_ids(root, generator):
    files = [str(root / directory / path.name)
             for directory in generator['dirs']
             for path in sorted((root / directory).glob('*.dsl'))]
    if not files or len(files) != len(set(files)):
        raise ValueError('fixture discovery must contain unique files')
    return files


def valid_receipt(path, expected):
    try:
        return json.loads(path.read_text(encoding='utf-8')) == expected
    except (OSError, ValueError):
        return False


def head_id():
    result = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=str(ROOT),
                            capture_output=True, text=True, timeout=30)
    head = result.stdout.strip()
    return head if result.returncode == 0 and head else ''


def receipt_key(row, head):
    if row.get('partition') is not None:
        # Partition commands carry a per-run temporary path; key on the stable
        # inputs instead: the mode, the suite, the partition and its inputs.
        inputs = hashlib.sha256('\n'.join(row['fixture_ids']).encode()).hexdigest()
        stable = f'{head}|{row["group"]}|{row["suite"].name}|{row["partition"]}|{inputs}'
    else:
        stable = f'{head}|{shlex.join(map(str, row["command"]))}'
    return stable


def receipt_path(directory, row, head):
    return directory / (hashlib.sha256(receipt_key(row, head).encode()).hexdigest() + '.json')


def receipt_body(row, head):
    if row.get('partition') is not None:
        # Partition commands carry a per-run temporary path; store only the
        # stable identity so a later run can recognize the retained receipt.
        return {'head': head, 'group': row['group'], 'suite': row['suite'].name,
                'partition': row['partition'], 'fixture_ids': row['fixture_ids'], 'exit': 0}
    return {'head': head, 'command': [str(part) for part in row['command']], 'exit': 0}


def program_shard(root, index, count):
    """Deterministic disjoint program shard; the union covers every program."""
    files = []
    for directory in ('programs', 'corpus', 'coverage', 'timed', 'curated'):
        d = root / 'parity' / directory
        files += sorted(str(p) for p in d.glob('*.dsl'))
    if not files:
        raise ValueError('program discovery must find files')
    return files[index::count]


def gate_plan(root, temporary):
    build = os.environ.get('NM_BUILD_DIR', str(root / 'build'))
    commands = [
        ['tools/catalog/fetch-catalog.mjs', '--cache', '.cache/catalog', '--offline'],
        ['tools/catalog/check-catalog.mjs', build + '/catalog'],
        # The export kit's effect list follows the locked catalog.
        ['tools/generate-kit-compat.mjs', '--check'],
        # The README's tracking statement follows the locked release too.
        [sys.executable, 'tools/check-readme-lock.py'],
        ['parity/check_func_bodies_differential.mjs'],
        # One child per stage: the six stages together exceed the 300 s
        # bound, and every stage covers the same full program set.
        *[['parity/check_frontend.mjs', stage]
          for stage in ('tokens', 'ast', 'validated', 'expanded', 'graph', 'graph-normalized')],
        # The --isolated stages are the slowest; two disjoint program shards
        # each keep every child inside the bound with the same total coverage.
        *[[f'parity/check_frontend.mjs', stage, '--isolated', '--programs',
           *program_shard(root, index, 2)]
          for stage in ('validated', 'expanded', 'graph') for index in (0, 1)],
        *[[f'parity/check_{name}.mjs'] for name in (
            'wgsl', 'uniforms', 'backend', 'js_math', 'pipeline', 'registry',
            'midi_state', 'audio_state', 'obj_parser')],
    ]
    plan = []
    for command in commands:
        # The README check runs under Python directly; every other gate is a
        # Node script. The check may fetch the history its anchor needs, so
        # it runs serially before the pool like the catalog fetch.
        if command[0] == sys.executable:
            plan.append({'group': 'gate', 'serial': True,
                         'command': list(command)})
        else:
            plan.append({'group': 'gate', 'command': ['node', *command]})
    # The catalog fetch populates the offline cache; keep it ahead of the pool.
    plan[0]['serial'] = True
    for mode, key, checker in (
            ('dsl-tools', 'cases', 'check_dsl_tools.mjs'),
            ('program-state', 'scenarios', 'check_program_state.mjs')):
        for suite in sorted((root / 'parity' / mode).glob('*.json')):
            content = json.loads(suite.read_text(encoding='utf-8'))
            if suite.name != 'fixtures.json':
                plan.append({'group': mode, 'suite': suite, 'partition': None,
                             'command': ['node', 'parity/' + checker, str(suite)]})
                continue
            generators = content[key]
            if len(generators) != 1 or generators[0].get('generate') != 'fixtures':
                raise ValueError('fixture partition suite has an unexpected shape')
            files = fixture_ids(root, generators[0])
            groups = [files[index::PARTITIONS] for index in range(PARTITIONS)]
            if collections.Counter(item for group in groups for item in group) != collections.Counter(files):
                raise ValueError('fixture partitions do not cover the exact input set')
            for index, selected in enumerate(groups):
                directory = temporary / mode / str(index)
                directory.mkdir(parents=True)
                partitioned = json.loads(suite.read_text(encoding='utf-8'))
                partitioned[key][0]['partition'] = {'index': index, 'count': PARTITIONS}
                path = directory / suite.name
                path.write_text(json.dumps(partitioned), encoding='utf-8')
                plan.append({'group': mode, 'suite': path, 'partition': index,
                             'fixture_ids': selected, 'receipt': directory / 'fixtures-read.json',
                             'command': ['node', 'parity/' + checker, str(path)]})
    return plan


def gate_row(row, seconds, receipts, head):
    """Run one plan row; a passing fixture partition must cover its inputs.

    A retained receipt records a passing child bound to this exact head and
    inputs; the child is skipped while that receipt stays valid."""
    path = receipt_path(receipts, row, head) if head else None
    expected = receipt_body(row, head)
    if path is not None and valid_receipt(path, expected):
        print('[gate] skip (retained receipt): ' + shlex.join(map(str, row['command'])), flush=True)
        return 0
    env = dict(os.environ)
    env.pop('NM_GATE_FIXTURE_REPORT', None)
    if row.get('partition') is not None:
        env['NM_GATE_FIXTURE_REPORT'] = str(row['receipt'])
    result = bounded(row['command'], seconds, env)
    if result:
        return result
    if row.get('partition') is not None:
        if not valid_receipt(row['receipt'], row['fixture_ids']):
            print('[gate] failed: fixture coverage receipt does not match selected inputs', file=sys.stderr)
            return 1
        print(f'[gate] fixture coverage: {row["group"]} partition={row["partition"]} '
              f'files={len(row["fixture_ids"])}', flush=True)
    if path is not None:
        try:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(json.dumps(expected), encoding='utf-8')
        except OSError as error:
            print(f'[gate] receipt not retained: {error}', file=sys.stderr)
    return 0


def run_plan(plan, jobs, seconds, receipts, head):
    """Run the plan with a bounded worker pool so the whole coverage fits the
    bounded execution budget. Every child keeps its own per-gate timeout."""
    import concurrent.futures
    if jobs < 1:
        raise ValueError('gate worker count must be positive')
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        futures = []
        for row in plan:
            if row.get('serial'):
                # Serial rows run before the pool so the pool sees their cache.
                result = gate_row(row, seconds, receipts, head)
                if result:
                    return result
                continue
            futures.append(pool.submit(gate_row, row, seconds, receipts, head))
        failure = 0
        for future in futures:
            try:
                result = future.result()
            except concurrent.futures.CancelledError:
                continue
            if result and not failure:
                failure = result
                for pending in futures:
                    pending.cancel()
        return failure


def row_weight(row):
    """Balance hint in rough standalone seconds; see GATE_WEIGHTS."""
    if row.get('partition') is not None:
        fixed, per_file = FIXTURE_WEIGHTS[row['group']]
        return fixed + per_file * len(row['fixture_ids'])
    command = row['command']
    if command[0] == 'tools/check-readme-lock.py':
        return 2
    weight = GATE_WEIGHTS.get(command[0], 4)
    if command[0] == 'parity/check_frontend.mjs':
        stage = command[1]
        weight = weight.get(stage, 25)
        if '--isolated' in command:
            # Isolated stages run half the programs and cost near 0.6x.
            weight *= 0.6
    if row.get('group') in ('dsl-tools', 'program-state'):
        return SUITE_WEIGHTS.get(row['suite'].name, DEFAULT_SUITE_WEIGHT)
    return weight


def sharded_plan(plan):
    """Split the plan across parallel shard invocations.

    NM_SHARD_COUNT and NM_SHARD_INDEX name one shard of the plan; together
    the shards cover every plan row exactly once. When either variable is
    unset the full plan runs unchanged. Serial rows run in every shard so
    each shard builds its offline catalog cache before its pool starts.

    Rows pack longest-first onto the currently lightest shard, so the
    slowest runner's per-shard budget holds for every shard, not just on
    average.
    """
    count = os.environ.get('NM_SHARD_COUNT', '')
    index = os.environ.get('NM_SHARD_INDEX', '')
    if not count or not index:
        return plan
    count, index = int(count), int(index)
    if not 2 <= count <= 8 or not 0 <= index < count:
        raise ValueError('shard index must fall inside a shard count of 2 to 8')
    serial = [row for row in plan if row.get('serial')]
    rest = list(enumerate(row for row in plan if not row.get('serial')))
    shards = [[] for _ in range(count)]
    loads = [0.0] * count
    loads[0] = FIRST_SHARD_LEAD
    for original, row in sorted(rest, key=lambda item: (-row_weight(item[1]), item[0])):
        target = min(range(count), key=lambda shard: (loads[shard], shard))
        shards[target].append((original, row))
        loads[target] += row_weight(row)
    # Plan order inside each shard keeps receipts and logs stable.
    return serial + [row for _, row in sorted(shards[index])]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--timeout-seconds', type=float, default=300)
    parser.add_argument('--jobs', type=int, default=int(os.environ.get('NM_GATE_JOBS', '0')) or
                        min(8, math.floor(effective_cpus())))
    parser.add_argument('--receipts', type=str,
                        default='' if os.environ.get('NM_GATE_FRESH') else str(ROOT / '.cache' / 'gates'))
    parser.add_argument('--run', nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if os.environ.get('NM_SHARD_COUNT') and os.environ.get('NM_SHARD_INDEX') and args.jobs < 2:
        # A shard slice holds an eighth of the full plan, so the quota-sized
        # pool can take a second worker without the full-plan throttle
        # stalls the quota sizing guards against.
        args.jobs = 2
    if not math.isfinite(args.timeout_seconds) or not 0 < args.timeout_seconds <= 300:
        parser.error('timeout must be positive and at most 300 seconds')
    if args.run is not None:
        if not args.run:
            parser.error('--run requires a command')
        return bounded(args.run, args.timeout_seconds)
    head = head_id() if args.receipts else ''
    receipts = pathlib.Path(args.receipts) if args.receipts else None
    with tempfile.TemporaryDirectory(prefix='nm-gates-') as directory:
        plan = sharded_plan(gate_plan(ROOT, pathlib.Path(directory)))
        return run_plan(plan, args.jobs, args.timeout_seconds,
                        receipts or pathlib.Path(directory), head)


if __name__ == '__main__':
    raise SystemExit(main())
