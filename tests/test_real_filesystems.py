"""Linux integration with real mkfs structures. No physical devices are written."""
from pathlib import Path
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from test_images import mbr_entry

EXE = str(Path(sys.argv.pop(1)).resolve())


class RealFilesystems(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='diskinfo-real-')
        self.root = Path(self.temp.name)

    def tearDown(self):
        self.temp.cleanup()

    def command(self, *args):
        result = subprocess.run(list(map(str, args)), capture_output=True, text=True,
                                encoding='utf-8', errors='replace', timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout

    def filesystem(self, ntfs):
        volume = self.root/'volume.img'
        with volume.open('wb') as out:
            out.truncate(32*1024*1024)
        if ntfs:
            self.command('mkfs.ntfs', '-F', '-Q', '-L', 'REAL_NTFS', volume)
        else:
            self.command('mkfs.ext4', '-q', '-F', '-L', 'REAL_EXT4', '-b', '1024', volume)
        disk = self.root/'disk.img'
        header = bytearray(512)
        mbr_entry(header, 0, 7 if ntfs else 0x83, 2048, volume.stat().st_size//512)
        with disk.open('wb') as out, volume.open('rb') as source:
            out.write(header)
            out.seek(2048*512)
            shutil.copyfileobj(source, out)
        return disk, volume

    def test_real_ntfs_volume_and_mft(self):
        disk, volume = self.filesystem(True)
        text = self.command(EXE, 'inspect', disk)
        self.assertIn('NTFS label: REAL_NTFS', text)
        self.assertIn('NTFS version: 3.1', text)
        self.assertNotIn('metadata unavailable', text)
        self.assertNotIn('statistics unavailable', text)
        used = int(re.search(r'Used clusters \(Bitmap\): (\d+)', text).group(1))
        free = int(re.search(r'Free clusters \(Bitmap\): (\d+)', text).group(1))
        total = int(re.search(r'Total clusters: (\d+)', text).group(1))
        self.assertEqual(used+free, total)
        info = self.command('ntfsinfo', '-m', volume)
        match = re.search(r'Free Clusters:\s*(\d+)', info, re.I)
        self.assertIsNotNone(match, info)
        self.assertEqual(free, int(match.group(1)))
        mft = self.command(EXE, 'mft', disk, '--partition', '1', '--limit', '8')
        for name in ['$MFT', '$Volume', '$Bitmap']:
            self.assertIn('name='+name, mft)

    def test_real_ext4_checksum_and_counters(self):
        disk, volume = self.filesystem(False)
        text = self.command(EXE, 'inspect', disk)
        self.assertIn('Label: REAL_EXT4', text)
        self.assertIn('Superblock CRC32C: valid', text)
        info = self.command('dumpe2fs', '-h', volume)
        for ours, reference in [('Blocks', 'Block count'), ('Free blocks', 'Free blocks'),
                                ('Inodes', 'Inode count'), ('Free inodes', 'Free inodes')]:
            value = int(re.search(r'^\s*'+ours+r': (\d+)', text, re.M).group(1))
            expected = int(re.search(r'^'+reference+r':\s*(\d+)', info, re.M).group(1))
            self.assertEqual(value, expected)

    def test_loop_device_os_mapping_and_verification(self):
        # Создаётся новое read-only loop-устройство только для нашего временного файла.
        # Существующие диски не выбираются и никакие физические секторы не записываются.
        if os.geteuid() != 0:
            if os.environ.get('CI'):
                self.fail('CI must execute loop-device integration as root')
            self.skipTest('Read-only loop/mount integration requires root')
        disk, _ = self.filesystem(False)
        setup = subprocess.run(['losetup', '--find', '--show', '--read-only', '--partscan', str(disk)],
                               capture_output=True, text=True, timeout=30)
        if setup.returncode:
            if os.environ.get('CI'):
                self.fail('CI must provide loop devices: '+setup.stderr)
            self.skipTest('Loop devices unavailable: '+setup.stderr)
        device = setup.stdout.strip()
        self.assertRegex(device, r'^/dev/loop[0-9]+$')
        mounted = False
        mount = self.root/'mount point'
        mount.mkdir()
        try:
            part = device+'p1'
            self.assertTrue(Path(part).exists(), 'Kernel did not expose the partition')
            self.command('mount', '-o', 'ro,noload', part, mount)
            mounted = True
            inspect = self.command(EXE, 'inspect', device)
            for expected in ['Source type: physical/block device', 'OS filesystem: ext4',
                             'Mount point: '+str(mount), 'OS space available to current user:']:
                self.assertIn(expected, inspect)
            self.assertIn('Partition 1: MATCH', self.command(EXE, 'verify', device))
        finally:
            if mounted:
                self.command('umount', mount)
            self.command('losetup', '--detach', device)


if __name__ == '__main__':
    if sys.platform != 'linux':
        raise SystemExit('Run these integration tests on Linux')
    for utility in ['mkfs.ntfs', 'ntfsinfo', 'mkfs.ext4', 'dumpe2fs']:
        if not shutil.which(utility):
            raise SystemExit('Missing required utility: '+utility)
    unittest.main()
