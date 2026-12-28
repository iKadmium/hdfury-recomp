#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Writes THIRD-PARTY-NOTICES.txt for a release package: the software of others
# in it, and the notices their licences ask us to pass on.
#
#   third-party-notices.py <windows|linux|android> <out.txt>
#   third-party-notices.py --check     every text is there, for every platform
#
# The texts come from the libraries' own files in external/ (at the versions
# the build uses) and, for what is not a submodule, from packaging/licenses/.
# Adding a library: add it to COMPONENTS here and to the README's Credits.
import os, re, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ALL = ('windows', 'linux', 'android')
RT = 'external/ps3recomp/'


def read(path):
    with open(os.path.join(ROOT, path), encoding='utf-8') as f:
        return f.read().replace('\r\n', '\n')


def tidy(text):
    return '\n'.join(l.rstrip() for l in text.strip('\n').split('\n'))


def whole(path):
    return lambda: tidy(read(path))


def comment(path, having='Copyright'):
    """The C comment with `having` in it, without its frame."""
    def get():
        for m in re.finditer(r'/\*.*?\*/', read(path), re.S):
            if having in m.group():
                body = m.group()[2:-2].split('\n')
                return tidy('\n'.join(re.sub(r'^\s*\*? ?', '', l, count=1) if l.lstrip().startswith('*') else l for l in body))
        raise ValueError(f'{path}: no comment with "{having}"')
    return get


def between(path, start, end):
    """From the line with `start` to before the line with `end` (None: the end)."""
    def get():
        text = read(path)
        at = text.index(start)
        return tidy(text[at:text.index(end, at) if end else len(text)])
    return get


def wayland():
    """Each protocol file's notice, once."""
    d = 'external/SDL/wayland-protocols'
    seen = []
    for name in sorted(os.listdir(os.path.join(ROOT, d))):
        m = re.search(r'<copyright>(.*?)</copyright>', read(f'{d}/{name}'), re.S)
        if m:
            text = '\n'.join(l.strip() for l in m.group(1).strip().split('\n'))
            if text not in seen:
                seen.append(text)
    if not seen:
        raise ValueError(f'{d}: no notices')
    return '\n\n'.join(seen)


APACHE = 'packaging/licenses/SPIRV-Tools.txt'
LGPL = RT + 'third_party/at3_standalone/COPYING.LGPLv2.1'
STB = 'This software is available under 2 licenses'

