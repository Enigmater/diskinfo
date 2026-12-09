"""Optional Windows build with portable LLVM-MinGW, without changing PATH."""
import os
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
available = sorted(root.glob('.tools/llvm-mingw-*/bin/x86_64-w64-mingw32-clang++.exe'))
# Явный путь имеет приоритет; иначе ищем компилятор, скачанный bootstrap_llvm.py.
if len(sys.argv) > 1:
    compiler = Path(sys.argv[1]).resolve()
elif available:
    compiler = available[-1]
else:
    raise SystemExit('Run python tests/bootstrap_llvm.py or supply a compiler path')
target = sys.argv[2] if len(sys.argv) > 2 else 'windows'
sanitize = target == 'windows-asan'
# AddressSanitizer — дополнительная сборка для поиска ошибок обращения к памяти.
if target not in ('windows', 'windows-asan'):
    raise SystemExit('Supported modes: windows, windows-asan. For Linux use CMake.')
env = os.environ.copy()
(root / 'build').mkdir(exist_ok=True)
args = [str(compiler)]
args += ['-std=c++17', '-fintegrated-cc1', '-Wall', '-Wextra', '-Wpedantic', '-Wconversion']
# -municode выбирает wmain, -static включает библиотеки C++ в обычный исполняемый файл.
args += ['-DNOMINMAX', '-DWIN32_LEAN_AND_MEAN', '-municode', '-static']
output = 'build/diskinfo-asan.exe' if sanitize else 'build/diskinfo.exe'
if sanitize:
    args += ['-fsanitize=address', '-g', '-fno-omit-frame-pointer']
args += ['src/main.cpp', 'src/disk.cpp', 'src/partitions.cpp', 'src/filesystems.cpp',
         'src/platform.cpp', 'src/hash.cpp', 'src/backup.cpp', '-o', output]
print('Building', target, 'with', compiler, flush=True)
result = subprocess.run(args, cwd=root, env=env)
# Передаём код компилятора вызывающей оболочке, чтобы не скрыть неудачную сборку.
print('Compiler exit:', result.returncode)
raise SystemExit(result.returncode)
