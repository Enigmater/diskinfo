"""Integration tests on small, generated binary disk structures (no mounting)."""
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib

EXE = None


# Генераторы создают минимальные двоичные структуры для анализаторов.
# Это не полные тома для монтирования: тестам нужны конкретные поля и связи между ними.
def put(b, pos, size, value):
    # Общая запись целого числа little-endian в буфер образа.
    b[pos:pos + size] = int(value).to_bytes(size, 'little')


def mbr_entry(b, slot, kind, first, count, boot=0):
    # slot — индекс 0..3; first/count измеряются в логических секторах диска.
    p = 446 + 16 * slot
    put(b, p, 1, boot)
    put(b, p + 4, 1, kind)
    put(b, p + 8, 4, first)
    put(b, p + 12, 4, count)
    put(b, 510, 2, 0xaa55)


def crc32c(b):
    # Сумма суперблока ext4: Castagnoli, начальное ~0, без финальной инверсии.
    c = 0xffffffff
    for x in b:
        c ^= x
        for _ in range(8):
            c = (c >> 1) ^ (0x82f63b78 if c & 1 else 0)
    return c


def ext_super(blocks, checksum=True, wide=False):
    # Блок 1024 байта, inode 256 байтов; wide включает формат 64-битных счётчиков.
    s = bytearray(1024)
    values = [(0, 4, 128), (4, 4, blocks), (12, 4, blocks // 2),
              (16, 4, 100), (20, 4, 1), (24, 4, 0), (32, 4, 8192),
              (40, 4, 128), (56, 2, 0xef53), (58, 2, 1), (76, 4, 1),
              (88, 2, 256), (92, 4, 4), (96, 4, 0x40 | (0x80 if wide else 0)),
              (100, 4, 0x400 if checksum else 0), (254, 2, 64 if wide else 32)]
    for p, size, v in values:
        put(s, p, size, v)
    s[104:120] = uuid.UUID('00112233-4455-6677-8899-aabbccddeeff').bytes
    s[120:126] = b'LABEXT'
    if checksum:
        s[373] = 1
        put(s, 1020, 4, crc32c(s[:1020]))
    return s


def mbr_ext():
    # Один раздел Linux с LBA 8; суперблок находится в 1024 байтах от его начала.
    b = bytearray(512 * 256)
    mbr_entry(b, 0, 0x83, 8, 200)
    b[8 * 512 + 1024:8 * 512 + 2048] = ext_super(100)
    return b


def gpt_image(sector=512):
    # Один и тот же макет с 512/4096-байтовыми секторами выявляет жёстко заданные 512.
    total = 256
    b = bytearray(total * sector)
    mbr_entry(b, 0, 0xee, 1, total - 1)
    entries = bytearray(128 * 4)
    entries[:16] = uuid.UUID('0fc63daf-8483-4772-8e79-3d69d8477de4').bytes_le
    entries[16:32] = uuid.UUID('11223344-5566-7788-99aa-bbccddeeff00').bytes_le
    put(entries, 32, 8, 8)
    put(entries, 40, 8, 207)
    put(entries, 48, 8, 4)
    name = 'Данные'.encode('utf-16le')
    entries[56:56 + len(name)] = name
    # Основная и резервная копии имеют разные адреса заголовков/таблиц, но общие записи.
    for here, other, table in [(1, total - 1, 2), (total - 1, 1, total - 2)]:
        h = bytearray(sector)
        h[:8] = b'EFI PART'
        for p, size, value in [(8, 4, 0x10000), (12, 4, 92), (24, 8, here),
                               (32, 8, other), (40, 8, 8), (48, 8, 247),
                               (72, 8, table), (80, 4, 4), (84, 4, 128),
                               (88, 4, zlib.crc32(entries))]:
            put(h, p, size, value)
        h[56:72] = uuid.UUID('01234567-89ab-cdef-0123-456789abcdef').bytes_le
        put(h, 16, 4, zlib.crc32(h[:92]))
        b[here * sector:(here + 1) * sector] = h
        b[table * sector:table * sector + len(entries)] = entries
    b[8 * sector + 1024:8 * sector + 2048] = ext_super(100, wide=True)
    return b


def resident(kind, value):
    # Резидентный атрибут: 24 байта заголовка, затем значение, длина кратна 8.
    size = (24 + len(value) + 7) // 8 * 8
    a = bytearray(size)
    put(a, 0, 4, kind)
    put(a, 4, 4, size)
    put(a, 16, 4, len(value))
    put(a, 20, 2, 24)
    a[24:24 + len(value)] = value
    return a


def filename(name):
    # Небольшой $FILE_NAME с длинным Win32-именем (namespace 1) в UTF-16LE.
    encoded = name.encode('utf-16le')
    value = bytearray(66 + len(encoded))
    value[64] = len(encoded) // 2
    value[65] = 1
    value[66:] = encoded
    return resident(0x30, value)


def data_attribute(negative=False):
    a = bytearray(72)
    for p, size, v in [(0, 4, 0x80), (4, 4, 72), (8, 1, 1), (24, 8, 15),
                       (32, 2, 64), (40, 8, 8192), (48, 8, 8192), (56, 8, 8192)]:
        put(a, p, size, v)
    # Два фрагмента MFT; смещение второго относительно первого бывает отрицательным.
    # Заголовок 0x11 означает: один байт длины run и один байт знакового смещения LCN.
    a[64:71] = bytes([0x11, 8, 20 if negative else 4, 0x11, 8,
                      0xf0 if negative else 16, 0])
    return a


def record(attrs, flags=1):
    # FILE-запись 1024 байта: заголовок, USA, атрибуты, маркер конца и защищённые хвосты.
    r = bytearray(1024)
    r[:4] = b'FILE'
    for p, size, v in [(4, 2, 48), (6, 2, 3), (16, 2, 1), (20, 2, 56),
                       (22, 2, flags), (28, 4, 1024), (48, 2, 0xabcd)]:
        put(r, p, size, v)
    p = 56
    for a in attrs:
        r[p:p + len(a)] = a
        p += len(a)
    put(r, p, 4, 0xffffffff)
    put(r, 24, 4, p + 8)
    # Сохраняем настоящие хвосты блоков в USA и записываем на их место контрольное число.
    for i in range(1, 3):
        r[48 + i * 2:50 + i * 2] = r[i * 512 - 2:i * 512]
        put(r, i * 512 - 2, 2, 0xabcd)
    return r


def ntfs_image(negative=False, external_bitmap=False):
    # Поток MFT содержит 8 записей и физически разбит на два участка по 4096 байтов.
    # Запись 4 намеренно находится во втором фрагменте: линейное чтение дало бы неверный адрес.
    b = bytearray(512 * 256)
    mbr_entry(b, 0, 7, 8, 200, 0x80)
    boot = bytearray(512)
    boot[3:11] = b'NTFS    '
    for p, size, v in [(11, 2, 512), (13, 1, 1), (40, 8, 200),
                       (48, 8, 20 if negative else 4), (56, 8, 1),
                       (64, 1, 246), (72, 8, 0x1122334455667788), (510, 2, 0xaa55)]:
        put(boot, p, size, v)
    b[8 * 512:9 * 512] = boot
    stream = bytearray(8192)
    stream[:1024] = record([filename('$MFT'), data_attribute(negative)])
    stream[1024:2048] = record([filename('Пример.txt'), resident(0x80, b'hello')])
    volume_info = bytearray(12)
    volume_info[8:10] = bytes([3, 1])
    stream[3072:4096] = record([filename('$Volume'), resident(0x60, 'Учёба'.encode('utf-16le')),
                               resident(0x70, volume_info)])
    stream[4096:5120] = record([filename('folder')], flags=3)
    bitmap = bytes([0xff] * 5 + [0] * 20)  # 40 занятых кластеров из 200.
    bitmap_attr = resident(0x80, bitmap)
    if external_bitmap:
        bitmap_attr = data_attribute()
        for p, value in [(24, 0), (40, 512), (48, len(bitmap)), (56, len(bitmap))]:
            put(bitmap_attr, p, 8, value)
        bitmap_attr[64:72] = bytes([0x11, 1, 60, 0, 0, 0, 0, 0])
        b[(8 + 60) * 512:(8 + 60) * 512 + len(bitmap)] = bitmap
    stream[6144:7168] = record([filename('$Bitmap'), bitmap_attr])
    first, second = (20, 4) if negative else (4, 20)
    b[(8 + first) * 512:(8 + first) * 512 + 4096] = stream[:4096]
    b[(8 + second) * 512:(8 + second) * 512 + 4096] = stream[4096:]
    return b


def ebr_image():
    # Два логических раздела. Адрес ссылки EBR отсчитывается от базы контейнера (LBA 8).
    b = bytearray(512 * 512)
    mbr_entry(b, 0, 0x0f, 8, 450)
    for current, following in [(8, 220), (220, None)]:
        e = bytearray(512)
        mbr_entry(e, 0, 0x83, 1, 200)
        if following:
            mbr_entry(e, 1, 0x0f, following - 8, 458 - following)
        b[current * 512:(current + 1) * 512] = e
        b[(current + 1) * 512 + 1024:(current + 1) * 512 + 2048] = ext_super(100)
    return b


class ImageTests(unittest.TestCase):
    def invoke(self, image, command='inspect', options=(), ok=True):
        # Запускаем настоящий CLI на временном образе; Unicode-путь проверяется заодно.
        # Сравниваем не только текст, но и код завершения при ожидаемых ошибках.
        with tempfile.TemporaryDirectory(prefix='diskinfo-') as directory:
            path = Path(directory) / 'образ.img'
            path.write_bytes(image)
            result = subprocess.run([EXE, command, str(path), *map(str, options)],
                                    capture_output=True, encoding='utf-8', timeout=15)
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0 if ok else 1, output)
        return output

    def test_mbr_ext4(self):
        s = self.invoke(mbr_ext())
        for expected in ['Partition scheme: MBR', 'Filesystem: ext4', 'Superblock CRC32C: valid',
                         'Block size: 1024', 'Free space (superblock counter): 51200',
                         '00112233-4455-6677-8899-AABBCCDDEEFF', 'Label: LABEXT']:
            self.assertIn(expected, s)

    def test_gpt(self):
        s = self.invoke(gpt_image())
        for expected in ['Partition scheme: GPT', 'GPT CRC32: valid', 'Name: Данные',
                         'attributes=0x0000000000000004', '64bit']:
            self.assertIn(expected, s)

    def test_gpt_4kn(self):
        s = self.invoke(gpt_image(4096), options=['--sector-size', 4096])
        self.assertIn('Disk offset: 32768 bytes', s)

    def test_gpt_backup_recovery(self):
        b = gpt_image()
        b[512 + 16] ^= 1
        self.assertIn('using backup', self.invoke(b))

    def test_gpt_header_signature_corrupt(self):
        b = gpt_image()
        b[512] = 0
        self.assertIn('using backup', self.invoke(b))

    def test_gpt_ntfs(self):
        b = gpt_image()
        n = ntfs_image()
        b[8 * 512:208 * 512] = n[8 * 512:208 * 512]
        for here, table in [(1, 2), (255, 254)]:
            pos = table * 512
            b[pos:pos + 16] = uuid.UUID('ebd0a0a2-b9e5-4433-87c0-68b6b72699c7').bytes_le
            put(b, here * 512 + 88, 4, zlib.crc32(b[pos:pos + 512]))
            put(b, here * 512 + 16, 4, 0)
            put(b, here * 512 + 16, 4, zlib.crc32(b[here * 512:here * 512 + 92]))
        s = self.invoke(b, 'mft', ['--partition', 1, '--limit', 2])
        self.assertIn('Partition scheme: GPT', s)
        self.assertIn('name=Пример.txt, size=5', s)

    def test_gpt_primary_table_corrupt(self):
        b = gpt_image()
        b[1024 + 60] ^= 1
        self.assertIn('using backup', self.invoke(b))

    def test_gpt_both_invalid(self):
        b = gpt_image()
        b[512 + 16] ^= 1
        b[255 * 512 + 16] ^= 1
        self.assertIn('Both GPT copies invalid', self.invoke(b, ok=False))

    def test_gpt_missing_backup(self):
        b = gpt_image()
        b[255 * 512] = 0
        self.assertIn('backup GPT invalid', self.invoke(b))

    def test_ntfs(self):
        s = self.invoke(ntfs_image())
        for expected in ['Filesystem: NTFS', 'MFT record size: 1024', 'MFT cluster: 4',
                         'Serial number: 1122334455667788', 'MBR bootable: yes']:
            self.assertIn(expected, s)

    def test_fragmented_mft(self):
        s = self.invoke(ntfs_image(), 'mft', ['--partition', 1, '--limit', 8])
        for expected in ['MFT runs: 2', 'name=$MFT', 'name=Пример.txt, size=5',
                         'Record 4: in-use, directory', 'Record 7: empty']:
            self.assertIn(expected, s)

    def test_negative_run_delta(self):
        s = self.invoke(ntfs_image(True), 'mft', ['--partition', 1, '--start', 4, '--limit', 1])
        self.assertIn('Record 4: in-use, directory', s)
        self.assertNotIn('Record 0:', s)

    def test_mft_fixup_corrupt(self):
        b = ntfs_image()
        b[(8 + 4) * 512 + 1024 + 510] ^= 1
        s = self.invoke(b, 'mft', ['--partition', 1, '--limit', 2], ok=False)
        self.assertIn('MFT fixup mismatch', s)

    def test_mft_run_outside_volume(self):
        b = ntfs_image()
        # Name attr is 104 bytes, DATA begins at record offset 160.
        b[(8 + 4) * 512 + 160 + 64 + 2] = 120
        b[(8 + 4) * 512 + 160 + 64 + 5] = 120
        self.assertIn('MFT run outside', self.invoke(b, 'mft', ['--partition', 1], ok=False))

    def test_mft_missing_partition(self):
        self.assertIn('requires --partition', self.invoke(ntfs_image(), 'mft', ok=False))

    def test_mft_start_outside(self):
        self.assertIn('Start record outside', self.invoke(ntfs_image(), 'mft',
                                                       ['--partition', 1, '--start', 8], ok=False))

    def test_ext_checksum_corrupt(self):
        b = mbr_ext()
        b[8 * 512 + 1024 + 125] ^= 1
        self.assertIn('CRC32C mismatch', self.invoke(b, ok=False))

    def test_ext_label_utf8(self):
        b = mbr_ext()
        s = ext_super(100, checksum=False)
        s[120:136] = bytes(16)
        label = 'Диск'.encode('utf-8')
        s[120:120 + len(label)] = label
        b[8 * 512 + 1024:8 * 512 + 2048] = s
        self.assertIn('Label: Диск', self.invoke(b))
        s[120] = 0xff
        b[8 * 512 + 1024:8 * 512 + 2048] = s
        self.assertIn(r'Label: \xFF', self.invoke(b))

    def test_ext_size_outside(self):
        b = mbr_ext()
        s = ext_super(1000)
        b[8 * 512 + 1024:8 * 512 + 2048] = s
        self.assertIn('exceeds partition', self.invoke(b, ok=False))

    def test_ebr_chain(self):
        s = self.invoke(ebr_image())
        self.assertIn('Partition 5', s)
        self.assertIn('Partition 6', s)
        self.assertEqual(s.count('Filesystem: ext4'), 2)

    def test_ebr_loop(self):
        b = ebr_image()
        e = bytearray(b[220 * 512:221 * 512])
        mbr_entry(e, 1, 0x0f, 212, 238)
        b[220 * 512:221 * 512] = e
        self.assertIn('EBR loop', self.invoke(b, ok=False))

    def test_partition_outside(self):
        b = mbr_ext()
        mbr_entry(b, 0, 0x83, 250, 100)
        self.assertIn('partition bounds', self.invoke(b, ok=False))

    def test_overlapping_partitions(self):
        b = mbr_ext()
        mbr_entry(b, 1, 7, 100, 100)
        self.assertIn('Overlapping partitions', self.invoke(b, ok=False))

    def test_bad_mbr_signature(self):
        b = mbr_ext()
        b[510] = 0
        self.assertIn('Missing MBR signature', self.invoke(b, ok=False))

    def test_unknown_filesystem(self):
        b = bytearray(512 * 256)
        mbr_entry(b, 0, 0x83, 8, 200)
        self.assertIn('unknown or unsupported', self.invoke(b))

    def test_partition_filter(self):
        s = self.invoke(ebr_image(), options=['--partition', 6])
        self.assertNotIn('\nPartition 5\n', s)
        self.assertIn('\nPartition 6\n', s)

    def test_probe_reads_both_ends(self):
        b = mbr_ext()
        b[-512:] = bytes(range(256)) * 2
        s = self.invoke(b, 'probe')
        self.assertIn('Source type: disk image', s)
        self.assertIn('Access: read-only', s)
        self.assertIn(f'First sector: readable; CRC32=0x{zlib.crc32(b[:512]):08X}', s)
        self.assertIn(f'Last full sector (LBA 255): readable; CRC32=0x{zlib.crc32(b[-512:]):08X}', s)

    def test_probe_4kn(self):
        b = gpt_image(4096)
        s = self.invoke(b, 'probe', ['--sector-size', 4096])
        self.assertIn('Logical sector: 4096 bytes', s)
        self.assertIn(f'First sector: readable; CRC32=0x{zlib.crc32(b[:4096]):08X}', s)
        self.assertIn(f'Last full sector (LBA 255): readable; CRC32=0x{zlib.crc32(b[-4096:]):08X}', s)

    def test_probe_without_partition_table(self):
        self.assertIn('MBR signature: absent', self.invoke(bytes(1024), 'probe'))

    def test_probe_short_source(self):
        self.assertIn('smaller than one logical sector', self.invoke(bytes(100), 'probe', ok=False))

    def test_probe_rejects_partition_option(self):
        self.invoke(mbr_ext(), 'probe', ['--partition', 1], ok=False)

    def test_missing_source(self):
        with tempfile.TemporaryDirectory(prefix='diskinfo-missing-') as directory:
            result = subprocess.run([EXE, 'probe', str(Path(directory) / 'missing.img')],
                                    capture_output=True, encoding='utf-8', timeout=15)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('Cannot open source', result.stderr)

    def test_truncated_disk(self):
        self.invoke(bytes(100), ok=False)

    def test_bad_cli(self):
        for options in [['--sector-size', 513], ['--limit', 0], ['--partition', -1],
                        ['--partition', 99], ['--unknown', 1], ['--sector-size', 0]]:
            with self.subTest(options=options):
                self.invoke(mbr_ext(), options=options, ok=False)

    def test_random_corruption_does_not_crash(self):
        # Фиксированное зерно делает повреждения воспроизводимыми. Допустим обычный
        # отказ разбора (код 1), но не авария процесса и не зависание дольше timeout.
        rng = random.Random(5)
        with tempfile.TemporaryDirectory(prefix='diskinfo-fuzz-') as directory:
            path = Path(directory) / 'mutated.img'
            for source, command, options in [(mbr_ext(), 'inspect', []),
                                              (gpt_image(), 'inspect', []),
                                              (ntfs_image(), 'mft', ['--partition', '1', '--limit', '8'])]:
                for iteration in range(20):
                    b = bytearray(source)
                    for _ in range(8):
                        p = rng.randrange(len(b))
                        b[p] ^= rng.randrange(1, 256)
                    path.write_bytes(b)
                    result = subprocess.run([EXE, command, str(path), *options], capture_output=True,
                                            encoding='utf-8', timeout=15)
                    if result.returncode not in (0, 1):
                        saved = Path(EXE).parent / 'failed-mutation.img'
                        saved.write_bytes(b)
                        self.fail(f'{command}, iteration {iteration}, exit {result.returncode}; '
                                  f'fixture saved to {saved}: {result.stdout}{result.stderr}')


if __name__ == '__main__':
    if len(sys.argv) < 2:
        raise SystemExit('Usage: python tests/test_images.py PATH_TO_DISKINFO')
    EXE = str(Path(sys.argv.pop(1)).resolve())
    unittest.main()
