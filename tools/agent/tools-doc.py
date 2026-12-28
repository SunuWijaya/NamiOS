#!/usr/bin/env python3
"""Make docs/tools.md: every script and phone program of the repo, grouped by what it is for.

  python3 -I tools/agent/tools-doc.py [--check]

The descriptions come from the first sentence of each file's docstring or header comment: to change one, change the
file. The groups are the GROUPS table below: add a new tool there. --check writes nothing and exits 1 when a tool has no
group or no description, a group names a file that is gone, or the committed page differs (validate-repo.py runs it).
Only files in the checkout are read, so every clone makes the same page.
"""
import ast
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = os.path.join(ROOT, 'docs', 'tools.md')

# (title, what the group is, files). A folder prefix ending in ':' applies to the names after it.
GROUPS = [
    ('Read a saved log, trace or dump', 'They read files you already have, so they work without `pa27` and without a phone.', '''
        tools/agent/: logdigest.py scanout-agg.py fps-parse.py gpu-owners.py pace-k5.py nfc-oslog.sh spindump-sym.py
        nami-trace.py nami-cpu.py irq-pc.py io-attrib.py wake-lat.py swtr-syscalls.py swtr-reduce.py swtr_perfetto.py
        frame-causes.py frames-export.py anim-settle.py session-analyse.py fatx.py
        tools/agent/prof/: bb-frame.py tsample-sym.py tsample-top.py
        tools/: soc-args.py fdt.py hfsx.c'''),
    ('Look at a running phone', 'They reach the phone through `pa27` or the command server.', '''
        tools/agent/: klog.py klog-tail.py lastlog.sh netlog-rx.py crashdump.py pstk.py wake-top.sh pmu.py nami-prof.py
        mdp-layers.py fb-shot.py hand-trace.py labtrace.sh pa-session.sh touch-replay.py twrp-hfs.py pwr-drain.sh
        namistate.sh sym-setup.sh bt-spike.sh usb-wedge-repro.sh nfc-on.sh install-modem-rfc.sh
        tools/agent/sweetmon/: collector.py fakephone.py e2e-test.sh
        tools/agent/prof/: boot-count.sh
        tools/: flame-cmd.py redfin-recon.sh redfin-backup.ps1'''),
    ('Benchmarks and A/B experiments', 'They drive the phone through a fixed script and compare results.', '''
        tools/agent/: redfin-fpsbench.sh bench-pace.py realuse-bench.py replay-bench.py transition-bench.py leg-ab.py
        sleep-ab.py exp-run.py exp-agg.py'''),
    ('GPU and shaders', '', '''
        tools/agent/: hm-trace.py hm-passes.py rd-summary.py
        tools/agent/prof/: prof.sh prof-an.py mainpass.py frame.py drawcost.py framecap.py repeats.py perfrun.sh
        texmatrix.sh mosaic.sh smoke.sh abshots.sh abshots-ctl.sh abshots-diff.py ir3sweep.sh ir3sweep.cpp
        ir3sweep-diff.py stagedis.cpp
        tools/: metallib.py
        tools/agent/re/: metal-api-gap.py'''),
    ('Programs that run on the phone: diagnostics', 'Built by `phone/tools/build.sh`.', '''
        phone/tools/: build.sh a2s.c dirtyprobe.c imgdump.c membw.c memlat.c memwarn.c mgask.c pdcread.c pdptest.c pimg.c
        pmem.c pmemsnap.c pstack.c psx.c pvm.c qmilisten.c scaleshift.c sctl.c simpin.c surfinuse.c sweetmon.c sweetstate.c
        sweettrace.c tprobe.c tsample.c autolock.m avplay.m dylibtest.m esptest.m hm3dtest.m icostress.m lsreg.m
        mic_test.m mpstest.m nettest.m openapp.m oslog.m oslogshow.m prefs.m scaletest.m scap.m scapburst.m uiprobe.m
        visiontest.m vtdecode.m vtenc_test.c'''),
    ('Programs that run on the phone: parts of the port', '', '''
        phone/tools/: imsdcm.c netsvc.m xtrafetch.m
        phone/namictl/: namictl.c build.sh
        phone/audio/: audio_plugin.c build.sh
        phone/bt/: bluetool.c build.sh
        phone/haptics/: SweetHaptics.m build.sh
        phone/fps/: SweetFPS.m heic_vt.c build.sh
        phone/ios27-shims/: sweet_backlight_shim.c sweet_cb_barrier.c sweet_mad_shim.c sweet_poster_shim.c build.sh
        phone/store/: runmobile.c sapd-wrap.c sweetfp.c sweetfpcd.c appleid-construct.m sweet_icloud_shim.m
        sweet_mescal_shim.m build.sh build-nac-deps.sh build-sap-deps.sh mkfpfixture.py'''),
    ('Build a kernel, kexts and a boot image', '', '''
        tools/agent/localbuild/: setup.sh build.sh lb.sh xnu.sh env.sh tc.py diag.sh
        tools/: build-device-kexts.py mk-nami-kext.py nami-kext-link.py mk-release.py build-site.py mkadt.py mkpayload.py lz4py.py
        gen-board.py fdt-to-device.py adt.py adt-mesa.py unpack_bootv2.py qemu-smoke.py
        tools/agent/: mkimage.py'''),
    ('Build the iOS root', '', '''
        tools/: mkios27root-wsl.sh mkapfs.py apfs-grow.py remotezip.py ios_profile.py dsc_reader.py dsc-relink.py
        fix-ios27-macho.py launchd-add-job.py launchd-fips-noverify.py
        tools/ios27root/: gen-launchd-plist.py
        tools/pacstrip/: pacstrip.c fips26.py
        tools/namitool/: namitool.c build.py'''),
    ('Check the repository', '', '''
        tools/: validate-repo.py layer-audit.py check-nami-abi.py xnu-diff-audit.py docs-gen.py
        tools/agent/: secret-scan.py nami_names.py tools-doc.py'''),
    ('The maintainer\'s setup', 'Parts of `pa27` and `ctx27`: task tracking, locks and shared state. Contributors do not need them. '
     '`pa27 help` and `ctx27 help` list the commands.', '''
        tools/agent/: pa phone-agent.sh ctx.py palock.py phonelog.py state.py record-check.py track.py train.py testrunner.py pa-cap.py
        pa-tidy.py pf-env.sh pf_env.py mirror-ios16-learnings.py gemini-watch.py'''),
]
FOLDERS = ('tools', 'tools/agent', 'tools/agent/prof', 'tools/agent/re', 'tools/agent/sweetmon', 'tools/agent/localbuild',
           'tools/ios27root', 'tools/pacstrip', 'tools/namitool', 'phone/tools', 'phone/namictl', 'phone/audio', 'phone/bt', 'phone/haptics',
           'phone/fps', 'phone/ios27-shims', 'phone/store')
