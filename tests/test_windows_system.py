"""Read-only Windows OS integration on a CI VM; never invokes restore."""
import json
import os
from pathlib import Path
import subprocess
import sys
import unittest

EXE = str(Path(sys.argv.pop(1)).resolve())


class WindowsSystem(unittest.TestCase):
    def test_system_disk_mapping_and_layout(self):
        query = "Get-Partition -DriveLetter ($env:SystemDrive.TrimEnd(':')) | Select-Object DiskNumber,PartitionNumber,Offset,Size | ConvertTo-Json -Compress"
        result = subprocess.run(['powershell.exe', '-NoProfile', '-NonInteractive', '-Command', query],
                                capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
        part = json.loads(result.stdout)
        device = r'\\.\PhysicalDrive'+str(part['DiskNumber'])
        probe = subprocess.run([EXE, 'probe', device], capture_output=True, encoding='utf-8', timeout=30)
        if probe.returncode and 'Windows error 5' in probe.stderr:
            if os.environ.get('CI'):
                self.fail('CI must execute raw-disk diagnostics: '+probe.stderr)
            self.skipTest('Windows runner does not grant raw-disk read access')
        self.assertEqual(probe.returncode, 0, probe.stdout+probe.stderr)
        inspect = subprocess.run([EXE, 'inspect', device, '--partition', str(part['PartitionNumber'])],
                                  capture_output=True, encoding='utf-8', timeout=60)
        self.assertEqual(inspect.returncode, 0, inspect.stdout+inspect.stderr)
        for text in ['Disk offset: '+str(part['Offset'])+' bytes', 'Size: '+str(part['Size'])+' bytes',
                     'OS filesystem: NTFS', 'Mount point: '+os.environ['SystemDrive']+'\\',
                     'OS reserved clusters:', 'OS MFT zone start LCN:']:
            self.assertIn(text, inspect.stdout)
        verify = subprocess.run([EXE, 'verify', device], capture_output=True, encoding='utf-8', timeout=30)
        self.assertEqual(verify.returncode, 0, verify.stdout+verify.stderr)
        self.assertIn('Verification: all data partitions match', verify.stdout)


if __name__ == '__main__':
    if sys.platform != 'win32':
        raise SystemExit('Run this integration test on Windows')
    unittest.main()
