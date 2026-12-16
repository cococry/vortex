#!/usr/bin/env python3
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

import argparse, json, pathlib, shlex, subprocess, hashlib
ROOT=pathlib.Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--detailed', action='store_true')
detailed = parser.parse_args().detailed
directory = 'build-profiling' if detailed else 'build-comparison'
builds=[(ROOT/directory,'VT'),(ROOT/'profiling/dwl'/directory,'WLR')]
clients=[]
for build,prefix in builds:
 rows=json.loads((build/'compile_commands.json').read_text())
 client=next(r for r in rows if r['file'].endswith('TracyClient.cpp'))
 words=shlex.split(client['command'])
 for required in ['-O2','-fPIC','-pthread','-std=c++17','-DTRACY_ENABLE']:
  if required not in words:raise RuntimeError(f'{build}: Tracy missing {required}')
 if any(w.startswith('-O') and w!='-O2' for w in words):raise RuntimeError(f'{build}: conflicting optimization')
 if '.so.p' not in client['command']:raise RuntimeError(f'{build}: Tracy must be shared')
 for row in rows:
  if row['file'].endswith('.c') and not row['file'].lstrip('./').startswith('subprojects/'):
   has_comparison_flag = '-D'+prefix+'_PROFILE_COMPARISON' in shlex.split(row['command'])
   if has_comparison_flag == detailed:
    raise RuntimeError(f'{build}: C source has unexpected profiling mode: {row["file"]}')
 source=(pathlib.Path(client['directory'])/client['file']).resolve().parent
 digest=hashlib.sha256()
 for file in sorted(source.rglob('*')):
  if file.is_file() and file.suffix in ['.h','.hpp','.c','.cpp']:
   digest.update(str(file.relative_to(source)).encode());digest.update(file.read_bytes())
 clients.append(digest.hexdigest())
 print(f'{build.name}: shared Tracy -O2, C profiling flags, source {clients[-1][:16]} OK')
if len(set(clients))!=1:raise RuntimeError('Tracy public source trees differ')
for binary in [ROOT/directory/'vortex',ROOT/'profiling/dwl/dwl'/directory/'dwl']:
 deps=subprocess.check_output(['ldd',str(binary)],text=True)
 if 'tracy' not in deps.lower():raise RuntimeError(f'{binary}: shared Tracy dependency missing')
print('Tracy build audit passed')
