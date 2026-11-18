# SPDX-License-Identifier: GPL-2.0-only
"""Validate KCONFIG_SEED handling in randconfig."""

import time


def test_malformed_warns(conf):
    seeds = [
        'invalid', ' ', '\t', '\n', '+', '-',
        '0x', '0X', '0xg', '0x-1', '0x+1', '0x1g', '0b', '0b1010', '0B1010',
        '+0b1010', ' 0b1010 ', '08',
        '123foo', '10 20', '-1_junk', '-1 junk', '-1xyz',
        '4294967296_junk', '4294967296 junk', '4294967296xyz',
        '0x100000000xyz', '-0x100000000xyz',
        '--0', '+-0', '-+0', '++0', '++42', '+ 42', '- 0', '- 42',
        '42 ', '0x2a ', ' 42 ', '0 ', ' 0', ' 0 ', '+0x0', ' 0x2a', ' 0x2a ',
        '-0', '-0x0', '+0', '+42', '+0x2a', ' 42', ' \t0x2a',
        '-1', '-42', '-0x1', ' -1', ' -42 ', '-42 ', '-0x80000000',
        '-2147483648', '-4294967295', '-4294967296', '-18446744073709551615',
        '4294967296', '+4294967296', '4294967296 ', ' 4294967296 ',
        '0x100000000', '040000000000', '1763362020123456789',
        '18446744073709551615', '18446744073709551616', '-18446744073709551616',
        '0x10000000000000000', '-0x10000000000000000',
        '999999999999999999999999', '-999999999999999999999999',
        '999999999999999999999999xyz', '-999999999999999999999999xyz',
    ]
    for seed in seeds:
        context = 'seed={!r}'.format(seed)
        assert conf._run_conf('--randconfig', extra_env={
            'KCONFIG_SEED': seed,
        }) == 0, context
        assert ('warning: KCONFIG_SEED has malformed format' in
                conf.stderr), context
        assert conf.stderr.count('warning:') == 1, context
        assert 'KCONFIG_SEED=0x' in conf.stdout, context
        assert conf.config is not None, context


def test_malformed_preserves_config(conf):
    pairs = [
        # In-range whitespace & signs
        (' 0', '0'),
        (' +0', '0'),
        (' -0', '0'),
        ('-0', '0'),
        ('-0x0', '0'),
        ('+0', '0'),
        ('+0x0', '0'),
        ('+42', '42'),
        ('+0x2a', '0x2a'),
        (' 42', '42'),
        ('42 ', '42'),
        (' 42 ', '42'),
        ('0 ', '0'),
        (' 0 ', '0'),
        (' 0x2a', '0x2a'),
        ('0x2a ', '0x2a'),
        (' 0x2a ', '0x2a'),
        (' \t0xdeadbeef', '0xdeadbeef'),
        ('0xdeadbeef ', '0xdeadbeef'),
        (' 0xdeadbeef ', '0xdeadbeef'),

        # Negative integers (modulo 2^32 backward compatibility)
        ('-1', '0xffffffff'),
        (' -1 ', '0xffffffff'),
        ('-0x1', '0xffffffff'),
        ('-42', '0xffffffd6'),
        (' -42 ', '0xffffffd6'),
        ('-42 ', '0xffffffd6'),
        ('-2147483648', '0x80000000'),
        ('-0x80000000', '0x80000000'),
        ('-4294967295', '0x1'),
        ('-4294967296', '0x0'),
        ('-0x100000000', '0x0'),
        ('-18446744073709551615', '0x1'),

        # 64-bit > UINT_MAX integers (modulo 2^32 backward compatibility)
        ('4294967296', '0x0'),
        ('+4294967296', '0x0'),
        ('4294967296 ', '0x0'),
        (' 4294967296 ', '0x0'),
        ('0x100000000', '0x0'),
        ('040000000000', '0x0'),
        ('4294967338', '0x2a'),
        ('0x10000002a', '0x2a'),
        ('1763362020123456789', '0x23dfb515'),
        ('18446744073709551615', '0xffffffff'),
    ]
    for malformed_seed, canonical_seed in pairs:
        context = 'malformed={!r}, canonical={!r}'.format(
            malformed_seed, canonical_seed)
        assert conf._run_conf('--randconfig', extra_env={
            'KCONFIG_SEED': malformed_seed,
        }) == 0, context
        assert ('warning: KCONFIG_SEED has malformed format' in
                conf.stderr), context
        assert conf.stderr.count('warning:') == 1, context
        malformed_stdout = conf.stdout
        malformed_config = conf.config

        assert conf._run_conf('--randconfig', extra_env={
            'KCONFIG_SEED': canonical_seed,
        }) == 0, context
        assert 'warning:' not in conf.stderr, context
        assert conf.stdout == malformed_stdout, context
        assert conf.config == malformed_config, context


