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

import argparse
import csv
import ctypes
import hashlib
import json
import os
from pathlib import Path
import re
import signal
import socket
import statistics
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'profiling'))
from host_display import HostDisplay
from process_cpu import ProcessCPU
from process_gpu import ProcessGPU

TOOLS = ROOT / 'profiling/.cache/tools'
SCOPES = {'compare.frame', 'compare.client_commit'}
BUILD_DIRS = {'profiled': 'build-comparison', 'release': 'build-control', 'detailed': 'build-profiling'}
RENDER_ENV = (
    'WAYLAND_DEBUG', 'MESA_LOADER_DRIVER_OVERRIDE', 'LIBGL_ALWAYS_SOFTWARE', 'GALLIUM_DRIVER',
    'WLR_RENDERER', 'WLR_DRM_DEVICES', 'WLR_DRM_NO_ATOMIC', 'WLR_DRM_NO_MODIFIERS',
    'WLR_RENDER_DRM_DEVICE', 'WLR_RENDERER_ALLOW_SOFTWARE', 'WLR_RENDERER_FORCE_SOFTWARE',
    'VT_DRM_PREFERRED_MODE', 'VT_DRM_NO_ATOMIC', 'VT_DRM_NO_DIRECT_SCANOUT',
    'VT_DRM_NO_LAYER_PLAN_CACHE', 'VT_DRM_NO_HARDWARE_CURSOR', 'VT_GL_DRM_FLIP_PROBE',
)


def arguments(argv=None):
    parser = argparse.ArgumentParser(prog='profile-compare.sh', usage='%(prog)s [options] [-- SCRIPT [ARG ...]]')
    parser.add_argument('--renderer', choices=['opengl', 'vulkan'], default='opengl', help='Renderer (default: opengl)')
    parser.add_argument('--seconds', metavar='N', type=float, default=30, help='Seconds per run (default: 30)')
    parser.add_argument('--repeats', metavar='N', type=int, default=3, help='Runs per build (default: 3)')
    parser.add_argument('--output', metavar='DIR', type=Path, help='Results directory')
    parser.add_argument('-j', '--jobs', metavar='N', type=int, default=os.cpu_count() or 1, help='Parallel build jobs')
    parser.add_argument('--no-build', action='store_true', help='Skip compilation')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--release-only', action='store_true', help='Compare release builds only')
    mode.add_argument('--detailed', action='store_true', help='Trace individual functions')
    parser.add_argument('--width', metavar='PX', type=int, default=1024, help='X11 window width (default: 1024)')
    parser.add_argument('--height', metavar='PX', type=int, default=768, help='X11 window height (default: 768)')
    parser.add_argument('workload', metavar='SCRIPT', nargs=argparse.REMAINDER, help='Bash workload and arguments')
    args = parser.parse_args(argv)
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    if args.seconds < 1 or args.repeats < 1 or args.width < 1 or args.height < 1:
        parser.error('seconds, repeats and dimensions must be positive (seconds >= 1)')
    if args.workload and args.workload[0] == '--':
        args.workload = args.workload[1:]
    args.workload = args.workload or [str(ROOT / 'scripts/profile-workload.sh')]
    script = Path(args.workload[0]).resolve()
    if not script.is_file():
        parser.error(f'workload script does not exist: {script}')
    args.workload[0] = str(script)
    return args


def backend_hint(env):
    # Used for module paths and observations only; neither compositor is given
    # a backend-selection flag or WLR_BACKENDS override.
    if 'WAYLAND_DISPLAY' in env:
        return 'wl'
    if 'WAYLAND_SOCKET' in env:
        raise RuntimeError('WAYLAND_SOCKET-only sessions have different auto-selection rules; set WAYLAND_DISPLAY')
    return 'x11' if 'DISPLAY' in env else 'drm'


def binary(kind, mode):
    directory = BUILD_DIRS[mode]
    return ROOT / directory / 'vortex' if kind == 'vortex' else ROOT / 'profiling/dwl/dwl' / directory / 'dwl'


