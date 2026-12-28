#!/usr/bin/env python3
"""nami_names: old names (Sweet*, kern.sweet_*, HakiosMetal, phone/hmetal/...) <-> NamiOS names (AGENTS.md "NamiOS names").

  nami_names.py NAME...            look a name up, either way (part of a name lists every match)
  nami_names.py --rewrite FILE...  replace old names in place; in tasks/*.md only the header and brief, never the result
                                   log (what ran then really had those names). Read the diff afterwards.
  nami_names.py --check [FILE...]  list old names left (without the new name on the same line) in the files agents read and run (default: the whole repo without
                                   its history: learnings, archived tasks, result logs, dated reports). Exit 1 if any.

`pa27 names ...` runs it. The table is nami-names.tsv, made from git history (the rename commits after
ios27-redfin-pre-namios): kind, old, new. track.py uses now() to put today's name next to old ones in `pa27 learnings`.

Only exact names are replaced. A bare `sweet_foo` is left alone: it is usually the C variable or source file, and those
keep their old names. So do log tags, boot-args and the sysctls in KEPT.
"""
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
TSV = os.path.join(HERE, 'nami-names.tsv')

# still the live names, on purpose (AGENTS.md "NamiOS names")
KEPT = {f'kern.sweet_venus_{x}' for x in ('on', 'kernel', 'hevc', 'hevc10')}

# built products and settings: pattern, new. The source files keep their names (sweetctl.c, SweetFPS.m) and so does the
# phone folder /var/local/sweetctl.
PRODUCTS = [
    (r'/var/local/bin/sweetctl\b', '/var/local/bin/namictl'),
    (r'(?<![\w/."-])sweetctl(?![\w/.-])', 'namictl'),
    (r'(?<![\w/."-])sweetctl(?=\.(?:\s|$))', 'namictl'),
    (r'(?<![\w.-])sweetfpcd(?![\w.-])', 'namifpcd'),
    (r'\bSweetFPS\.dylib\b', 'NamiFPS.dylib'),
    (r'\bSweetHaptics\.dylib\b', 'NamiHaptics.dylib'),
    (r'\bHakiosMetal(?=[A-Z][a-z])', 'NamiMetal'),        # HakiosMetalDevice, ...Heap; not the old HakiosMetalCA.m
    (r'\bHakiosMetal\b(?!\[|CA|\.m\b)', 'NamiMetal'),
    (r'\bkernel\.(development|release)\.sweet\b', r'kernel.\1.nami'),
    (r'\bMASTER\.arm64\.sweet\.MacOSX\b', 'MASTER.arm64.nami.MacOSX'),
    (r'\bMACHINE_CONFIG=SWEET\b', 'MACHINE_CONFIG=NAMI'),
    (r'\bSWEET\.h\b', 'NAMI.h'),
]

