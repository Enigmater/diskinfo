"""Console integration tests. Restore is exercised only on disposable image files."""
import base64
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib
from test_images import mbr_ext, gpt_image, ebr_image, ntfs_image, put

EXE = str(Path(sys.argv.pop(1)).resolve())


def digest(payload):
    return hashlib.sha256(json.dumps(payload, ensure_ascii=False, sort_keys=True,
                                    separators=(',', ':')).encode('utf-8')).hexdigest()


def rewrite(path, envelope):
    envelope['sha256'] = digest(envelope['payload'])
    path.write_text(json.dumps(envelope, ensure_ascii=False), encoding='utf-8')


class Extensions(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='diskinfo-extensions-')
        self.root = Path(self.temp.name)

    def tearDown(self):
        self.temp.cleanup()

    def call(self, *args, ok=True):
        result = subprocess.run([EXE, *map(str, args)], capture_output=True, encoding='utf-8', timeout=30)
        text = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0 if ok else 1, text)
        return text

    def source(self, data=None, name='исходник.img'):
        path = self.root / name
        path.write_bytes(mbr_ext() if data is None else data)
        return path

    def backup(self, source, name='layout.json', sector=512, kind='json'):
        path = self.root / name
        self.call('backup', source, '--output', path, '--format', kind, '--sector-size', sector)
        return path

    def token(self, target, backup, sector=512):
        result = self.call('restore-plan', target, '--backup', backup, '--sector-size', sector)
        self.assertIn('No writes performed by restore-plan', result)
        return re.search(r'Confirmation token: ([0-9a-f]{64})', result).group(1)

    def test_ntfs_statistics_and_volume(self):
        for external in [False, True]:
            with self.subTest(external_bitmap=external):
                path = self.source(ntfs_image(external_bitmap=external))
                text = self.call('inspect', path)
                for value in ['NTFS version: 3.1', 'NTFS label: Учёба', 'Total clusters: 200',
                              'Used clusters (Bitmap): 40', 'Free clusters (Bitmap): 160',
                              'Free space (Bitmap): 81920 bytes', 'MFT valid data length: 8192',
                              '255 UTF-16', 'not applicable to a disk image']:
                    self.assertIn(value, text)

    def test_ntfs_bitmap_padding_bits(self):
        image = ntfs_image()
        put(image, 8 * 512 + 40, 8, 197)
        # Record 6 is in the second fragment at (8+20)*512+2048; filename is 104 bytes.
        record_base = (8 + 20) * 512 + 2048
        # $Bitmap name has 7 UTF-16 units: resident FILE_NAME size 104, DATA offset 160.
        image[record_base + 160 + 24 + 24] = 0xff
        text = self.call('inspect', self.source(image))
        self.assertIn('Total clusters: 197', text)
        self.assertIn('Used clusters (Bitmap): 45', text)

    def test_partition_end_and_gpt_fields(self):
        text = self.call('inspect', self.source(gpt_image()))
        for value in ['Last LBA (inclusive): 207', 'Last byte (inclusive): 106495',
                      'GPT first usable LBA: 8', 'GPT last usable LBA: 247', 'GPT entry capacity: 4',
                      'Human-readable size: 100.00 KiB']:
            self.assertIn(value, text)

    def test_msr_description(self):
        image = gpt_image()
        image[8 * 512:208 * 512] = bytes(200 * 512)
        for header, table in [(1, 2), (255, 254)]:
            offset = table * 512
            image[offset:offset + 16] = uuid.UUID('e3c9e316-0b5c-4db8-817d-f92df00215ae').bytes_le
            put(image, header * 512 + 88, 4, zlib.crc32(image[offset:offset + 512]))
            put(image, header * 512 + 16, 4, 0)
            put(image, header * 512 + 16, 4, zlib.crc32(image[header * 512:header * 512 + 92]))
        self.assertIn('none expected (Microsoft Reserved partition)', self.call('inspect', self.source(image)))

    def test_roundtrip_all_layouts(self):
        for name, data, sector in [('mbr', mbr_ext(), 512), ('ntfs', ntfs_image(), 512),
                                   ('gpt', gpt_image(), 512), ('4kn', gpt_image(4096), 4096),
                                   ('ebr', ebr_image(), 512)]:
            with self.subTest(layout=name):
                path = self.backup(self.source(data, name+'.img'), name+'.json', sector)
                self.assertIn('Backup validation:', self.call('check-backup', path))
                contents = json.loads(path.read_text(encoding='utf-8'))
                self.assertEqual(contents['sha256'], digest(contents['payload']))
                for segment in contents['payload']['segments']:
                    actual = base64.b64decode(segment['data'])
                    self.assertEqual(hashlib.sha256(actual).hexdigest(), segment['sha256'])
                    offset = int(segment['offset'])
                    self.assertEqual(actual, data[offset:offset+len(actual)])

    def test_binary_package_and_damage(self):
        package = self.backup(self.source(gpt_image()), 'package', kind='bin')
        self.call('check-backup', package)
        self.call('check-backup', package / 'manifest.rawlayout.json')
        file = next(package.glob('*.bin'))
        raw = bytearray(file.read_bytes()); raw[0] ^= 1; file.write_bytes(raw)
        self.assertIn('SHA-256 mismatch', self.call('check-backup', package, ok=False))

    def test_envelope_damage(self):
        backup = self.backup(self.source())
        root = json.loads(backup.read_text(encoding='utf-8'))
        root['payload']['source']['model'] = 'changed'
        backup.write_text(json.dumps(root), encoding='utf-8')
        self.assertIn('envelope SHA-256 mismatch', self.call('check-backup', backup, ok=False))

    def test_duplicate_json_key(self):
        backup = self.backup(self.source())
        text = backup.read_text(encoding='utf-8').replace('"version": 1', '"version": 1, "version": 1')
        backup.write_text(text, encoding='utf-8')
        self.assertIn('Duplicate backup JSON key', self.call('check-backup', backup, ok=False))

    def test_reject_non_metadata_range_even_with_valid_hashes(self):
        source = self.source()
        backup = self.backup(source)
        root = json.loads(backup.read_text(encoding='utf-8'))
        raw = source.read_bytes()[8*512:9*512]
        root['payload']['segments'].append({'offset': '4096', 'length': '512', 'first_lba': '8', 'sectors': '1',
                                            'data': base64.b64encode(raw).decode(), 'sha256': hashlib.sha256(raw).hexdigest()})
        rewrite(backup, root)
        self.assertIn('exactly the allowed metadata ranges', self.call('check-backup', backup, ok=False))

    def test_binary_path_traversal(self):
        package = self.backup(self.source(), 'package', kind='bin')
        manifest = package / 'manifest.rawlayout.json'
        root = json.loads(manifest.read_text(encoding='utf-8'))
        root['payload']['segments'][0]['file'] = '../outside.bin'
        rewrite(manifest, root)
        self.assertIn('component filename', self.call('check-backup', package, ok=False))

    def test_backup_never_overwrites_existing_file(self):
        source = self.source()
        before = source.read_bytes()
        self.call('backup', source, '--output', source, ok=False)
        self.assertEqual(before, source.read_bytes())

    def test_corrupt_gpt_cannot_be_captured_as_complete(self):
        image = gpt_image(); image[512+16] ^= 1
        source = self.source(image)
        self.assertIn('using backup', self.call('inspect', source))
        self.assertIn('both valid matching copies', self.call('backup', source, '--output', self.root/'bad.json', ok=False))

    def test_plan_restore_and_rollback_preserve_partition_data(self):
        for sector in [512, 4096]:
            with self.subTest(sector=sector):
                original = gpt_image(sector)
                backup = self.backup(self.source(original), 'layout'+str(sector)+'.json', sector)
                target = self.source(bytes([0x5a])*len(original), 'target'+str(sector)+'.img')
                before = target.read_bytes()
                token = self.token(target, backup, sector)
                self.assertEqual(before, target.read_bytes())
                rollback = self.root/('rollback'+str(sector)+'.json')
                self.call('restore', target, '--backup', backup, '--rollback', rollback,
                          '--confirm', token, '--sector-size', sector)
                expected = bytearray(before)
                envelope = json.loads(backup.read_text(encoding='utf-8'))
                for item in envelope['payload']['segments']:
                    offset = int(item['offset']); data = base64.b64decode(item['data'])
                    expected[offset:offset+len(data)] = data
                self.assertEqual(target.read_bytes(), expected)
                self.call('check-backup', rollback)
                undo_token = self.token(target, rollback, sector)
                self.call('restore', target, '--backup', rollback, '--rollback', self.root/('undo'+str(sector)+'.json'),
                          '--confirm', undo_token, '--sector-size', sector)
                self.assertEqual(target.read_bytes(), before)

    def test_wrong_confirmation_has_no_writes(self):
        source = self.source(); backup = self.backup(source)
        before = source.read_bytes(); rollback = self.root/'rollback.json'
        self.assertIn('token mismatch', self.call('restore', source, '--backup', backup, '--rollback', rollback, '--confirm', 'wrong', ok=False))
        self.assertEqual(before, source.read_bytes()); self.assertFalse(rollback.exists())

    def test_stale_plan_has_no_writes(self):
        source = self.source(); backup = self.backup(source); token = self.token(source, backup)
        data = bytearray(source.read_bytes()); data[440] ^= 1; source.write_bytes(data)
        self.call('restore', source, '--backup', backup, '--rollback', self.root/'rollback.json', '--confirm', token, ok=False)
        self.assertEqual(source.read_bytes(), data)

    def test_token_is_bound_to_target_identity(self):
        first = self.source(); second = self.source(first.read_bytes(), 'other.img'); backup = self.backup(first)
        token = self.token(first, backup)
        self.assertIn('token mismatch', self.call('restore', second, '--backup', backup, '--rollback', self.root/'rollback.json', '--confirm', token, ok=False))

    def test_existing_rollback_prevents_write(self):
        target = self.source(); backup = self.backup(target); token = self.token(target, backup)
        journal = self.root/'existing.json'; journal.write_text('keep', encoding='utf-8')
        before = target.read_bytes()
        self.call('restore', target, '--backup', backup, '--rollback', journal, '--confirm', token, ok=False)
        self.assertEqual(target.read_bytes(), before); self.assertEqual(journal.read_text(), 'keep')

    def test_geometry_mismatch(self):
        backup = self.backup(self.source()); target = self.source(bytes(512*300), 'larger.img')
        self.assertIn('exact disk size', self.call('restore-plan', target, '--backup', backup, ok=False))

    def test_refuse_mbr_over_gpt(self):
        backup = self.backup(self.source()); target = self.source(gpt_image(), 'gpt.img')
        self.assertIn('Cannot install MBR over existing GPT', self.call('restore-plan', target, '--backup', backup, ok=False))

    def test_verify_ordinary_image_is_not_os_verification(self):
        self.assertIn('verify requires', self.call('verify', self.source(), ok=False))


if __name__ == '__main__':
    unittest.main()