def backend_module(executable, backend):
    folder, name = {'x11': ('x11', 'x11'), 'wl': ('wayland', 'wl'), 'drm': ('drm', 'drm')}[backend]
    return executable.parent / 'src/backends' / folder / f'lib{name}-backend.so'


def compositor_command(kind, executable, renderer, backend):
    if kind == 'dwl':
        return [str(executable)]
    # -bp selects a module artifact, not a backend. Auto-selection remains in
    # Vortex, while the installed backend cannot shadow the measured build.
    return [str(executable), '-r', renderer, '-bp', str(backend_module(executable, backend))]


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def descendants():
    parents = {}
    for path in Path('/proc').glob('[0-9]*/stat'):
        try:
            parents[int(path.parent.name)] = int(path.read_text().rsplit(')', 1)[1].split()[1])
        except (OSError, ValueError, IndexError):
            pass
    found = {os.getpid()}
    while True:
        children = {pid for pid, parent in parents.items() if parent in found}
        expanded = found | children
        if expanded == found:
            return found - {os.getpid()}
        found = expanded


def cleanup(processes):
    # Subreaping also catches browsers/clients which daemonize into new groups.
    for sig, timeout in [(signal.SIGTERM, 2), (signal.SIGKILL, 1)]:
        for process in reversed(processes):
            try:
                os.killpg(process.pid, sig)
            except ProcessLookupError:
                pass
        for pid in descendants():
            try:
                os.kill(pid, sig)
            except ProcessLookupError:
                pass
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            for process in processes:
                process.poll()
            try:
                while os.waitpid(-1, os.WNOHANG)[0]:
                    pass
            except ChildProcessError:
                return
            if not descendants():
                return
            time.sleep(.02)


def start(command, log, env, processes, files):
    stream = log.open('w')
    files.append(stream)
    process = subprocess.Popen(command, stdout=stream, stderr=subprocess.STDOUT,
                               env=env, start_new_session=True)
    processes.append(process)
    return process


def wait_until(predicate, compositor, description, timeout=20):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if compositor.poll() is not None:
            raise RuntimeError(f'compositor exited while waiting for {description}')
        result = predicate()
        if result:
            return result
        time.sleep(.05)
    raise RuntimeError(f'timed out waiting for {description}')


def sockets(runtime):
    return {p.name: p.stat().st_ino for p in runtime.glob('wayland-*') if p.is_socket()}


def x11_geometry(kind, width, height):
    tree = subprocess.check_output(['xwininfo', '-root', '-tree'], text=True)
    title = 'Vortex Nested X11' if kind == 'vortex' else 'wlroots - X11-1'
    matches = [re.search(r'0x[0-9a-f]+', line).group() for line in tree.splitlines() if title in line]
    if not matches:
        return None
    if len(matches) != 1:
        raise RuntimeError(f'expected one {kind} X11 window; close other nested {kind} instances')
    xid = int(matches[0], 16)
    x = ctypes.CDLL('libX11.so.6')
    x.XOpenDisplay.restype = ctypes.c_void_p
    x.XResizeWindow.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_uint, ctypes.c_uint]
    x.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
    x.XCloseDisplay.argtypes = [ctypes.c_void_p]
    display = x.XOpenDisplay(None)
    if not display:
        raise RuntimeError('cannot open host X11 display')
    try:
        x.XResizeWindow(display, xid, width, height)
        x.XSync(display, 0)
    finally:
        x.XCloseDisplay(display)
    return xid


def output_signature(outputs):
    return sorted((o['width'], o['height'], o['scale'], o.get('transform', 0)) for o in outputs)


def output_key(output):
    return output['width'], output['height'], output['scale'], output.get('transform', 0)


