"""Compile the firmware's pure motion code on the host and check its behaviour."""
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
MAIN = ROOT / 'projects/webrtc/main'
sys.path.insert(0, str(MAIN))
import generate_motion  # noqa: E402


@unittest.skipUnless(shutil.which('g++'), 'g++ is required')
class MotionNativeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        folder = Path(cls.temp.name)
        binary = folder / 'motion_test'
        generate_motion.write(ROOT, folder / 'motion_config.h')
        subprocess.run(['g++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror', f'-I{folder}', f'-I{MAIN}',
                        str(ROOT / 'tests/webrtc/native/motion_test.cpp'), str(MAIN / 'optical_flow.cpp'), str(MAIN / 'avi_writer.cpp'),
                        '-o', str(binary)], check=True)
        cls.avi = folder / 'clip.avi'
        output = subprocess.run([str(binary), str(cls.avi)], check=True, capture_output=True, text=True).stdout
        cls.checks = {item['check']: item for item in map(json.loads, output.splitlines())}

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def test_global_shifts_are_detected_with_their_magnitude(self):
        one, three = self.checks['shift_1px'], self.checks['shift_3px']
        self.assertTrue(one['motion'] and three['motion'])
        self.assertGreater(one['area'], 80)
        self.assertAlmostEqual(one['flow'], 1.0, delta=0.25)
        self.assertAlmostEqual(three['flow'], (3 ** 2 + 2 ** 2) ** 0.5, delta=0.8)

    def test_noise_brightness_and_flat_scenes_are_not_motion(self):
        for name in ('noise_only', 'brightness', 'flat'):
            with self.subTest(name=name):
                self.assertFalse(self.checks[name]['motion'])
                self.assertLess(self.checks[name]['area'], 1)

    def test_moving_area_threshold(self):
        small, strict = self.checks['object_small_area'], self.checks['object_strict_area']
        self.assertTrue(small['motion'])
        self.assertLess(small['area'], 20)
        self.assertFalse(strict['motion'])

    def test_columns_set_the_grid(self):
        self.assertEqual((self.checks['grid_16']['cols'], self.checks['grid_16']['rows']), (16, 12))
        self.assertEqual((self.checks['shift_1px']['cols'], self.checks['shift_1px']['rows']), (8, 6))
        self.assertTrue(self.checks['grid_16']['motion'])

    def test_grid_halves_columns_until_cells_have_five_pixels(self):
        grids = {(w, h, columns): (cols, rows, capped) for w, h, columns, cols, rows, capped in self.checks['grid_size']['grids']}
        # 4:3 pictures: each step up in columns needs twice the width.
        self.assertEqual(grids[(20, 15, 4)], (4, 3, False))     # 160x120 camera
        self.assertEqual(grids[(20, 15, 8)], (4, 3, True))
        self.assertEqual(grids[(40, 30, 8)], (8, 6, False))     # 320x240
        self.assertEqual(grids[(40, 30, 16)], (8, 6, True))
        self.assertEqual(grids[(80, 60, 16)], (16, 12, False))  # 640x480
        self.assertEqual(grids[(80, 60, 32)], (16, 12, True))
        self.assertEqual(grids[(100, 75, 16)], (16, 12, False))  # 800x600
        self.assertEqual(grids[(128, 96, 32)], (16, 12, True))   # 1024x768: 4 px cells would be too small
        self.assertEqual(grids[(160, 90, 32)], (32, 18, False))  # 1280x720: rows follow the shape
        self.assertEqual(grids[(160, 90, 16)], (16, 9, False))
        self.assertEqual(grids[(256, 192, 32)], (32, 24, False))  # 2048x1536
        self.assertEqual(grids[(108, 192, 32)], (16, 28, True))   # portrait
        for (w, h, _), (cols, rows, _) in grids.items():
            with self.subTest(size=(w, h)):
                self.assertGreaterEqual(w // cols, 5)
                self.assertGreaterEqual(h // rows, 5)

    def test_detection_means_the_same_at_every_resolution(self):
        sizes = ('40x30', '80x60', '160x120', '256x192')
        results = {size: self.checks[f'scaled_{size}'] for size in sizes}
        for size, result in results.items():
            with self.subTest(size=size):
                self.assertEqual((result['cols'], result['rows']), (8, 6))
                self.assertTrue(result['motion'])
                # The object moves 3% of the width per 0.2 s frame: 15 %/s.
                self.assertAlmostEqual(result['speed'], 15, delta=4)
                self.assertFalse(result['still_motion'])
                self.assertLess(result['still_area'], 1)
        areas = [result['area'] for result in results.values()]
        self.assertLessEqual(max(areas) - min(areas), 10, areas)
        # Smoothing grows with the cell size; the speed threshold with the width.
        self.assertEqual([results[size]['blur'] for size in sizes], [1, 1, 2, 3])
        self.assertLess(results['80x60']['min_flow'], results['256x192']['min_flow'])

    def test_gray_conversion(self):
        self.assertEqual(self.checks['gray']['value'], 200)
        self.assertEqual(self.checks['gray']['last'], 200)

    def test_block_scaler_matches_full_image_conversion(self):
        scaler = self.checks['scaler']
        self.assertEqual(scaler['compared'], 84)
        self.assertEqual(scaler['mismatched'], 0)
        self.assertFalse(scaler['oversized'])

    def test_analysis_size_is_one_eighth_of_each_dimension(self):
        sizes = {(w, h): (aw, ah) for w, h, aw, ah in self.checks['analysis_size']['sizes']}
        self.assertEqual(sizes[(160, 120)], (20, 15))
        self.assertEqual(sizes[(640, 480)], (80, 60))
        self.assertEqual(sizes[(1280, 720)], (160, 90))
        self.assertEqual(sizes[(2048, 1536)], (256, 192))
        for (w, h), (aw, ah) in sizes.items():
            with self.subTest(camera=(w, h)):
                self.assertEqual((aw, ah), (w // 8, h // 8))

    def test_small_frames_detect_motion_and_cells_tile_any_size(self):
        self.assertTrue(self.checks['small_shift_1px']['motion'])
        self.assertAlmostEqual(self.checks['small_shift_1px']['flow'], 1.0, delta=0.3)
        self.assertEqual((self.checks['small_shift_1px']['cols'], self.checks['small_shift_1px']['rows']), (8, 6))
        self.assertFalse(self.checks['small_still']['motion'])
        self.assertEqual((self.checks['uneven_cells']['cols'], self.checks['uneven_cells']['rows']), (8, 6))
        self.assertTrue(self.checks['uneven_cells']['motion'])

    def test_clip_index_matches_the_card_names(self):
        index = self.checks['clip_index']
        self.assertTrue(index['day_ok'])
        self.assertEqual(index['parsed'], 4)  # Malformed names and lowercase suffixes are not clips.
        self.assertEqual(index['names'], ['20261129/235959Z.AVI', '20261129/120000A.AVI', '20261129/120000.AVI',
                                          '20261129/090000.AVI', '20261128/235959.AVI'])
        self.assertTrue(index['found_after_add'])
        self.assertEqual(index['size_after_remove'], 5)
        self.assertTrue(index['viewer_name'])

    def test_avi_is_a_valid_indexed_mjpeg_file(self):
        info = self.checks['avi']
        self.assertTrue(info['ok'] and info['read'] and info['finalized'])
        self.assertEqual((info['frames'], info['micro'], info['width'], info['height']), (3, 100000, 320, 240))
        data = self.avi.read_bytes()
        self.assertEqual(data[:4], b'RIFF')
        self.assertEqual(struct.unpack_from('<I', data, 4)[0], len(data) - 8)
        movi = data.index(b'movi')
        self.assertEqual(struct.unpack_from('<I', data, movi - 4)[0], data.index(b'idx1') - movi)
        index = data.index(b'idx1')
        count = struct.unpack_from('<I', data, index + 4)[0] // 16
        sizes = []
        for i in range(count):
            fourcc, flags, offset, size = struct.unpack_from('<4sIII', data, index + 8 + 16 * i)
            self.assertEqual((fourcc, flags), (b'00dc', 0x10))
            self.assertEqual(data[movi + offset:movi + offset + 4], b'00dc')
            self.assertEqual(data[movi + offset + 8:movi + offset + 10], b'\xff\xd8')
            sizes.append(size)
        self.assertEqual(sizes, [7, 6, 3000])
        if shutil.which('ffprobe'):
            probe = subprocess.run(['ffprobe', '-v', 'error', '-count_frames', '-show_entries', 'stream=codec_name,nb_read_frames',
                                    '-of', 'json', str(self.avi)], capture_output=True, text=True)
            self.assertEqual(json.loads(probe.stdout)['streams'][0]['codec_name'], 'mjpeg')


if __name__ == '__main__':
    unittest.main()
