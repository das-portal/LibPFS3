"""Deterministic production CLI qualification; only creates disposable images."""
import argparse
from pathlib import Path
import random
import re
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'gui'))
import hdf

PROFILES = {'pfs1': hdf.CLASSIC, 'pfs2': hdf.LARGE_FILE,
            'pfs3': hdf.INDEXED, 'pfs3-large': hdf.INDEXED_LARGE_FILE}


def qualify(name, count, seed, temp):
    start = time.monotonic()
    image, payload = temp / 'profile.hdf', temp / 'payload'
    hdf.create(image, [('Stress', 64, False)], profile=PROFILES[name])
    rng = random.Random(seed)
    ref = {}

    def command(tool, verb, *args):
        cmd = [ROOT / tool, verb, image, *map(str, args), '--partition', '1']
        result = subprocess.run(cmd, capture_output=True, timeout=60)
        if result.returncode:
            raise RuntimeError(f'{cmd}: {result.stderr.decode(errors="replace")}')
        return result.stdout

    def rw(verb, *args):
        return command('pfs3rw', verb, *args)

    def listing(path):
        lines = command('pfs3tool', 'ls', path).decode().splitlines()
        entries = {}
        for line in lines[:-1]:
            m = re.fullmatch(r'(\S+)\s+(\d+)\s+A=\s*\d+\s+P=([0-9a-f]{2})\s+(\S+)(?:  ; (.*))?', line)
            assert m, line
            typ, size, protection, fn, comment = m.groups()
            assert fn not in entries
            entries[fn] = (typ, int(size), int(protection, 16), comment or '')
        assert lines[-1] == f'{len(entries)} entr' + ('y' if len(entries) == 1 else 'ies'), lines
        return entries

    dirs = [f'Dir{i}' for i in range(4)]

    def verify():
        assert set(listing('/')) == set(dirs), 'unexpected root entries'
        for d in dirs:
            expected = {}
            for path, (data, comment, protection) in ref.items():
                if path.startswith(f'/{d}/'):
                    expected[path.rsplit('/', 1)[1]] = ('file', len(data), protection, comment)
                    assert rw('cat', path) == data, f'content mismatch: {path}'
            assert listing('/' + d) == expected, f'directory or metadata mismatch: {d}'
        hdf.verify(image, 1)

    for d in dirs:
        rw('mkdir', '/' + d)
    paths = [f'/Dir{i % 4}/F{i:02d}.bin' for i in range(32)]
    for op in range(count):
        path = rng.choice(paths)
        action = rng.randrange(8)
        data, comment, protection = ref.get(path, (b'', '', 0))
        try:
            if action == 0 or path not in ref:
                data = rng.randbytes(rng.randrange(8193))
                payload.write_bytes(data)
                rw('put', payload, path)
                ref[path] = (data, comment, protection)
            elif action == 1:
                extra = rng.randbytes(rng.randrange(257))
                payload.write_bytes(extra)
                rw('append', payload, path)
                ref[path] = (data + extra, comment, protection)
            elif action == 2:
                n = rng.randrange(8193)
                rw('truncate', path, n)
                ref[path] = (data[:n].ljust(n, b'\0'), comment, protection)
            elif action == 3:
                dest = rng.choice(paths)
                if dest not in ref:
                    rw('mv', path, dest)
                    ref[dest] = ref.pop(path)
            elif action == 4:
                rw('rm', path)
                del ref[path]
            elif action == 5:
                comment = f'metadata {op}'
                rw('comment', path, comment)
                ref[path] = (data, comment, protection)
            elif action == 6:
                protection = rng.choice([0, 16, 32, 64])
                rw('protect', path, f'{protection:02x}')
                ref[path] = (data, comment, protection)
            else:
                d = f'/Dir{rng.randrange(4)}/Tmp{op}'
                rw('mkdir', d)
                rw('rm', d)
            if (op + 1) % 100 == 0:
                verify()
        except Exception as exc:
            raise RuntimeError(f'{name}, seed={seed}, operation={op}, action={action}, path={path}') from exc
    verify()
    print(f'PASS {name}: {count} operations, seed={seed}, {len(ref)} retained files, '
          f'{time.monotonic()-start:.1f}s', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--profile', choices=PROFILES, action='append')
    parser.add_argument('--operations', type=int, default=2000)
    parser.add_argument('--seed', type=int, default=20261229)
    args = parser.parse_args()
    for name in args.profile or PROFILES:
        with tempfile.TemporaryDirectory(prefix='pfs3-profile-') as tmp:
            qualify(name, args.operations, args.seed, Path(tmp))