def compare_outputs(reference, actual):
    if output_signature(reference) != output_signature(actual):
        raise RuntimeError('output dimensions/scale/transform differ between runs; use identical host window layouts')
    for before, after in zip(sorted(reference, key=output_key), sorted(actual, key=output_key)):
        a, b = before.get('refresh_mhz', 0), after.get('refresh_mhz', 0)
        if a and b and abs(a - b) > 100:
            raise RuntimeError('output refresh rates differ between runs')


def workload_environment(parent, display, workdir):
    env = parent.copy()
    env['WAYLAND_DISPLAY'] = display
    for key in ['DISPLAY', 'WAYLAND_SOCKET', 'TRACY_PORT', 'WLR_BACKENDS', 'WLR_RENDERER']:
        env.pop(key, None)
    for key, value in {'MOZ_ENABLE_WAYLAND': '1', 'GDK_BACKEND': 'wayland',
                       'QT_QPA_PLATFORM': 'wayland', 'SDL_VIDEODRIVER': 'wayland'}.items():
        env.setdefault(key, value)
    env['PROFILE_COMPARE_WORKDIR'] = str(workdir)
    env['XDG_CACHE_HOME'] = str(workdir / 'cache')
    return env


def compositor_environment(parent, renderer):
    env = parent.copy()
    env.pop('WLR_BACKENDS', None)
    env['WLR_RENDERER'] = 'gles2' if renderer == 'opengl' else 'vulkan'
    env['WLR_X11_OUTPUTS'] = env['WLR_WL_OUTPUTS'] = '1'
    env.setdefault('XCURSOR_THEME', 'Adwaita')
    return env


def verify_vortex_renderer(log, renderer):
    choices = re.findall(r'Implemented (OpenGL|Vulkan) renderer', log)
    expected = 'OpenGL' if renderer == 'opengl' else 'Vulkan'
    if not choices or choices[-1] != expected:
        raise RuntimeError('Vortex renderer selection failed or fell back; inspect compositor.log')


