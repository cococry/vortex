"""Run with python3 -m unittest discover -s profiling."""
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
from profile_compare import gpu_rate
from process_gpu import ProcessGPU


class GPUTimeTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        mock = patch('process_gpu.Path', return_value=self.root / 'fdinfo')
        mock.start()
        self.addCleanup(mock.stop)
        self.info = self.root / 'fdinfo'
        self.info.mkdir()
        self.header = 'drm-driver: amdgpu\ndrm-client-id: 12\ndrm-pdev: '

    def test_clients_and_engines(self):
        for fd, device in enumerate(['a', 'a', 'b']):
            (self.info / str(fd)).write_text(self.header + device + '\ndrm-engine-gfx: 40 ns\n')

        gpu = ProcessGPU(1)
        for fd, device in enumerate(['a', 'a', 'b']):
            (self.info / str(fd)).write_text(self.header + device + '\ndrm-engine-gfx: 50 ns\n'
                                             'drm-engine-capacity-gfx: 2\ndrm-engine-dma: 5 ns\n')

        result = gpu.elapsed()
        self.assertEqual(result['gpu_total_ns'], 30)
        self.assertEqual(result['gpu_engines_ns']['amdgpu/a/gfx'], 10)

    def test_missing_changed_or_regressing_counters(self):
        gpu = ProcessGPU(1)
        self.assertIsNone(gpu.elapsed()['gpu_total_ns'])
        fd = self.info / '1'
        fd.write_text(self.header + 'a\ndrm-engine-gfx: 20 ns\n')
        self.assertIsNone(gpu.elapsed()['gpu_total_ns'])
        gpu = ProcessGPU(1)
        self.assertEqual(gpu.elapsed()['gpu_total_ns'], 0)
        fd.write_text(self.header + 'a\ndrm-engine-gfx: 10 ns\n')
        self.assertIsNone(gpu.elapsed()['gpu_total_ns'])

    def test_pooled_rates(self):
        runs = [dict(gpu_total_ns=1000000, wall_seconds=1, frame_count=0),
                dict(gpu_total_ns=7000000, wall_seconds=3, frame_count=200)]
        self.assertEqual(gpu_rate(runs), 2)
        self.assertEqual(gpu_rate(runs, per_frame=True), 40)
        self.assertIsNone(gpu_rate(runs[:1], per_frame=True))
        runs[0]['gpu_total_ns'] = None
        self.assertIsNone(gpu_rate(runs))
