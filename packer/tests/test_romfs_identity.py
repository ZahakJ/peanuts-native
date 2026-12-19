"""Identity of a RomFS image (packer/romfs_image.py identity, --identity; scripts/push_romfs.sh prints it): the line's format, parsing it back, and which images
it tells apart. Synthetic images only."""
import importlib.util
from pathlib import Path
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('romfs_image', REPO / 'packer/romfs_image.py')
assert spec is not None and spec.loader is not None
image = importlib.util.module_from_spec(spec); spec.loader.exec_module(image)


class Identity(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tools = tempfile.TemporaryDirectory(); cls.addClassCleanup(cls.tools.cleanup)
        root = Path(cls.tools.name)
        for name, size in (('wanted', 70_000), ('other', 70_001)):   # a first index chunk bigger than nothing, a second not a multiple of 8
            d = root / name; (d / 'sub').mkdir(parents=True)
            (d / 'marker').write_text(name); (d / 'sub' / 'big').write_bytes(bytes(range(256)) * (size // 256) + b'x' * (size % 256))
            image.pack(d, root / f'{name}.img')
        cls.wanted, cls.other = root / 'wanted.img', root / 'other.img'

    def test_line_format_and_parse(self):
        line = image.identity(self.wanted, 'ABC', '1.2.1 beta', 'v327680')
        fields = image.parse_identity(line)
        self.assertEqual((fields['title'], fields['version'], fields['build']), ('ABC', '1.2.1_beta', 'v327680'))
        self.assertEqual(fields['size'], self.wanted.stat().st_size); self.assertRegex(fields['index'], r'^[0-9a-f]{16}$')
        self.assertTrue(line.startswith('DMROMFSID1 title=')); self.assertNotIn('\n', line)
        with self.assertRaises(ValueError): image.parse_identity('something else')
        with self.assertRaises(ValueError): image.parse_identity('DMROMFSID1 title=x')

    def test_same_image_same_identity_other_image_other_identity(self):
        a, b = image.identity(self.wanted, 'A', '1', 'x'), image.identity(self.wanted, 'B', '2', 'y')
        self.assertTrue(image.same_identity(a, b))   # title, version and build only describe the image
        self.assertFalse(image.same_identity(a, image.identity(self.other)))

    def test_identity_line_from_the_command_line(self):
        with tempfile.TemporaryDirectory() as t:
            r = subprocess.run(['python3', '-I', str(REPO / 'packer/romfs_image.py'), '--identity', str(self.wanted), 'T', '1.0', 'v0'], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(r.stdout.count('\n'), 1)
            self.assertTrue(image.same_identity(r.stdout.strip(), image.identity(self.wanted)))
            bad = subprocess.run(['python3', '-I', str(REPO / 'packer/romfs_image.py'), '--identity', str(Path(t) / 'missing.img')], capture_output=True, text=True)
            self.assertNotEqual(bad.returncode, 0); self.assertIn('[RED]', bad.stderr)


if __name__ == '__main__':
    unittest.main()