def acquire(args, kind, mode, repeat, output, reference):
    directory = output / f'{repeat:02d}-{kind}-{mode}'
    directory.mkdir()
    workdir = directory / 'work'
    workdir.mkdir()
    (workdir / 'cache').mkdir()
    env = compositor_environment(os.environ, args.renderer)
    with socket.socket() as reservation:
        reservation.bind(('127.0.0.1', 0))
        port = reservation.getsockname()[1]
    env['TRACY_PORT'] = str(port)
    backend = backend_hint(env)
    executable = binary(kind, mode).resolve()
    expected = args.artifact_hashes[f'{kind}-{mode}']
    if sha256(executable) != expected:
        raise RuntimeError('compositor binary changed during comparison')
    if sha256(Path(args.workload[0])) != args.workload_hash:
        raise RuntimeError('workload script changed during comparison')
    command = compositor_command(kind, executable, args.renderer, backend)
    runtime = Path(env['XDG_RUNTIME_DIR'])
    previous = sockets(runtime)
    processes, files = [], []
    host = None
    last_output_probe = 'not queried yet'
    try:
        if backend == 'x11':
            host = HostDisplay()
        compositor_env = env
        if kind == 'vortex' and backend == 'drm':
            compositor_env = env | {'VT_DRM_PREFERRED_MODE': '1'}
        compositor = start(command, directory / 'compositor.log', compositor_env, processes, files)
        def new_socket():
            candidates = [name for name, inode in sockets(runtime).items() if previous.get(name) != inode]
            if len(candidates) > 1:
                raise RuntimeError('multiple new Wayland sockets; another compositor started during acquisition')
            return candidates[0] if candidates else None
        display = wait_until(new_socket, compositor, 'Wayland socket')
        client_env = workload_environment(env, display, workdir)
        xid = wait_until(lambda: x11_geometry(kind, args.width, args.height), compositor,
                         'X11 window') if backend == 'x11' else None
        def query_outputs():
            nonlocal last_output_probe
            try:
                probe = subprocess.run([str(TOOLS / 'output-info')], env=client_env,
                                       text=True, capture_output=True, timeout=3)
                last_output_probe = f'exit={probe.returncode}, stdout={probe.stdout.strip()!r}, stderr={probe.stderr.strip()!r}'
                if probe.returncode:
                    return None
                data = json.loads(probe.stdout)
            except (subprocess.SubprocessError, ValueError) as error:
                last_output_probe = str(error)
                return None
            if not data:
                return None
            if xid and any(o['width'] != args.width or o['height'] != args.height for o in data):
                return None
            return data
        outputs = wait_until(query_outputs, compositor, 'settled output configuration')
        time.sleep(.3)
        outputs = query_outputs() or outputs
        if reference is not None:
            compare_outputs(reference, outputs)
        monitor = start([str(TOOLS / 'output-info'), '--watch'], directory / 'output-events.log',
                        client_env, processes, files)
        time.sleep(.1)
        log = (directory / 'compositor.log').read_text()
        mappings = Path(f'/proc/{compositor.pid}/maps').read_text()
        mapped = {Path(line.split()[-1]).resolve() for line in mappings.splitlines()
                  if line.split()[-1].startswith('/')}
        (directory / 'loaded-maps.txt').write_text(mappings)
        if kind == 'vortex':
            verify_vortex_renderer(log, args.renderer)
            module = backend_module(executable, backend).resolve()
            if module not in mapped:
                raise RuntimeError('Vortex did not load the matching build backend module')
        else:
            module = (ROOT / 'profiling/dwl' / BUILD_DIRS[mode] / 'libwlroots-0.21.so').resolve()
            if module not in mapped:
                raise RuntimeError('dwl did not load the matching build wlroots library')
        if mode == 'release':
            names = [p.read_text().strip() for p in Path(f'/proc/{compositor.pid}/task').glob('*/comm')]
            if any(name.startswith('Tracy') for name in names):
                raise RuntimeError('release compositor still has Tracy threads')
        capture = None
        if mode != 'release':
            capture_log = directory / 'capture.log'
            capture = start(['stdbuf', '-oL', str(TOOLS / 'tracy-capture'), '-a', '127.0.0.1', '-p', str(port),
                             '-o', str(directory / 'capture.tracy')], capture_log, env, processes, files)
            def connected():
                if capture.poll() is not None:
                    raise RuntimeError('Tracy connection failed; inspect capture.log')
                return 'Timer resolution:' in capture_log.read_text(errors='replace')
            wait_until(connected, compositor, 'Tracy connection')
        clock = ProcessCPU(compositor.pid)
        gpu = ProcessGPU(compositor.pid)
        cpu_start = clock.read()
        begin = time.monotonic_ns()
        workload = start(['bash', *args.workload], directory / 'workload.log', client_env, processes, files)
        deadline = begin + int(args.seconds * 1e9)
        while time.monotonic_ns() < deadline:
            if compositor.poll() is not None:
                raise RuntimeError('compositor exited during workload')
            if workload.poll() not in (None, 0):
                raise RuntimeError(f'workload exited with status {workload.returncode}; inspect workload.log')
            time.sleep(min(.05, max(0, (deadline - time.monotonic_ns()) / 1e9)))
        end = time.monotonic_ns()
        cpu_end = clock.read()
        gpu_result = gpu.elapsed()
        if workload.poll() not in (None, 0):
            raise RuntimeError(f'workload exited with status {workload.returncode}')
        if host:
            host.check()
        if capture:
            capture.send_signal(signal.SIGINT)
            capture.wait(timeout=30)
            if capture.returncode:
                raise RuntimeError('Tracy capture failed; inspect capture.log')
        if sha256(executable) != expected or sha256(Path(args.workload[0])) != args.workload_hash:
            raise RuntimeError('workload script or compositor binary changed during acquisition')
        if monitor.poll() is not None:
            raise RuntimeError('output observer exited')
        allowed = set(output_signature(outputs))
        events = [json.loads(line) for line in (directory / 'output-events.log').read_text().splitlines() if line]
        if not events or any((e['width'], e['height'], e['scale'], e.get('transform', 0)) not in allowed for e in events):
            raise RuntimeError('output geometry changed during workload')
        metadata = dict(compositor=kind, mode=mode, repeat=repeat, backend=backend, renderer=args.renderer,
                        command=command, workload=args.workload, workload_sha256=args.workload_hash,
                        render_environment={key: compositor_env[key] for key in RENDER_ENV if key in compositor_env},
                        binary_sha256=expected, outputs=outputs, begin_ns=begin, end_ns=end,
                        wall_seconds=(end - begin) / 1e9, cpu_seconds=(cpu_end - cpu_start) / 1e9,
                        cpu_clock_resolution=clock.resolution, wayland_display=display,
                        workload_exit_status=workload.poll())
        metadata['cpu_percent'] = 100 * metadata['cpu_seconds'] / metadata['wall_seconds']
        metadata.update(gpu_result)
        metadata['gpu_ms_per_second'] = gpu_rate([metadata])
        metadata['backend_library'] = str(module)
        metadata['backend_library_sha256'] = sha256(module)
        (directory / 'run.json').write_text(json.dumps(metadata, indent=2) + '\n')
        timing = (f"n/a ({metadata['gpu_error']})" if 'gpu_error' in metadata
                  else f"{metadata['gpu_ms_per_second']:.2f} ms/s")
        print(f"  {kind:6} {mode:8}: CPU {metadata['cpu_percent']:.2f}%, GPU {timing}", flush=True)
        return directory, metadata
    except (RuntimeError, subprocess.SubprocessError) as error:
        path = directory / 'compositor.log'
        tail = '\n'.join(path.read_text(errors='replace').splitlines()[-40:]) if path.exists() else '(no compositor log)'
        details = (f'{kind} {mode}, renderer={args.renderer}, backend={backend}: {error}\n'
                   f'Last output probe: {last_output_probe}\n'
                   f'Compositor log: {path}\n{tail}')
        (directory / 'startup-or-run-error.txt').write_text(details + '\n')
        raise RuntimeError(details) from error
    finally:
        cleanup(processes)
        for stream in files:
            stream.close()
        if host:
            host.close()


