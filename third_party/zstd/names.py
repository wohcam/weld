"""Writes src/format/zstd_bmi2_names.hpp, which gives the second build of zstd's decoder names of its own.

Run it after replacing the files here with those of a new zstd release.
"""

import pathlib
import re

here = pathlib.Path(__file__).resolve().parent
api = set()
for header in ('zstd.h', 'zstd_errors.h'):
    text = (here / header).read_text(encoding='utf-8')
    api.update(re.findall(r'ZSTD(?:LIB|ERRORLIB)_(?:STATIC_)?API\b[^;(]*?\b(ZSTD_\w+)\s*\(', text))

# common/zstd_common.c is not built a second time: its #undef of ZSTD_isError would undo any renaming.
api -= {'ZSTD_versionNumber', 'ZSTD_versionString', 'ZSTD_isError', 'ZSTD_getErrorName', 'ZSTD_getErrorCode',
        'ZSTD_getErrorString'}

lines = ['#pragma once', '']
lines += [f'#define {name} weld_bmi2_{name}' for name in sorted(api)]
target = here.parent.parent / 'src' / 'format' / 'zstd_bmi2_names.hpp'
target.write_bytes(('\n'.join(lines) + '\n').encode('ascii'))
