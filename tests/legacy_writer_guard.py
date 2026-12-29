"""Legacy raw writers refuse PFS2 large-file mutations before changing bytes."""
from pathlib import Path
import hashlib
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'gui'))
import hdf

ROOT = Path(__file__).resolve().parents[1]


def digest(path):
    hasher = hashlib.sha256()
    with path.open('rb') as image:
        for chunk in iter(lambda: image.read(1024 * 1024), b''):
            hasher.update(chunk)
    return hasher.hexdigest()


def run_refused(*args, expected='refus'):
    result = subprocess.run(args, capture_output=True, text=True)
    assert result.returncode != 0, (args, result.stdout, result.stderr)
    assert expected in (result.stdout + result.stderr).lower(), (args, result.stdout, result.stderr)


with tempfile.TemporaryDirectory(prefix='libpfs3-test-legacy-', dir='/dev/shm') as temp:
    base = Path(temp)
    large = base / 'libpfs3-test-large.hdf'
    hdf.create(large, [('Work', 16, False)], profile=hdf.LARGE_FILE)
    original_hash = digest(large)

    run_refused(ROOT / 'pfs3compat', large, '--partition', '1')
    assert digest(large) == original_hash, 'pfs3compat changed refused PFS2 image'

    run_refused(ROOT / 'pfs3fulltest', large, '--partition', '1',
                '--journal', base / 'fulltest-journal.log')
    assert digest(large) == original_hash, 'pfs3fulltest changed refused PFS2 image'

    # The other shipped raw directory writers must fail closed as well.
    run_refused(ROOT / 'pfs3beta', 'delete', large, 'missing', '--partition', '1',
                expected='transaction aborted')
    assert digest(large) == original_hash, 'pfs3beta changed refused PFS2 image'
    probe_copy = base / 'probe-copy.hdf'
    run_refused(ROOT / 'pfs3probe', large, probe_copy, 'probe', '--partition', '1')
    assert digest(large) == original_hash, 'pfs3probe changed source PFS2 image'
    assert not probe_copy.exists(), 'pfs3probe copied an unsupported PFS2 source'

    for profile in (hdf.INDEXED, hdf.INDEXED_LARGE_FILE):
        indexed = base / (profile + '.hdf')
        hdf.create(indexed, [('Indexed', 16, False)], profile=profile)
        original = digest(indexed)
        run_refused(ROOT / 'pfs3compat', indexed, '--partition', '1')
        run_refused(ROOT / 'pfs3fulltest', indexed, '--partition', '1',
                    '--journal', base / (profile + '.log'))
        run_refused(ROOT / 'pfs3probe', indexed, probe_copy, 'probe', '--partition', '1')
        run_refused(ROOT / 'pfs3beta', 'delete', indexed, 'missing', '--partition', '1',
                    expected='transaction aborted')
        assert digest(indexed) == original and not probe_copy.exists()
        hdf.verify(indexed, 1)

    # Read-only verification remains available for supported directory layouts.
    hdf.run(ROOT / 'pfs3fulltest', large, '--partition', '1', '--verify-only')

    classic_compat = base / 'libpfs3-test-classic-compat.hdf'
    hdf.create(classic_compat, [('Work', 16, False)], profile=hdf.CLASSIC)
    hdf.run(ROOT / 'pfs3compat', classic_compat, '--partition', '1')
    hdf.verify(classic_compat, 1)

    classic_fulltest = base / 'libpfs3-test-classic-fulltest.hdf'
    hdf.create(classic_fulltest, [('Work', 16, False)], profile=hdf.CLASSIC)
    hdf.run(ROOT / 'pfs3fulltest', classic_fulltest, '--partition', '1',
            '--operations', '12', '--checkpoint', '6',
            '--journal', base / 'classic-journal.log')
    hdf.verify(classic_fulltest, 1)

print('PASS legacy writer guard: PFS2 refusal/hash preservation, verify-only, classic compatibility')