EXT = ('.py', '.sh', '.ps1', '.c', '.m', '.cpp')
SKIP = {'phone/tools/venus_h264.c', 'tools/agent/sweetmon/lz4py.py'}    # a library file; a copy of tools/lz4py.py
ARG = re.compile(r"""\s*(\[(?:[^\[\]]|\[[^\]]*\])*\]|\([^)]*\)|"[^"]*"|<[^>]*>|\.{2,3}|\||[a-z]+(?=\s\|)|(?<=\|\s)[a-z]+|--?[A-Za-z]\S*|0x\w+|[\d,]+
                     |\S*\.(json|swtr|hmt|hmcap|txt|plist|png|tsv)\b|[A-Z][A-Z0-9_]*(=[A-Z]\w*)?(?=[\s:.|\[]|$))""", re.X)
KEEP_CASE = ('xnu', 'pa', 'pa27', 'iOS', 'sweetmon', 'hmbench5')


def grouped():
    """[(title, intro, [path, ...]), ...]"""
    out = []
    for title, intro, names in GROUPS:
        folder, paths = '', []
        for w in names.split():
            if w.endswith(':'):
                folder = w[:-1]
            else:
                paths.append(folder + w)
        out.append((title, intro, paths))
    return out


def tools():
    """Every script and program in FOLDERS (tests, build output and data files are left out)."""
    found = []
    for d in FOLDERS:
        for name in sorted(os.listdir(os.path.join(ROOT, d))):
            rel = f'{d}/{name}'
            if (name.endswith(EXT) or rel == 'tools/agent/pa') and rel not in SKIP and not name.startswith(('test_', '.')):
                found.append(rel)
    return found


def header(path):
    """The lines of a file's docstring or first comment block, without comment marks."""
    with open(path, encoding='utf-8', errors='replace') as f:
        text = f.read()
    if path.endswith('.py'):
        doc = ast.get_docstring(ast.parse(text))
        if doc:
            return doc.splitlines()
    out = []
    for line in text.splitlines()[:40]:
        s = line.strip()
        if s.startswith(('#!', '#include', '#import')) or re.match(r'^(/\*)?\W*(SPDX|Copyright)', s) or 'see CREDITS.md' in s:
            continue
        if s.startswith(('#', '//', '/*', '*')):
            out.append(re.sub(r'\*/$', '', re.sub(r'^(#+|//+|/\*+|\*+)', '', s)).strip())
        elif out and any(out):
            break
    return out


