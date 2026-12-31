#!/usr/bin/env python3
"""Exercise the CM4 record and driver clock on a host, optionally planting faults."""

import argparse
from pathlib import Path
import subprocess
import tempfile


LIB = Path(__file__).resolve().parents[1] / 'usr/lib'

# Each fault must compile, then fail its particular test. A compiler error,
# an absent test, an unrelated failure or a timeout is never a detection.
CLOCK = [
    ('fixed-start', 'if now > first {', 'if true {',
     'require_a_tick_before_the_first_grant_is_used'),
    ('repeat-forever', 'self.repeats == MAX_REPEATS', 'false',
     'a_tick_renews_a_finite_spin_budget'),
    ('same-after-wait', 'if waited ||', 'if false ||',
     'only_a_timeout_requires_immediate_progress'),
    ('ignore-zero', 'now == 0 ||', 'false ||', 'unavailable_at_start_or_lost_in_service'),
    ('allow-saturation', 'now > LIMIT ||', 'false ||', 'unavailable_at_start_or_lost_in_service'),
    ('rollback', 'now < self.last', 'false', 'rollback_even_after_a_wait'),
    ('no-renew', 'self.repeats = 0;', '', 'a_tick_renews_a_finite_spin_budget'),
    ('strict-tick', 'if waited ||', 'if true ||', 'only_a_timeout_requires_immediate_progress'),
]
EMC1 = [
    ('pool-no-commitment', 'held != Some(POOL_CLOCK)', 'held.is_none()',
     'pool_checks_the_fifth_answer_and_the_original_four'),
    ('pool-missing-commitment', 'held != Some(POOL_CLOCK)', 'held.is_some_and(|p| p != POOL_CLOCK)',
     'pool_checks_the_fifth_answer_and_the_original_four'),
    ('pool-wrong-id', 'MAX_HZ, 8, R8, EMMC2, maximum', 'MAX_HZ, 8, R8, _, maximum',
     'pool_checks_the_fifth_answer_and_the_original_four'),
    ('pool-over-ceiling', 'sample.measured_hz()..=TRANSFER', 'sample.measured_hz()..=u32::MAX',
     'pool_checks_the_fifth_answer_and_the_original_four'),
    ('pool-under-sample', 'sample.measured_hz()..=TRANSFER', '1..=TRANSFER',
     'pool_checks_the_fifth_answer_and_the_original_four'),
    ('pool-stale', 'self.bytes != pool_bytes(maximum)', 'false',
     'pool_eof_binds_the_version_controller_and_ceiling'),
    ('pool-wrong-controller', 'u64::from(CONTROLLER) != expected_pa', 'false',
     'pool_eof_binds_the_version_controller_and_ceiling'),
    ('pool-unchecked-maximum', '!(PROFILE.min_hz..=TRANSFER).contains(&maximum)', 'false',
     'pool_eof_binds_the_version_controller_and_ceiling'),
    ('config-refusal', 'GPIO_CONFIG, 20, R20, 0,', 'GPIO_CONFIG, 20, R20, _,',
     'strict_reply_shape_and_selector'),
    ('level-refusal', 'GPIO_STATE, 8, R8, 0,', 'GPIO_STATE, 8, R8, _,',
     'strict_reply_shape_and_selector'),
    ('clock-off', 'CLOCK_STATE, 8, R8, EMMC2, 1,', 'CLOCK_STATE, 8, R8, EMMC2, _,',
     'strict_reply_shape_and_selector'),
    ('wrong-measurement', 'MEASURED_HZ, 8, R8, EMMC2,', 'MEASURED_HZ, 8, R8, _,',
     'strict_reply_shape_and_selector'),
    ('unknown-reset', 'state != SlotState::ResetAndSettled3v3', 'false',
     'operator_reply_and_low_selector_control'),
    ('wrong-voltage', 'self.io_mv != MV', 'false', 'operator_reply_and_low_selector_control'),
    ('unheld-clock', 'held != Some(PROFILE)', 'false', 'operator_reply_and_low_selector_control'),
    ('out-of-range', '!PROFILE.admits(self.measured_hz)', 'false',
     'refuse_bad_bounds_and_measurements'),
    ('wrong-source', 'controller_pa != u64::from(CONTROLLER)', 'false',
     'controller_identity_is_checked_without_narrowing'),
    ('wrong-destination', 'expected_pa != u64::from(CONTROLLER)', 'false',
     'controller_identity_is_checked_without_narrowing'),
    ('stale-record', 'self.bytes != record_bytes()', 'false',
     'reject_partial_extra_stale_shape_or_wrong_voltage'),
]


def run(work, path, faults, mutants):
    print(path, flush=True)
    source = (LIB / path).read_text()
    binary = work / 'check'

    def build(code):
        file = work / 'guard.rs'
        file.write_text(code)
        subprocess.run(['rustc', '--edition=2021', '--test', file, '-o', binary],
                       check=True, timeout=60)

    build(source)
    subprocess.run([binary], check=True, timeout=30)
    if not mutants:
        return
    for name, old, new, case in faults:
        if source.count(old) != 1:
            raise RuntimeError(f'{name}: expected exactly one injection point')
        build(source.replace(old, new))
        test = 'tests::' + case
        result = subprocess.run([binary, '--exact', test], capture_output=True,
                                text=True, timeout=30)
        if result.returncode != 101 or f'test {test} ... FAILED' not in result.stdout:
            raise RuntimeError(f'{name}: expected {test} to fail\n{result.stdout}{result.stderr}')
        print(f'caught {name} in {test}', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutants', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='board-guards-') as tmp:
        run(Path(tmp), 'libdriver/src/clock.rs', CLOCK, args.mutants)
        run(Path(tmp), 'emc1/src/lib.rs', EMC1, args.mutants)
