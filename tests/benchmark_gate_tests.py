#!/usr/bin/env python3
"""Check what the optional image-search comparison may and may not ignore."""
from copy import deepcopy
import json
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import benchmark_reader as bench


def sample():
    return dict(ok=True, error='none', message='', work_limit_reached=False,
                symbols=[dict(bytes_hex='00ff00', corrected_codewords=1, mask=0,
                              corners=[[1, 2], [8, 2], [8, 9], [1, 9]],
                              trace=[dict(stage='format', detail='BCH distance=0'),
                                     dict(stage='image.sample', detail='original')])],
                trace=[dict(stage='image.work', detail='grid attempts=2, sample probes=3')])


def compare(before, after, *, allow=True, grid=False, expected=('00ff00',), change_timed=False,
            error=None):
    # A real file provides the input digest. Only the two CLI responses are simulated.
    fixture = bench.GRIDS / 'segno-v01-H-m0.grid' if grid else Path(__file__)
    case = ('gate', fixture, expected, [], error or ('none' if expected else 'not_found'))

    def run(index, path, flags, repeat):
        result = deepcopy((before, after)[index])
        if '--trace' not in flags:
            result['trace'] = []
            for symbol in result['symbols']:
                symbol['trace'] = []
            if index and change_timed:
                result['work_limit_reached'] = not result['work_limit_reached']
        return result, 1.0

    with patch.object(bench, 'run', run):
        return bench.compare((0, 1), case, 2, allow_search_changes=allow)