# files that name old things on purpose: --check skips them
ALLOWED = {
    'tools/agent/nami-names.tsv', 'tools/agent/nami_names.py', 'tools/agent/test_nami_names.py',
    'docs/namios-architecture.md',          # the before/after table and the cutover history
    'docs/gpu-driver-audit-2026-12.md',     # a dated report
    'docs/tools.md',                        # made from the tools' own headers (tools-doc.py)
    'tools/agent/state.py', 'tools/agent/namistate.sh',         # recognise old files still on the phone
    'tools/agent/subsystems.toml', 'tools/agent/secret-scan.py', 'tools/agent/ctx.py',  # branches from before the rename
    'tools/agent/localbuild/build.sh', 'tools/agent/track.py',
    'tools/agent/mkimage.py', 'tools/agent/irq-pc.py', 'tools/agent/pwr-drain.sh',      # kernel builds from before it
    'tools/agent/spindump-sym.py', 'tools/agent/wake-top.sh', 'tools/agent/phone-agent.sh', 'tools/agent/nami-prof.py',
    'tools/agent/session-analyse.py', 'tools/agent/hand-trace.py',      # the driver's klog tag is still HakiosMetal[
    'metal/core/c_api.cpp', 'tools/agent/prof/tsample-sym.py',
    'metal/compiler/air/nir_air.h',         # part of the shader-cache key: an edit makes every phone recompile
    'CREDITS.md',                           # HakiOS's own HakiosMetal
    'tasks/SYS-04.md',                      # its branch has rewritten the brief: an edit here only makes a conflict
    'tools/agent/test_hk05.py', 'tools/agent/test_agt07.py', 'tools/agent/test_agt09.py',
}
# single old names that are right where they are (owner, 2026-12-28); any other old name in these files still counts
ALLOWED_HERE = {
    ('.gitignore', 'phone/hmetal/redfin'),                      # build output left by worktrees from before the rename
    ('installer/tests/test_report.py', 'kern.sweet_shimlog'),   # a kernel log line as phones with older kernels print it
}
HISTORY = re.compile(r'^(docs/learnings/|tasks/archive/|tasks/INDEX\.md$|tasks/.*\.patch$|tools/hooks/|xnu/|state/|private/)')
LOG = '## Result log'
HINT = re.compile(r'sweet|hakios|hmetal|redwood|flame|MiniIO', re.I)       # every old name has one of these: skip other lines fast


def table():
    """[(kind, old, new)]"""
    rows = []
    for line in read(TSV).splitlines():
        if line.strip() and not line.startswith('#'):
            rows.append(tuple(line.split('\t')))
    return rows


def _short(p):
    return p[len('xnu/src/'):] if p.startswith('xnu/src/') else p


class Names:
    def __init__(self):
        self.rows = table()
        self.sys = {o: n for k, o, n in self.rows if k == 'sysctl' and o not in KEPT}
        self.cls = {o: n for k, o, n in self.rows if k == 'class'}
        self.paths = {}
        for k, o, n in self.rows:
            if k == 'path':
                self.paths[_short(o)] = _short(n)
                if o.startswith('xnu/'):        # `SweetSurface.*`, "SweetSurface" without its extension
                    self.paths.setdefault(os.path.splitext(_short(o))[0], os.path.splitext(_short(n))[0])
        # longest first; with or without what follows the folder
        dirs = [(o.rstrip('/'), n.rstrip('/')) for k, o, n in self.rows if k == 'dir'] + [('phone/hmetal', 'metal')]
        self.dirs = {o for o, _ in dirs}

        def alt(d):
            return '|'.join(re.escape(x) for x in sorted(d, key=len, reverse=True))
        self.rules = [
            (re.compile(r'\bkern\.sweet_\w+'), lambda m: self.sys.get(m[0], m[0])),
            (re.compile(r'\bkern\.sweet_\*'), 'nami.*'),
            # sweet_foo=3: a setting, not the C variable
            (re.compile(r'(?<![\w./])sweet_\w+(?=\s?=\s?\d)'), lambda m: self.sys.get('kern.' + m[0], m[0])),
            (re.compile(rf'(?<!\w)({alt(self.paths)})(?!\w)'), lambda m: self.paths[m[1]]),
            *((re.compile(rf'(?<!\w){re.escape(o)}(?![\w-])'), n) for o, n in dirs),
            # a class, not the source file of the same name
            (re.compile(rf'(?<![\w/.])({alt(self.cls)})(?!\w|\*|\.(?:cpp|c|h|o|mm?|\*|\{{))'), lambda m: self.cls[m[1]]),
            *((re.compile(p), n) for p, n in PRODUCTS),
        ]

    def new(self, text):
        """TEXT with every old name replaced"""
        for rx, to in self.rules:
            text = rx.sub(to, text)
        return text

    def now(self, text):
        """TEXT with ` [now NEW]` after each old name (its first use): for records that must not be edited"""
        spans, seen = [], set()
        for rx, to in self.rules:
            for m in rx.finditer(text):
                new = to(m) if callable(to) else m.expand(to)
                if new != m[0] and not any(m.start() < e and s < m.end() for s, e, _ in spans):
                    spans.append((m.start(), m.end(), new))
        out, at = [], 0
        for s, e, new in sorted(spans):
            old = text[s:e]
            if old in self.dirs:        # a folder: annotate after the whole path it starts
                tail = re.match(r'/(?:[\w./+-]*[\w/])?', text[e:])
                if tail:
                    e, new, old = e + tail.end(), new + tail[0], old + tail[0]
            if old in seen or s < at:
                continue
            seen.add(old)
            out += [text[at:e], f' [now {new}]']
            at = e
        return ''.join(out) + text[at:]

    def left(self, text):
        """[(line number, old, new)]"""
        out = []
        for i, line in enumerate(text.splitlines(), 1):
            if not HINT.search(line):
                continue
            for rx, to in self.rules:
                for m in rx.finditer(line):
                    new = to(m) if callable(to) else m.expand(to)
                    if new != m[0] and new not in line:
                        out.append((i, m[0], new))
                line = rx.sub(to, line)         # count a name once, by the first rule that knows it
        return out