def describe(path):
    """The first sentence of a file's header, without the file name and its arguments."""
    lines = [l.strip() for l in header(path)]
    lines = [('' if re.fullmatch(r'[-=#* ]*', l) else l) for l in lines]
    base = os.path.basename(path)
    stem = os.path.splitext(base)[0]
    paras = [p.split('\n') for p in re.split(r'\n{2,}', '\n'.join(lines).strip('\n')) if p.strip()]
    for para in paras:
        # "name.py ARGS: what it does", "name - what", or a usage line on its own
        while para:
            m = re.match(rf'(python3 )?(\S*/)?({re.escape(base)}|{re.escape(stem)})(\.\w+)?(?=[:\s]|$)', para[0])
            if not m:
                break
            rest = para[0][m.end():]
            while (m := ARG.match(rest)):
                rest = rest[m.end():]
            rest = re.sub(r'^\s*(:|->|--?|—)\s*', '', rest).strip()
            if rest:
                para[0] = rest
                break
            para.pop(0)
        text = ' '.join(para).strip()
        if not text or re.match(r'(?i)usage\b', text):
            continue
        m = re.match(r'(.{25,}?(?<!\s\d)[.?])(\s|$)', re.sub(r'\b(e\.g|i\.e|vs|incl)\.', r'\1\0', text))
        text = (m[1] if m else text).replace('\0', '.')
        text = re.sub(r':? 1\. .*', '', text)     # a numbered list follows
        if len(text) > 200:
            cut = max([m.start() for m in re.finditer(r'[;:] | \(', text[:200])
                       if m.start() > 60 and text[:m.start()].count('(') == text[:m.start()].count(')')], default=0)
            text = text[:cut] if cut > 0 else text[:200].rsplit(' ', 1)[0].rstrip(',;(') + ' ...'
        first = text.split()[0].rstrip(',')
        return text if first in KEEP_CASE or not re.fullmatch(r"[a-z][a-z'-]*", first) else text[0].upper() + text[1:]
    return ''


def escape(text):
    """Table and Markdown characters outside `code`."""
    parts = text.replace('|', '/').split('`')
    parts[::2] = [re.sub(r'([*_<])', r'\\\1', t) for t in parts[::2]]
    return '`'.join(parts)


def problems():
    have, listed = set(tools()), [p for _, _, ps in grouped() for p in ps]
    out = [f'{p}: listed in GROUPS but gone' for p in listed if not os.path.exists(os.path.join(ROOT, p))]
    out += [f'{p}: in no group (add it to GROUPS in tools/agent/tools-doc.py)' for p in sorted(have - set(listed))]
    out += [f'{p}: in two groups' for p in sorted({p for p in listed if listed.count(p) > 1})]
    out += [f'{p}: no description in its header' for p in listed
            if os.path.exists(os.path.join(ROOT, p)) and not describe(os.path.join(ROOT, p))]
    return out


def make():
    out = ['# Tools', '',
           'Made by `tools/agent/tools-doc.py` from each file\'s own header: change the file, not this page, then run',
           '`python3 -I tools/agent/tools-doc.py`. Run a tool with `--help`, or read its header, for how to use it.', '']
    for title, intro, paths in grouped():
        out += [f'## {title}', '']
        out += [intro, ''] if intro else []
        out += ['| Tool | What it does |', '|---|---|']
        for p in paths:
            d = escape(describe(os.path.join(ROOT, p)))
            out.append(f'| [`{p}`](../{p}) | {d} |')
        out.append('')
    return '\n'.join(out)


def main():
    bad = problems()
    if bad:
        sys.exit('tools-doc: ' + '\n           '.join(bad))
    text = make()
    if '--check' in sys.argv:
        old = open(OUT).read() if os.path.exists(OUT) else ''
        sys.exit(0 if old == text else 'tools-doc: docs/tools.md is out of date (run python3 -I tools/agent/tools-doc.py)')
    tmp = OUT + '.new'
    open(tmp, 'w').write(text)
    os.replace(tmp, OUT)
    print('tools-doc: wrote docs/tools.md')


if __name__ == '__main__':
    main()