def frame_statistics(events, begin, end):
    frames = []
    with events.open() as stream:
        for row in csv.DictReader(stream):
            if row['name'] not in SCOPES:
                raise RuntimeError(f'coarse capture contains unexpected scope: {row["name"]}')
            duration = int(row['exec_time_ns'])
            if duration <= 0:
                continue  # An open zone can be cut off by capture shutdown.
            match = re.match(r'^(\d+)\s+\[0x[0-9a-fA-F]+\]$', row.get('value', ''))
            if not match:
                raise RuntimeError('coarse timestamp missing; rebuild both profiled compositors')
            stamp = int(match.group(1))
            if row['name'] == 'compare.frame' and begin <= stamp < end and duration > 0:
                frames.append(duration)
    return dict(frame_count=len(frames), frame_total_ns=sum(frames),
                mean_frame_us=statistics.mean(frames) / 1000 if frames else None)


def export_events(directory):
    events = directory / 'events.csv'
    with events.open('w') as stream:
        subprocess.run([str(TOOLS / 'tracy-csvexport'), '-u', str(directory / 'capture.tracy')],
                       stdout=stream, check=True)
    return events


def gpu_rate(runs, per_frame=False):
    if any(run['gpu_total_ns'] is None for run in runs):
        return None

    total = sum(run['gpu_total_ns'] for run in runs)
    if per_frame:
        frames = sum(run['frame_count'] for run in runs)
        return total / frames / 1000 if frames else None

    return total / sum(run['wall_seconds'] for run in runs) / 1e6


