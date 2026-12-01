# SPDX-License-Identifier: GPL-2.0-only
"""Validate KCONFIG_SEED handling in randconfig."""

import time


def test_valid(conf):
    groups = [
        ('0x0', ['0', '00', '0x0', '0X0']),
        ('0x2A', ['42', '052', '0x2a', '0X2A']),
        ('0x80000000', ['2147483648', '020000000000', '0x80000000']),
        ('0xFFFFFFFF',
         ['4294967295', '037777777777', '0xffffffff', '0XFFFFFFFF']),
    ]
    for expected_hex, representations in groups:
        expected_cfg = None
        for seed in representations:
            ctx = 'seed={!r}, expected={!r}'.format(seed, expected_hex)
            env = {'KCONFIG_SEED': seed}
            assert conf._run_conf('--randconfig', extra_env=env) == 0, ctx
            assert conf.stderr == '', ctx
            assert 'KCONFIG_SEED={}\n'.format(expected_hex) in conf.stdout, ctx
            assert conf.config is not None, ctx
            if expected_cfg is None:
                expected_cfg = conf.config
            else:
                assert conf.config == expected_cfg, ctx


def test_malformed_preserves_config(conf):
    pairs = [
        (' 42', '42'), ('42 ', '42'), (' \t0x2a ', '0x2a'),
        ('+0', '0'), ('+42', '42'), (' +42 ', '42'),
        ('4294967296', '0x0'), ('0x10000002a', '0x2a'),
        ('18446744073709551615', '0xffffffff'),
    ]
    for bad, good in pairs:
        ctx = 'bad={!r}, good={!r}'.format(bad, good)
        assert conf._run_conf('--randconfig',
                              extra_env={'KCONFIG_SEED': bad}) == 0, ctx
        assert 'warning: KCONFIG_SEED has malformed format' in conf.stderr, ctx
        assert conf.stderr.count('warning:') == 1, ctx
        bad_out, bad_cfg = conf.stdout, conf.config

        assert conf._run_conf('--randconfig',
                              extra_env={'KCONFIG_SEED': good}) == 0, ctx
        assert 'warning:' not in conf.stderr, ctx
        assert conf.stdout == bad_out, ctx
        assert conf.config == bad_cfg, ctx


def test_malformed_falls_back_to_clock(conf):
    targets = [
        ('-0', '0x0'), ('-1', '0xFFFFFFFF'), (' -1 ', '0xFFFFFFFF'),
        ('-42', '0xFFFFFFD6'), ('-0x1', '0xFFFFFFFF'),
        ('-4294967296', '0x0'), ('-18446744073709551615', '0x1'),
        ('invalid', '0x0'), (' ', '0x0'), ('+', '0x0'), ('-', '0x0'),
        ('0x', '0x0'), ('08', '0x0'), ('42foo', '0x2A'), ('10 20', '0xA'),
        ('18446744073709551616', '0xFFFFFFFF'),
        ('-18446744073709551616', '0xFFFFFFFF'),
    ]
    for seed, forbidden in targets:
        forbidden_line = 'KCONFIG_SEED={}\n'.format(forbidden)
        matched = True
        ctx = 'seed={!r}'.format(seed)
        for _ in range(3):
            env = {'KCONFIG_SEED': seed}
            assert conf._run_conf('--randconfig', extra_env=env) == 0, ctx
            assert ('warning: KCONFIG_SEED has malformed format' in
                    conf.stderr), ctx
            assert conf.stderr.count('warning:') == 1, ctx
            assert 'KCONFIG_SEED=0x' in conf.stdout, ctx
            assert conf.config is not None, ctx
            if forbidden_line not in conf.stdout:
                matched = False
                break
            time.sleep(0.002)
        assert not matched, 'seed={!r} stuck at {!r}'.format(seed, forbidden)


def test_werror(conf):
    seeds = [
        ('42', 0), ('0xffffffff', 0),
        ('invalid', 1), ('42 ', 1), ('+42', 1), ('-1', 1),
        ('4294967296', 1), ('18446744073709551616', 1),
    ]
    for seed, status in seeds:
        for werror in ['', '0', '1']:
            ctx = 'seed={!r}, werror={!r}'.format(seed, werror)
            env = {'KCONFIG_SEED': seed, 'KCONFIG_WERROR': werror}
            assert conf._run_conf('--randconfig', extra_env=env) == status, ctx
            if status:
                assert ('warning: KCONFIG_SEED has malformed format' in
                        conf.stderr), ctx
                assert conf.stderr.count('warning:') == 1, ctx
                assert conf.config is None, ctx
            else:
                assert 'warning:' not in conf.stderr, ctx
                assert conf.config is not None, ctx


def test_unset_and_empty(conf):
    for base in [{}, {'KCONFIG_SEED': ''}]:
        for werror in [None, '', '0', '1']:
            env = dict(base)
            if werror is not None:
                env['KCONFIG_WERROR'] = werror
            ctx = 'env={!r}'.format(env)
            assert conf._run_conf('--randconfig', extra_env=env) == 0, ctx
            assert 'warning:' not in conf.stderr, ctx
            assert 'KCONFIG_SEED=0x' in conf.stdout, ctx
            assert conf.config is not None, ctx