class BenchmarkGate(unittest.TestCase):
    def test_cli_distinguishes_booleans_from_numbers(self):
        path = bench.GRIDS / 'segno-v01-H-m0.grid'
        valid = dict(sample(), repeat=1, runtime_ms=1.0, peak_rss_kib=None)
        for key, value in [('ok', 1), ('work_limit_reached', 0), ('runtime_ms', True),
                           ('repeat', True), ('runtime_ms', float('inf'))]:
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                reply = bench.subprocess.CompletedProcess([], 0, json.dumps({**valid, key: value}))
                with patch.object(bench.subprocess, 'run', return_value=reply):
                    bench.run('reader', path, (), 1)

    def test_allocation_probe_must_match_cli(self):
        path = bench.GRIDS / 'segno-v01-H-m0.grid'
        expected = sample()
        counts = dict(calls=5, requested_bytes=800, peak_live_bytes=540)
        valid = dict(**counts, symbols=['00ff00'], error='none', work_limit_reached=False)
        with patch.object(bench.subprocess, 'check_output', return_value=json.dumps(valid)):
            self.assertEqual(bench.allocation_sample('probe', path, (), expected), counts)
        for key, value in [('symbols', ['00ff']), ('error', 'resource_limit'),
                           ('work_limit_reached', True), ('work_limit_reached', 0),
                           ('calls', -1), ('calls', True), ('requested_bytes', 500),
                           ('requested_bytes', 0), ('peak_live_bytes', -1), ('peak_live_bytes', 0)]:
            invalid = dict(valid)
            invalid[key] = value
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                with patch.object(bench.subprocess, 'check_output', return_value=json.dumps(invalid)):
                    bench.allocation_sample('probe', path, (), expected)

    def test_wasm_requires_both_complete_cli_results_and_valid_timings(self):
        path = bench.GRIDS / 'segno-v01-H-m0.grid'
        expected = (sample(), sample())
        valid = dict(result=sample(), samples_ms=[0.5, 1.5], heap_bytes=33554432)

        def measure(observed):
            with patch.object(bench.subprocess, 'check_output', return_value=json.dumps(observed)):
                return bench.wasm_samples(('a', 'b'), path, (), expected, 2)

        self.assertEqual(measure([valid, valid])["candidate_wasm"]["median_ms"], 1)
        with self.assertRaises(RuntimeError):
            measure([valid])
        different = sample()
        different['symbols'][0]['corners'][0][0] = 2
        for field, value in [('result', different), ('result', dict(sample(), work_limit_reached=0)),
                             ('result', dict(sample(), ok=1)), ('samples_ms', [0.5]), ('samples_ms', [0, 1]),
                             ('samples_ms', [True, 1]), ('samples_ms', [1, float('nan')]),
                             ('heap_bytes', 0)]:
            broken = {**valid, field: value}
            for pair in ([broken, valid], [valid, broken]):
                with self.subTest(field=field), self.assertRaises(RuntimeError):
                    measure(pair)

    def test_record_image_search_changes_only_when_requested(self):
        a, b = sample(), sample()
        b['work_limit_reached'] = True
        b['message'] = 'symbol limit reached'
        b['trace'][0]['detail'] = 'grid attempts=1, sample probes=1'
        b['symbols'][0]['trace'][1]['detail'] = 'changed'
        result = compare(a, b)
        for name, record in [('baseline', a), ('candidate', b)]:
            self.assertEqual(result[name + '_limit'], record['work_limit_reached'])
            self.assertEqual(result[name + '_message'], record['message'])
            self.assertEqual(result[name + '_trace'], record['trace'])
            self.assertEqual(result[name + '_symbol_traces'], [record['symbols'][0]['trace']])
        with self.assertRaisesRegex(RuntimeError, 'differ'):
            compare(a, b, allow=False)
        with self.assertRaisesRegex(RuntimeError, 'differ'):
            compare(a, b, grid=True)

    def test_protect_decoded_fields(self):
        for key, replacement in [('bytes_hex', '00ff'), ('mask', 1), ('corrected_codewords', 0),
                                 ('mask', False), ('corrected_codewords', True),
                                 ('corners', [[0, 2], [8, 2], [8, 9], [1, 9]]),
                                 ('trace', [dict(stage='format', detail='BCH distance=1')])]:
            with self.subTest(key=key), self.assertRaisesRegex(RuntimeError, 'differ'):
                b = sample()
                b['symbols'][0][key] = replacement
                compare(sample(), b)

    def test_equivalent_json_numbers_in_coordinates(self):
        b = sample()
        b['symbols'][0]['corners'][0][0] = 1.0
        compare(sample(), b, allow=False)

    def test_successful_grid_has_no_image_search_limit(self):
        result = dict(sample(), work_limit_reached=True)
        with self.assertRaisesRegex(RuntimeError, 'unexpected result'):
            compare(result, result, grid=True)

    def test_failure_limit_even_when_both_sides_agree(self):
        for grid, error, limited in [(False, 'resource_limit', True), (False, 'not_found', False),
                                     (True, 'resource_limit', False)]:
            result = dict(sample(), ok=False, error=error, symbols=[], work_limit_reached=limited)
            compare(result, result, grid=grid, expected=(), error=error)
            result['work_limit_reached'] = not limited
            with self.subTest(error=error, grid=grid), self.assertRaisesRegex(RuntimeError, 'unexpected result'):
                compare(result, result, grid=grid, expected=(), error=error)

    def test_swapping_two_valid_codes_is_not_a_speedup(self):
        a = sample()
        a['symbols'].append(dict(a['symbols'][0], bytes_hex='0102'))
        b = dict(a, symbols=list(reversed(a['symbols'])))
        with self.assertRaisesRegex(RuntimeError, 'differ'):
            compare(a, b, expected=('00ff00', '0102'))

    def test_reject_matching_but_incorrect_results(self):
        for wrong in [('00ff',), ('00ff00', '00ff00')]:
            with self.subTest(wrong=wrong), self.assertRaisesRegex(RuntimeError, 'unexpected result'):
                compare(sample(), sample(), expected=wrong)

    def test_failure_diagnostics_stay_strict(self):
        a = dict(sample(), ok=False, symbols=[], error='not_found', message='not found')
        for key, value in [('error', 'resource_limit'), ('message', ''), ('work_limit_reached', True)]:
            with self.subTest(key=key), self.assertRaisesRegex(RuntimeError, 'differ'):
                compare(a, dict(a, **{key: value}), expected=())

    def test_require_image_work(self):
        with self.assertRaisesRegex(RuntimeError, 'missing image diagnostics'):
            compare(sample(), dict(sample(), trace=[]))

    def test_timed_run_must_match_its_own_reference(self):
        with self.assertRaisesRegex(RuntimeError, 'output changed during timed run'):
            compare(sample(), sample(), change_timed=True)


if __name__ == '__main__':
    unittest.main()
