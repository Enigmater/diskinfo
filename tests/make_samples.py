"""Create reproducible demonstration images in the given directory."""
from pathlib import Path
import sys

destination = Path(sys.argv[1] if len(sys.argv) > 1 else 'build/samples')
from test_images import mbr_ext, gpt_image, ntfs_image, ebr_image

destination.mkdir(parents=True, exist_ok=True)
# Используем те же генераторы, что и автоматические тесты: примеры легко воспроизвести.
for name, data in [('mbr-ext4.img', mbr_ext()), ('gpt-ext4.img', gpt_image()),
                   ('gpt-4kn-ext4.img', gpt_image(4096)),
                   ('mbr-ntfs.img', ntfs_image()), ('ebr-ext4.img', ebr_image())]:
    path = destination / name
    path.write_bytes(data)
    print(path)
