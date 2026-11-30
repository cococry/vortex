# Copyright (c) 2026 Luca Machiedo
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.

"""Incremental build helpers shared by the comparison builders."""
import configparser
import json
from pathlib import Path
import subprocess
import time


def run_build(command, label):
    started = time.monotonic()
    subprocess.run(command, check=True)
    print(f'{label}: finished in {time.monotonic() - started:.2f}s', flush=True)


def configure(build, source, options):
    build = Path(build)
    try:
        actual = {row['name']: row['value'] for row in json.loads(
            (build / 'meson-info/intro-buildoptions.json').read_text())}
    except (OSError, ValueError, KeyError):
        actual = {}
    # Meson omits some per-subproject built-in options from introspection.
    recorded = configparser.ConfigParser(interpolation=None, delimiters=('=',))
    recorded.read(build / 'meson-private/cmd_line.txt')
    def encode(value):
        if isinstance(value, list):
            return ','.join(value) if value else '[]'
        return str(value).lower() if isinstance(value, bool) else str(value)
    def matches(key, value):
        if key in actual:
            return actual[key] == value
        return ':' in key and recorded.get('options', key, fallback=None) == encode(value)
    if (build / 'build.ninja').exists() and all(matches(k, v) for k, v in options.items()):
        print(f'{build.name}: configuration unchanged', flush=True)
        # Ninja still checks Meson inputs and regenerates when they change.
        return
    command = ['meson', 'setup']
    if (build / 'build.ninja').exists():
        command.append('--reconfigure')
    command += [str(build), str(source)]
    for key, value in options.items():
        command.append(f'-D{key}={encode(value)}')
    subprocess.run(command, check=True)


def write_changed(path, content):
    path = Path(path)
    if not path.exists() or path.read_text() != content:
        path.write_text(content)