def summarize(runs, output):
    for directory, result in runs:
        if result['mode'] != 'profiled':
            continue
        events = export_events(directory)
        result.update(frame_statistics(events, result['begin_ns'], result['end_ns']))
        result['gpu_us_per_frame_stage'] = gpu_rate([result], per_frame=True)
        (directory / 'run.json').write_text(json.dumps(result, indent=2) + '\n')
    rows = []
    for kind in sorted({r['compositor'] for _, r in runs}):
        profiled = [r for _, r in runs if r['compositor'] == kind and r['mode'] == 'profiled']
        release = [r for _, r in runs if r['compositor'] == kind and r['mode'] == 'release']
        row = dict(compositor=kind, renderer=release[0]['renderer'],
                   release_gpu_ms_per_second=gpu_rate(release),
                   release_cpu_percent=100 * sum(r['cpu_seconds'] for r in release) / sum(r['wall_seconds'] for r in release))
        if profiled:
            count = sum(r['frame_count'] for r in profiled)
            seconds = sum(r['wall_seconds'] for r in profiled)
            row.update(gpu_us_per_frame_stage=gpu_rate(profiled, per_frame=True),
                       profiled_gpu_ms_per_second=gpu_rate(profiled),
                       mean_frame_us=sum(r['frame_total_ns'] for r in profiled) / count / 1000 if count else None,
                       profiled_cpu_percent=100 * sum(r['cpu_seconds'] for r in profiled) / seconds,
                       profiled_frame_stages_per_second=count / seconds, frame_samples=count)
        rows.append(row)

    columns = [('compositor', 'Compositor'), ('renderer', 'Renderer'), ('mean_frame_us', 'Mean frame (profiled, us)'),
               ('profiled_cpu_percent', 'CPU profiled (%)'), ('release_cpu_percent', 'CPU release (%)'),
               ('profiled_frame_stages_per_second', 'Frame stages/s'), ('gpu_us_per_frame_stage', 'GPU/stage (profiled, us)'),
               ('profiled_gpu_ms_per_second', 'GPU profiled (ms/s)'), ('release_gpu_ms_per_second', 'GPU release (ms/s)')]
    columns = [(key, title) for key, title in columns if key in rows[0]]
    table = ['| ' + ' | '.join(title for _, title in columns) + ' |',
             '| ' + ' | '.join(['---', '---'] + ['---:'] * (len(columns) - 2)) + ' |']
    for row in rows:
        values = [row[key] for key, _ in columns]
        cells = ['n/a' if v is None else f'{v:.2f}' if isinstance(v, float) else str(v) for v in values]
        table.append('| ' + ' | '.join(cells) + ' |')
    text = '\n'.join(table) + '\n\nCPU is percent of one logical core. Release builds contain no Tracy.\n'
    if 'frame_samples' in rows[0]:
        text += 'Mean frame time uses coarse profiled samples inside the workload window. GPU/stage divides engine time by profiled frame stages.\n'
    text += 'GPU time sums compositor DRM engine time, including overlapping work. For n/a see gpu_error in run.json.\n'
    (output / 'summary.md').write_text(text)
    (output / 'summary.json').write_text(json.dumps(dict(results=rows, runs=[r for _, r in runs]), indent=2) + '\n')
    with (output / 'summary.csv').open('w') as stream:
        writer = csv.DictWriter(stream, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)
    print('\n' + text, flush=True)
    print(f'Results: {output}', flush=True)


def audit_release(compare_config):
    dwl = ROOT / 'profiling/dwl/dwl'
    if compare_config and (dwl / 'build-comparison/config.h').read_bytes() != (dwl / 'build-control/config.h').read_bytes():
        raise RuntimeError('dwl profiled/release config.h files differ; use the same configuration in both builds')
    for kind in ['vortex', 'dwl']:
        executable = binary(kind, 'release')
        dependencies = subprocess.check_output(['ldd', str(executable)], text=True)
        if 'tracy' in dependencies.lower():
            raise RuntimeError(f'{kind} release build links Tracy')