def split_task(path, text):
    """-> (the part that is instructions, the part that is a record)"""
    if not re.search(r'(^|/)tasks/[A-Z]{2,4}-\d{2}[a-z]?\.md$', os.path.abspath(path)):
        return text, ''
    if re.search(r'^\| State \| done', text, re.M):         # a closed task is a record as a whole
        return '', text
    if LOG in text:
        i = text.index(LOG)
        return text[:i], text[i:]
    return text, ''


def read(path):
    try:
        with open(path, encoding='utf-8') as f:
            return f.read()
    except (UnicodeDecodeError, IsADirectoryError, FileNotFoundError):
        return None


def check(files=None):
    """[(file, line, old, new)] in FILES, or in every tracked file that is not history"""
    names, out = Names(), []
    if not files:
        ls = subprocess.run(['git', '-C', REPO, 'ls-files'], capture_output=True, text=True).stdout.split('\n')
        files = [os.path.join(REPO, f) for f in ls if f and not HISTORY.match(f) and f not in ALLOWED]
    for f in files:
        text = read(f)
        if text is not None:
            rel = os.path.relpath(f, REPO)
            out += [(rel, i, o, n) for i, o, n in names.left(split_task(f, text)[0]) if (rel, o) not in ALLOWED_HERE]
    return out


def main(argv):
    if not argv or argv[0] in ('-h', '--help'):
        print(__doc__)
        return 0
    if argv[0] == '--check':
        bad = check(argv[1:])
        for f, i, o, n in bad:
            print(f'{f}:{i}: {o} -> {n}')
        print(f'{len(bad)} old names' if bad else 'no old names left')
        return 1 if bad else 0
    names = Names()
    if argv[0] == '--rewrite':
        for f in argv[1:]:
            text = read(f)
            if text is None:
                print(f'{f}: not a text file')
                continue
            head, log = split_task(f, text)
            new = names.new(head) + log
            if new != text:
                with open(f, 'w', encoding='utf-8') as out:
                    out.write(new)
            print(f'{f}: {"rewritten" if new != text else "nothing to change"}')
        return 0
    rc = 0
    for q in argv:
        bare = q.replace('kern.', '').lower()
        hits = [r for r in names.rows if r[1] == q or r[2] == q] or \
               [r for r in names.rows if bare in r[1].lower() or q.lower() in r[2].lower()]
        for k, o, n in hits:
            print(f'{k:<7} {o} -> {n}' + ('   (the old name is still the live one)' if o in KEPT else ''))
        if not hits:
            new = names.new(q)
            print(f'name    {q} -> {new}' if new != q else f'{q}: not renamed (or not a name from before NamiOS)')
            rc = rc or (new == q)
    return int(rc)


if __name__ == '__main__':
    try:
        sys.exit(main(sys.argv[1:]))
    except BrokenPipeError:
        sys.exit(0)
