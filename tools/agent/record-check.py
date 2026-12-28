#!/usr/bin/env python3
"""Does state/redfin.toml still say what finished tasks left on the phone? (SYS-49; the owner's PC only)

`pa27 put` records every test install in PF/state/temp-overrides.json and `pa27 flashed` the boot slot. When a task is
done and its files stay on the phone, they belong in state/redfin.toml. Otherwise the record is wrong for everything that reads it:
`state apply` would put the older file back. This lists what is missing. It reads files only and never asks the phone.

  record-check.py [--ref REF]     exit 1 when the record in REF (default HEAD) is behind; 0 without that data (another PC)
"""
import argparse
import json
import os
import re
import subprocess
import sys
import tomllib
from datetime import datetime

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
MANIFEST = 'state/redfin.toml'


def git(*args):
    r = subprocess.run(['git', '-C', ROOT, *args], capture_output=True, text=True)
    return r.stdout if r.returncode == 0 else ''


def load_json(path):
    try:
        with open(path) as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def recorded(manifest):
    """{path on the phone: sha256} of every file and bundle member in the manifest."""
    out = {f['path']: f.get('sha256') for f in manifest.get('file', [])}
    for b in manifest.get('bundle', []):
        out.update({f"{b['path']}/{name}": sha for name, sha in b.get('files', {}).items()})
    return out


def behind(manifest, overrides, flashed, task_done, recorded_at):
    """Messages for what the manifest misses. task_done(ID) -> bool, recorded_at(sha) -> unix time it entered the manifest."""
    out = []
    image = manifest.get('flashed', {}).get('image')
    if flashed.get('image') and flashed['image'] != image:
        out.append(f"[flashed] says {image}, but {flashed['image']} was flashed: pa27 flashed {flashed['image']} --manifest FILE")
    want = recorded(manifest)
    for key, o in overrides.items():
        path = key[5:] if key.startswith('file:') else None
        task = (o.get('actor') or '').split('/')[0]
        # only files the manifest manages, left by a finished task; other test files are not part of the record
        if want.get(path) in (None, o['value']) or not task_done(task):
            continue
        if recorded_at(want[path]) > datetime.fromisoformat(o['at'].replace('Z', '+00:00')).timestamp():
            continue   # the record is the newer of the two
        out.append(f"{path}: {task} (done) installed {o['value'][:12]} on {o['at'][:10]}, the record has {want[path][:12]}")
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--ref', default='HEAD')
    ref = ap.parse_args().ref
    pf = os.environ.get('PF27') or os.path.expanduser('~/ios27-redfin-data')
    overrides = load_json(os.path.join(pf, 'state', 'temp-overrides.json'))
    flashed = load_json(os.path.join(pf, 'state', 'flashed-boot.json'))
    text = git('show', f'{ref}:{MANIFEST}')
    if not text or not (overrides or flashed):
        return 0

    def task_done(task):
        if not re.fullmatch(r'[A-Z]+-\d+', task):
            return False
        page = git('show', f'{ref}:tasks/{task}.md') or git('show', f'{ref}:tasks/archive/{task}.md')
        return bool(re.search(r'^\| State \| done\b', page, re.M))

    def recorded_at(sha):
        return int(git('log', '-1', '--format=%ct', f'-S{sha}', ref, '--', MANIFEST).strip() or 0)

    msgs = behind(tomllib.loads(text), overrides, flashed, task_done, recorded_at)
    if not msgs:
        return 0
    print(f'record-check: {MANIFEST} ({ref[:10]}) is behind what is on the phone:')
    for m in msgs:
        print(f'  {m}')
    print('  Record it (pa27 keep KEY --manifest FILE, or edit the [[bundle]]) or undo it (pa27 revert KEY), then commit.')
    return 1


if __name__ == '__main__':
    sys.exit(main())