def run_logged(command, log, label):
    print(f'[{label}]', flush=True)
    started = time.monotonic()
    env = os.environ.copy()
    env['PYTHONUNBUFFERED'] = '1'
    with subprocess.Popen(command, cwd=ROOT, env=env, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True, bufsize=1) as process:
        for line in process.stdout:
            sys.stdout.write(line)
            sys.stdout.flush()
            log.write(line)
            log.flush()
        status = process.wait()
    if status:
        raise subprocess.CalledProcessError(status, command)
    print(f'[{label}: {time.monotonic() - started:.2f}s]', flush=True)


def check_modes_cached(log):
    # These are compiler regression tests, not measurement work. Repeat them
    # after relevant code or any measured executable changes, never every run.
    inputs = [ROOT / path for path in [
        'profiling/check_modes.py', 'src/core/profiling.h',
        'profiling/dwl/include/util/profiling.h', 'profiling/dwl/dwl/profiling.h',
        'subprojects/runara/src/profiling.h', 'subprojects/runara/src/vulkan/backend.c',
    ]]
    inputs += [binary(kind, mode) for kind in ['vortex', 'dwl'] for mode in ['profiled', 'release']]
    inputs += sorted((ROOT/'subprojects/runara/include').rglob('*.h'))
    inputs += sorted((ROOT/'subprojects/tracy/public').rglob('*.h'))
    digest = hashlib.sha256()
    for path in inputs:
        digest.update(str(path).encode())
        digest.update(path.read_bytes())
    fingerprint = digest.hexdigest()
    stamp = ROOT / 'profiling/.cache/mode-checks.sha256'
    if stamp.is_file() and stamp.read_text() == fingerprint:
        print('[Profiling compiler checks: unchanged, using successful cached result]', flush=True)
        return
    run_logged([sys.executable, str(ROOT/'profiling/check_modes.py')], log, 'Profiling compiler checks')
    stamp.parent.mkdir(parents=True, exist_ok=True)
    stamp.write_text(fingerprint)