# name, what it is for, where it comes from, licence, platforms, texts
COMPONENTS = [
    ('ps3recomp', 'the runtime under the recompiled game', 'https://github.com/sp00nznet/ps3recomp (with our patches)', 'MIT', ALL,
     [whole(RT + 'LICENSE')]),
    ('ATRAC3 decoders from FFmpeg, by way of PPSSPP', 'audio decoding in ps3recomp; its source is in external/ps3recomp/third_party/at3_standalone',
     'https://github.com/hrydgard/ppsspp', 'LGPL-2.1-or-later', ALL, [whole(LGPL)]),
    ('stb_image, stb_image_write, stb_truetype', 'images and fonts in ps3recomp', 'https://github.com/nothings/stb', 'MIT or public domain', ALL,
     [between(RT + 'libs/codec/stb_image.h', STB, None)]),
    ('envytools', 'the RSX tile address calculation in ps3recomp', 'https://github.com/envytools/envytools', 'MIT', ALL,
     [comment(RT + 'libs/video/rsx_tiling.h', 'Marcelina')]),
    ('SDL 3', 'windows, input and sound', 'https://libsdl.org', 'Zlib', ALL, [whole('external/SDL/LICENSE.txt')]),
    ('HIDAPI', 'controllers, in SDL', 'https://github.com/libusb/hidapi', 'BSD-3-Clause (one of its choices)', ALL,
     [whole('external/SDL/src/hidapi/LICENSE-bsd.txt')]),
    ('FDLIBM', 'maths functions, in SDL', 'https://netlib.org/fdlibm', 'its own', ALL, [comment('external/SDL/src/libm/e_pow.c')]),
    ('yuv2rgb', 'video conversion, in SDL', 'https://github.com/descampsa/yuv2rgb', 'BSD-3-Clause', ALL, [whole('external/SDL/src/video/yuv2rgb/LICENSE')]),
    ('Controller types', 'controller names, in SDL', 'https://libsdl.org', 'Zlib', ALL, [comment('external/SDL/src/joystick/controller_type.c')]),
    ('X.Org key symbols, EDID parser and XSETTINGS client', 'X11 support, in SDL', 'https://www.x.org', 'MIT and similar', ('linux',),
     [comment('external/SDL/src/events/imKStoUCS.c'), comment('external/SDL/src/video/x11/edid-parse.c'),
      comment('external/SDL/src/video/x11/xsettings-client.c')]),
    ('Wayland protocols', 'Wayland support, in SDL', 'https://gitlab.freedesktop.org/wayland/wayland-protocols', 'MIT', ('linux',), [wayland]),
    ('RmlUi', 'the menus', 'https://github.com/mikke89/RmlUi', 'MIT', ALL,
     [whole('external/RmlUi/LICENSE.txt'), whole('external/RmlUi/Include/RmlUi/Core/Containers/LICENSE.txt'),
      whole('external/RmlUi/Source/Debugger/LICENSE.txt')]),
    ('FreeType', 'fonts in the menus. Portions of this software are copyright The FreeType Project (https://freetype.org). All rights reserved',
     'https://freetype.org', 'FreeType License (one of its choices)', ALL, [whole('external/freetype/docs/FTL.TXT')]),
    ('Atkinson Hyperlegible Next', 'a font in the menus', 'https://www.brailleinstitute.org/freefont', 'OFL-1.1', ALL,
     [whole('ui/assets/fonts/OFL-AtkinsonHyperlegibleNext.txt')]),
    ('Chakra Petch', 'a font in the menus', 'https://github.com/cadsondemak/Chakra-Petch', 'OFL-1.1', ALL, [whole('ui/assets/fonts/OFL-ChakraPetch.txt')]),
    ('Mbed TLS', 'checking and decrypting the game files', 'https://github.com/Mbed-TLS/mbedtls', 'Apache-2.0 (one of its choices)', ALL, [whole(APACHE)]),
    ('miniz', 'decompression', 'https://github.com/richgel999/miniz', 'MIT', ALL, [whole('external/miniz/LICENSE')]),
    ('minimp3', 'music decoding', 'https://github.com/lieff/minimp3', 'CC0-1.0', ALL, [whole('external/minimp3/LICENSE')]),
    ('glslang', 'building shaders', 'https://github.com/KhronosGroup/glslang', 'BSD-3-Clause and others', ALL, [whole('packaging/licenses/glslang.txt')]),
    ('SPIRV-Tools', 'optimising shaders', 'https://github.com/KhronosGroup/SPIRV-Tools', 'Apache-2.0', ALL, [whole(APACHE)]),
    ('SPIRV-Headers', 'building shaders', 'https://github.com/KhronosGroup/SPIRV-Headers', 'MIT and others', ALL, [whole('packaging/licenses/SPIRV-Headers.txt')]),
    ('AppImage type 2 runtime', 'starting the AppImage', 'https://github.com/AppImage/type2-runtime', 'MIT', ('linux',),
     [whole('packaging/licenses/appimage-runtime.txt')]),
    ('libfuse', 'in the AppImage runtime, whose repository builds it from source', 'https://github.com/libfuse/libfuse', 'LGPL-2.1', ('linux',), [whole(LGPL)]),
    ('squashfuse', 'in the AppImage runtime', 'https://github.com/vasi/squashfuse', 'BSD-2-Clause', ('linux',), [whole('packaging/licenses/squashfuse.txt')]),
    ('musl', 'in the AppImage runtime', 'https://musl.libc.org', 'MIT', ('linux',), [whole('packaging/licenses/musl.txt')]),
    ('Zstandard', 'in the AppImage runtime', 'https://github.com/facebook/zstd', 'BSD-3-Clause', ('linux',), [whole('packaging/licenses/zstd.txt')]),
    ('zlib', 'in the AppImage runtime', 'https://zlib.net', 'Zlib', ('linux',), [whole('packaging/licenses/zlib.txt')]),
]

INTRO = '''\
hdfury-recomp: third-party notices

hdfury-recomp itself is free software under the GNU General Public License,
version 3 or later: see LICENSE. Its complete source, that of the libraries
below that it builds included, is at
https://github.com/iKadmium/hdfury-recomp, under this release's tag.

This package also contains the software listed here, under the licences that
follow. A licence shared by several is given once.
'''


def notices(platform):
    out, given = [INTRO], {}
    rows = [c for c in COMPONENTS if platform in c[4]]
    width = max(len(c[0]) for c in rows)
    out.append('\n'.join(f'  {c[0]:<{width}}  {c[3]}' for c in rows) + '\n')
    for name, use, url, licence, _, texts in rows:
        out.append('=' * 78 + f'\n{name}\n  {use}\n  {url}\n  Licence: {licence}\n' + '=' * 78 + '\n')
        for get in texts:
            text = get()
            if len(text) < 80:
                raise ValueError(f'{name}: a licence text of {len(text)} characters')
            if text in given:
                out.append(f'(The same text as for {given[text]}, above.)\n')
            else:
                given[text] = name
                out.append(text + '\n')
    return '\n'.join(out)


def submodules_covered():
    """Every library in external/ is in the list."""
    named = {'SDL': 'SDL 3', 'freetype': 'FreeType', 'mbedtls': 'Mbed TLS'}
    have = {c[0] for c in COMPONENTS}
    missing = [d for d in sorted(os.listdir(os.path.join(ROOT, 'external')))
               if os.path.isdir(os.path.join(ROOT, 'external', d)) and named.get(d, d) not in have]
    if missing:
        raise ValueError('no notice for external/' + ', external/'.join(missing))


def main():
    if sys.argv[1:] == ['--check']:
        submodules_covered()
        for p in ALL:
            print(f'{p}: {len(notices(p).splitlines())} lines')
        return
    if len(sys.argv) != 3 or sys.argv[1] not in ALL:
        sys.exit('usage: third-party-notices.py <windows|linux|android> <out.txt> | --check')
    with open(sys.argv[2], 'w', encoding='utf-8', newline='\n') as f:
        f.write(notices(sys.argv[1]))


main()
