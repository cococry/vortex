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

"""Measure compositor GPU engine time from Linux DRM client counters."""
from pathlib import Path


def snapshot(pid):
    clients = {}
    for entry in Path(f'/proc/{pid}/fdinfo').iterdir():
        try:
            lines = entry.read_bytes().splitlines()
        except FileNotFoundError:
            continue  # A descriptor closed while we were scanning.

        fields = {}
        for line in lines:
            if line.startswith(b'drm-'):
                key, _, value = line.decode(errors='replace').partition(':')
                fields[key] = value.strip()

        if 'drm-driver' not in fields:
            continue

        client = fields.get('drm-client-id', '')
        if not client.isdecimal():
            raise ValueError('missing DRM client ID')

        device = (fields['drm-driver'], fields.get('drm-pdev', ''), client)
        # dup() and shared descriptors expose the same counters.
        engines = clients.setdefault(device, {})
        for key, value in fields.items():
            if not key.startswith('drm-engine-') or key.startswith('drm-engine-capacity-'):
                continue

            parts = value.split()
            if len(parts) != 2 or parts[1] != 'ns' or not parts[0].isdecimal():
                raise ValueError(f'invalid {key} counter')

            name = key.removeprefix('drm-engine-')
            engines[name] = max(engines.get(name, 0), int(parts[0]))

    return clients


class ProcessGPU:
    def __init__(self, pid):
        self.pid = pid
        try:
            self.start = snapshot(pid)
        except (OSError, ValueError) as error:
            self.error = str(error)
            self.start = None

    def elapsed(self):
        def unavailable(reason):
            return dict(gpu_total_ns=None, gpu_error=reason)

        if self.start is None:
            return unavailable(self.error)

        try:
            end = snapshot(self.pid)
        except (OSError, ValueError) as error:
            return unavailable(str(error))

        if self.start.keys() != end.keys():
            return unavailable('DRM clients changed during workload')

        totals = {}
        for device, engines in end.items():
            before = self.start[device]
            if before.keys() - engines.keys():
                return unavailable('DRM engine counter disappeared')

            for name, value in engines.items():
                # amdgpu omits engines until their first use.
                delta = value - before.get(name, 0)
                if delta < 0:
                    return unavailable('DRM engine counter regressed')

                key = '/'.join((*device[:2], name))
                totals[key] = totals.get(key, 0) + delta

        if not totals:
            return unavailable('no DRM engine time counters')

        return dict(gpu_total_ns=sum(totals.values()), gpu_engines_ns=totals)
