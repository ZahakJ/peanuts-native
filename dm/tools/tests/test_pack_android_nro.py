"""scripts/pack_android.py's NRO modules (collect_nros, finish_nros): the NROs a game registers in NRR files are collected by dm/tools/nro_collect.py (in this process
with --serial, as the phone runs it), from the game's RomFS and an add-on content's (--also), and the collection is kept while the NRRs and the tools are the same.
A game without NRRs leaves no nro.tsv behind. Packs made before had no NROs: Super Smash Bros. Ultimate's LoadModule failed for each and the game jumped to pc=0
at the fighter select. Also: an NRO's code size for the rewrite's progress (nso_text_size)."""
import hashlib
import shutil
import struct
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / 'scripts'))
import pack_android  # noqa: E402

try:
    from compression import zstd  # noqa: F401  (nro_collect.py needs it)
    HAVE_ZSTD = True
except ImportError:
    try:
        from backports import zstd  # noqa: F401
        HAVE_ZSTD = True
    except ImportError:
        HAVE_ZSTD = False


def nro(tag, size=0x400):   # a minimal NRO: NRO0 at +0x10, its size at +0x18, text size at +0x24
    b = bytearray(size)
    b[0x10:0x14] = b'NRO0'; struct.pack_into('<I', b, 0x18, size); struct.pack_into('<II', b, 0x20, 0, 0x200)
    b[0x100:0x100 + len(tag)] = tag
    return bytes(b)


def nrr(hashes):   # NRR0 with the hash table at +0x350 (offset and count at +0x340)
    b = bytearray(0x350)
    b[:4] = b'NRR0'; struct.pack_into('<II', b, 0x340, 0x350, len(hashes))
    return bytes(b) + b''.join(hashes)


@unittest.skipUnless(HAVE_ZSTD, 'no zstd module (Python 3.14 or backports.zstd)')
class Collect(unittest.TestCase):
    def setUp(self):
        self.t = Path(tempfile.mkdtemp(prefix='packnro_')); self.addCleanup(shutil.rmtree, self.t, True)
        self.rom = self.t / 'romfs'; (self.rom / '.nrr').mkdir(parents=True)
        self.dlc = self.t / 'dlc_romfs'; self.dlc.mkdir()
        self.out = self.t / 'pack'; self.out.mkdir()
        self.a, self.b = nro(b'game module'), nro(b'dlc module', 0x800)
        (self.rom / 'a.nro').write_bytes(self.a)
        (self.dlc / 'blob.bin').write_bytes(b'x' * 0x123 + self.b + b'y' * 0x77)   # inside another file: found by the scan, serially
        (self.rom / '.nrr/game.nrr').write_bytes(nrr([hashlib.sha256(self.a).digest()]))
        (self.dlc / 'dlc.nrr').write_bytes(nrr([hashlib.sha256(self.b).digest()]))

    def collect(self): return pack_android.collect_nros(self.rom, {0x1001: self.dlc}, self.out, in_process=True)

    def test_collects_the_game_and_dlc_nros_and_keeps_the_collection(self):
        nros = self.collect()
        self.assertEqual(sorted(nros), ['nro0', 'nro1'])
        got = {p.read_bytes() for p in nros.values()}
        self.assertEqual(got, {self.a, self.b})
        rows = [l.split('\t') for l in (self.out / '.nro-src/nro.tsv').read_text().splitlines() if not l.startswith('#')]
        self.assertEqual({r[1] for r in rows}, {hashlib.sha256(self.a).hexdigest(), hashlib.sha256(self.b).hexdigest()})
        self.assertFalse((self.out / 'nro.tsv').exists(), 'the pack lists the NROs only once they are rewritten (finish_nros)')
        stamp = (self.out / '.nro-src/nro.tsv').stat().st_mtime_ns
        self.assertEqual(self.collect(), nros)
        self.assertEqual((self.out / '.nro-src/nro.tsv').stat().st_mtime_ns, stamp, 'same NRRs and tools: the collection is kept')
        pack_android.finish_nros(self.out, nros)
        self.assertEqual(pack_android.nro_rows(self.out / 'nro.tsv'), ['nro0', 'nro1'])

    def test_a_new_nrr_collects_again_and_finish_drops_old_rows(self):
        nros = self.collect()
        for m in nros: (self.out / f'{m}.patched.bin').write_bytes(b'code'); (self.out / f'{m}.android.key').write_text('k\n')
        pack_android.finish_nros(self.out, nros)
        (self.dlc / 'dlc.nrr').unlink(); (self.dlc / 'blob.bin').unlink()
        nros = self.collect()
        self.assertEqual(list(nros), ['nro0'])
        pack_android.finish_nros(self.out, nros)
        self.assertEqual(pack_android.nro_rows(self.out / 'nro.tsv'), ['nro0'])
        self.assertFalse((self.out / 'nro1.patched.bin').exists()); self.assertFalse((self.out / 'nro1.android.key').exists())
        self.assertTrue((self.out / 'nro0.patched.bin').exists())

    def test_no_nrr_leaves_no_manifest(self):
        nros = self.collect(); pack_android.finish_nros(self.out, nros)
        for m in nros: (self.out / f'{m}.android.key').write_text('k\n')
        for p in (self.rom / '.nrr/game.nrr', self.dlc / 'dlc.nrr'): p.unlink()
        self.assertEqual(self.collect(), {})
        self.assertFalse((self.out / 'nro.tsv').exists()); self.assertFalse((self.out / '.nro-src').exists())
        self.assertFalse(any(self.out.glob('nro*.android.key')))

    def test_a_missing_registered_nro_packs_the_others(self):
        (self.dlc / 'blob.bin').unlink()
        self.assertEqual([p.read_bytes() for p in self.collect().values()], [self.a])

    def test_refused_only_manifest_goes_into_the_pack(self):   # Hades II: its one NRO is the EOS SDK, refused; the host's registration refuses it then
        row = 'refused\t' + 'ab' * 32 + '\t128\tgame.nrr\tloose sdk.nro (Epic Online Services SDK)\n'
        (self.out / '.nro-src').mkdir(); (self.out / '.nro-src/nro.tsv').write_text('# name\tsha256\tsize\tnrr\twhere\n' + row)
        pack_android.finish_nros(self.out, {})
        self.assertIn(row, (self.out / 'nro.tsv').read_text())
        self.assertEqual(pack_android.nro_rows(self.out / 'nro.tsv'), [])

    def test_unreadable_romfs_stops_the_pack(self):
        shutil.rmtree(self.dlc); self.dlc.mkdir(); (self.dlc / 'dlc.nrr').write_bytes(b'NRR0')   # an NRR too short for its table: nro_collect.py fails before any manifest
        with self.assertRaises(pack_android.Error): self.collect()


class Size(unittest.TestCase):
    def test_nro_text_size(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / 'x.nro'; p.write_bytes(nro(b'a'))
            self.assertEqual(pack_android.nso_text_size(p), 0x200)


if __name__ == '__main__':
    unittest.main()