def main(argv=None):
    args = arguments(argv)
    if not os.environ.get('XDG_RUNTIME_DIR'):
        raise RuntimeError('XDG_RUNTIME_DIR is required')
    backend = backend_hint(os.environ)
    if backend == 'drm' and (not os.isatty(0) or not re.fullmatch(r'/dev/tty\d+', os.ttyname(0))):
        raise RuntimeError('DRM auto-selection requires an active physical VT; X11/Wayland sessions use their inherited display')
    # Adopt orphaned workload descendants so daemonized clients cannot leak into
    # subsequent runs. No unrelated desktop processes are included in cleanup.
    if ctypes.CDLL(None).prctl(36, 1, 0, 0, 0) != 0:
        raise RuntimeError('cannot enable child subreaping for workload cleanup')
    output = (args.output or ROOT / 'profiling/results' / time.strftime('compare-%Y%m%d-%H%M%S')).resolve()
    output.mkdir(parents=True, exist_ok=False)
    print(f'Backend: automatic ({backend}); renderer: {args.renderer}; results: {output}', flush=True)
    modes = ['release'] if args.release_only else ['detailed'] if args.detailed else ['profiled', 'release']
    build_modes = {'release': 'off', 'profiled': 'comparison', 'detailed': 'detailed'}
    required_tools = ['output-info']
    if not args.release_only:
        required_tools.extend(['tracy-capture', 'tracy-csvexport'])
    try:
        with (output / 'build.log').open('w') as log:
            if not args.no_build:
                for mode in modes:
                    run_logged([sys.executable, str(ROOT / 'profiling/build.py'), '--mode', build_modes[mode], '--jobs', str(args.jobs)],
                               log, f'Compositor builds: {mode}')
                tools_command = [sys.executable, str(ROOT / 'profiling/tools/build.py'), '--jobs', str(args.jobs)]
                if args.release_only:
                    tools_command.append('--output-info-only')
                run_logged(tools_command, log, 'Profiling tools')
            if not args.release_only:
                audit = [sys.executable, str(ROOT / 'profiling/check_builds.py')]
                if args.detailed:
                    audit.append('--detailed')
                run_logged(audit, log, 'Tracy build audit')
            if args.detailed:
                dwl = ROOT / 'profiling/dwl/dwl'
                baseline = dwl / 'build-comparison/config.h'
                if baseline.is_file() and baseline.read_bytes() != (dwl / 'build-profiling/config.h').read_bytes():
                    raise RuntimeError('dwl coarse and detailed config.h files differ')
            else:
                if not args.release_only:
                    check_modes_cached(log)
                audit_release(compare_config=not args.release_only)
            for tool in required_tools:
                if not (TOOLS / tool).is_file():
                    raise RuntimeError(f'missing tool {tool}; run without --no-build')
        (output / 'workload.sh').write_bytes(Path(args.workload[0]).read_bytes())
        args.workload_hash = sha256(output / 'workload.sh')
        args.artifact_hashes = {f'{kind}-{mode}': sha256(binary(kind, mode))
                                for kind in ['dwl', 'vortex'] for mode in modes}
        source = subprocess.run(['git', '-C', str(ROOT), 'diff', 'HEAD'], text=True, capture_output=True, check=True)
        (output / 'source.diff').write_text(source.stdout)
        for name, checkout in [('runara', ROOT / 'subprojects/runara'), ('wlroots', ROOT / 'profiling/dwl')]:
            if (checkout / '.git').exists():
                diff = subprocess.check_output(['git', '-C', str(checkout), 'diff', 'HEAD'], text=True)
                (output / f'{name}-source.diff').write_text(diff)
        (output / 'configuration.json').write_text(json.dumps(dict(
            backend=backend, renderer=args.renderer, seconds=args.seconds, repeats=args.repeats, modes=modes,
            workload=args.workload, workload_sha256=args.workload_hash, binary_sha256=args.artifact_hashes,
            git_head=subprocess.check_output(['git', '-C', str(ROOT), 'rev-parse', 'HEAD'], text=True).strip(),
            parent_display=os.environ.get('DISPLAY'), parent_wayland_display=os.environ.get('WAYLAND_DISPLAY'),
            runara_wrap=(ROOT / 'subprojects/runara.wrap').read_text()), indent=2) + '\n')
        runs, reference = [], None
        for repeat in range(1, args.repeats + 1):
            order = ['dwl', 'vortex'] if repeat % 2 else ['vortex', 'dwl']
            for mode in (modes if repeat % 2 else reversed(modes)):
                for kind in order:
                    print(f'Run {repeat}/{args.repeats}: {kind} {mode}, {args.seconds:g}s workload', flush=True)
                    directory, result = acquire(args, kind, mode, repeat, output, reference)
                    if reference is None:
                        reference = [dict(o) for o in result['outputs']]
                    for before, actual in zip(sorted(reference, key=output_key), sorted(result['outputs'], key=output_key)):
                        if not before.get('refresh_mhz'):
                            before['refresh_mhz'] = actual.get('refresh_mhz', 0)
                    runs.append((directory, result))
        # Export only after all acquisition ends: analysis cannot affect CPU results.
        if args.detailed:
            print('Exporting detailed captures...', flush=True)
            for directory, _ in runs:
                export_events(directory)
            print(f'Results: {output}', flush=True)
        else:
            if not args.release_only:
                print('Exporting coarse captures...', flush=True)
            summarize(runs, output)
    except BaseException as error:
        (output / 'FAILED.txt').write_text(str(error) + '\n')
        raise
    finally:
        cleanup([])


def interrupted(*_):
    raise KeyboardInterrupt()


if __name__ == '__main__':
    signal.signal(signal.SIGTERM, interrupted)
    try:
        main()
    except (RuntimeError, OSError, subprocess.SubprocessError) as error:
        print(f'profile-compare: {error}', file=sys.stderr)
        sys.exit(1)
    except KeyboardInterrupt:
        print('profile-compare: interrupted; child processes stopped', file=sys.stderr)
        sys.exit(130)
