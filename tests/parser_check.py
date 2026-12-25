#!/usr/bin/env python3
"""Check that csrc/fast.c builds the same trees as stock tree-sitter: parser_check.py CORPUS [SEED...]

Parses real files from CORPUS, then corrupted copies of them (truncated, spliced, with stray bytes), and
feeds every grammar text in other languages. Takes about a minute, mostly compiling.
"""
import glob, os, random, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
corpus, seeds = os.path.abspath(sys.argv[1]), [int(s) for s in sys.argv[2:]] or [1]
exts = [re.findall(r'"([^"]*)"', l.split('extensions:')[1].split(']')[0]) for l in open(root + '/langs.blood') if 'extensions:' in l]
JUNK = [b'{', b'}', b'(', b')', b'"', b"'", b'`', b'/*', b'\n', b'\r\n', b'\0', b'\xff', b'\xc3', b'\xf0\x9f\x98\x80', b'<', b'${', b'#', b'\\', b';', b'\xef\xbb\xbf', b'\t', b'if']
flags = '-O2 -DNDEBUG -w -Ivendor/tree-sitter/include -Ivendor/tree-sitter/src -Ivendor/tree-sitter-typescript/typescript/src'.split()

with tempfile.TemporaryDirectory() as tmp, ThreadPoolExecutor(5) as pool:
    def cc(args): subprocess.run(['clang', *flags, *args], cwd=root, check=True)
    srcs = ['csrc/shim.c', 'tests/parser_check.c'] + sorted(glob.glob('csrc/langs/*.c', root_dir=root))
    jobs, link = [], {}
    for name, extra in ('fast', []), ('stock', ['-DBSG_REFERENCE']):
        link[name] = []
        for s in srcs:
            o = f'{tmp}/{name}_{os.path.basename(s)}.o'
            link[name].append(o)
            jobs.append(extra + ['-c', s, '-o', o])
    list(pool.map(cc, jobs))
    for name in link: cc(link[name] + ['-o', f'{tmp}/{name}'])

    files = [[] for _ in exts]
    for d, dirs, names in os.walk(corpus):
        dirs.sort()
        for n in sorted(names):
            for i, e in enumerate(exts):
                p = os.path.join(d, n)
                if n.rsplit('.', 1)[-1] in e and not os.path.islink(p) and os.path.getsize(p) < 1_000_000: files[i].append(p)
    work = []
    for i, fs in enumerate(files): work += [f'{i} {p}' for p in random.Random(0).sample(fs, min(len(fs), 400))]
    for seed in seeds:
        rnd, texts = random.Random(seed), []
        def put(i, b):
            p = f'{tmp}/{seed}_{len(work)}'
            open(p, 'wb').write(b)
            work.append(f'{i} {p}')
        for i, fs in enumerate(files):
            small = [p for p in fs if os.path.getsize(p) < 20000]
            for k in range(250 if small else 0):
                b = open(rnd.choice(small), 'rb').read()
                if k % 4 == 0: b = b[:rnd.randrange(len(b) + 1)]
                if k % 4 == 1: b = b[rnd.randrange(len(b) + 1):]
                for _ in range(rnd.randrange(1, 12) if k % 4 else 0):
                    at, r = rnd.randrange(len(b) + 1), rnd.random()
                    b = b[:at] + (rnd.choice(JUNK) if r < .6 else b'') + b[at + (rnd.randrange(30) if r > .4 else 0):]
                put(i, b)
                texts.append(b[:6000])
        for i in range(len(exts)):
            for b in rnd.sample(texts, min(len(texts), 60)): put(i, b)
    def run(job):
        name, part = job
        return subprocess.run([f'{tmp}/{name}'], input='\n'.join(part) + '\n', capture_output=True, text=True, check=True).stdout.split('\n\n')
    parts = [work[k::5] for k in range(5)]
    fast, stock = [sum(pool.map(run, [(n, p) for p in parts]), []) for n in ('fast', 'stock')]
    bad = [a for a, b in zip(fast, stock) if a != b]
    for b in bad[:20]: print('DIFFERS', b.split(' ', 2)[2])
    print(f'{len(work)} files, {len(bad)} trees differ')
    sys.exit(bool(bad) or len(fast) != len(stock))