def test_unparseable_falls_back_to_clock(conf):
    forbidden_targets = [
        ('999999999999999999999999', '0xFFFFFFFF'),
        ('-999999999999999999999999', '0xFFFFFFFF'),
        ('18446744073709551616', '0xFFFFFFFF'),
        ('0b1010', '0xA'),
        ('42foo', '0x2A'),
    ]
    for seed, forbidden_hex in forbidden_targets:
        target_forbidden = 'KCONFIG_SEED={}\n'.format(forbidden_hex)
        matched_forbidden = True
        for _ in range(3):
            assert conf._run_conf('--randconfig', extra_env={
                'KCONFIG_SEED': seed,
            }) == 0, 'seed={!r}'.format(seed)
            assert ('warning: KCONFIG_SEED has malformed format' in
                    conf.stderr), 'seed={!r}'.format(seed)
            if target_forbidden not in conf.stdout:
                matched_forbidden = False
                break
            time.sleep(0.002)
        assert not matched_forbidden, (
            'seed={!r} unexpectedly matched forbidden static seed {!r}'.format(
                seed, forbidden_hex))


def test_werror(conf):
    seeds = [
        ('', 0), ('0', 0), ('42', 0), ('052', 0), ('0x2a', 0),
        ('0x80000000', 0), ('0xffffffff', 0),
        ('invalid', 1), ('123foo', 1), ('0x', 1), ('0b1010', 1),
        ('42 ', 1), (' 42', 1), (' 42 ', 1), ('0 ', 1), (' 0', 1),
        ('-0', 1), ('+42', 1), ('+0x0', 1), (' 0x2a', 1),
        ('--0', 1), ('+-0', 1), ('++42', 1), ('+ 42', 1), ('- 0', 1),
        ('-1', 1), ('-42', 1), (' -42 ', 1),
        ('4294967296', 1), ('4294967296 ', 1), ('1763362020123456789', 1),
        ('18446744073709551616', 1), ('999999999999999999999999', 1),
        ('-999999999999999999999999', 1),
    ]
    for seed, status in seeds:
        # Test with KCONFIG_WERROR unset: all seeds succeed (malformed warn)
        context = 'seed={!r}, werror=unset'.format(seed)
        assert conf._run_conf('--randconfig', extra_env={
            'KCONFIG_SEED': seed,
        }) == 0, context
        if status:
            assert ('warning: KCONFIG_SEED has malformed format' in
                    conf.stderr), context
            assert conf.stderr.count('warning:') == 1, context
        else:
            assert 'warning:' not in conf.stderr, context
        assert conf.config is not None, context

        # Test with KCONFIG_WERROR set
        for werror in ['', '0', '1']:
            context = 'seed={!r}, werror={!r}'.format(seed, werror)
            assert conf._run_conf('--randconfig', extra_env={
                'KCONFIG_SEED': seed,
                'KCONFIG_WERROR': werror,
            }) == status, context
            if status:
                assert ('warning: KCONFIG_SEED has malformed format' in
                        conf.stderr), context
                assert conf.stderr.count('warning:') == 1, context
                assert conf.config is None, context
            else:
                assert 'warning:' not in conf.stderr, context
                assert conf.config is not None, context

    # Verify unset KCONFIG_SEED succeeds under KCONFIG_WERROR
    for werror in ['', '0', '1']:
        context = 'unset seed, werror={!r}'.format(werror)
        assert conf._run_conf('--randconfig', extra_env={
            'KCONFIG_WERROR': werror,
        }) == 0, context
        assert 'warning:' not in conf.stderr, context
        assert 'KCONFIG_SEED=0x' in conf.stdout, context
        assert conf.config is not None, context


def test_valid(conf):
    groups = [
        ('0x0', ['0', '00', '0x0', '0X0', '0x00000000']),
        ('0x2A', ['42', '052', '0x2a', '0X2A']),
        ('0x80000000', ['2147483648', '020000000000', '0x80000000', '0X80000000']),
        ('0xFFFFFFFF', ['4294967295', '037777777777', '0xffffffff', '0XFFFFFFFF']),
    ]
    for expected_hex, representations in groups:
        expected_config = None
        for seed in representations:
            context = 'seed={!r}, expected_hex={!r}'.format(seed, expected_hex)
            assert conf._run_conf('--randconfig', extra_env={
                'KCONFIG_SEED': seed,
            }) == 0, context
            assert conf.stderr == '', context
            assert 'KCONFIG_SEED={}\n'.format(expected_hex) in conf.stdout, context
            assert conf.config is not None, context
            if expected_config is None:
                expected_config = conf.config
            else:
                assert conf.config == expected_config, context


def test_unset_and_empty(conf):
    for base_env in [{}, {'KCONFIG_SEED': ''}]:
        for werror in [None, '', '0', '1']:
            extra_env = dict(base_env)
            if werror is not None:
                extra_env['KCONFIG_WERROR'] = werror
            context = 'extra_env={!r}'.format(extra_env)
            assert conf._run_conf('--randconfig', extra_env=extra_env) == 0, context
            assert 'warning:' not in conf.stderr, context
            assert 'KCONFIG_SEED=0x' in conf.stdout, context
            assert conf.config is not None, context
