# SPDX-License-Identifier: GPL-2.0
"""Check requests against the resolved configuration, independent of the seed."""


def apply(conf, tmp_path, contents, **kwargs):
    fragment = tmp_path / 'fragment'
    fragment.write_text(contents)
    env = {
        'KCONFIG_FRAGMENT': str(fragment),
        'KCONFIG_WERROR': '1',
    }
    env.update(kwargs)
    return conf.olddefconfig('config', extra_env=env)


def test_dependent_default(conf, tmp_path):
    fragment = tmp_path / 'fragment'
    fragment.write_text('CONFIG_ENABLE=y\n')
    env = {'KCONFIG_FRAGMENT': str(fragment)}

    assert conf.defconfig('config', extra_env=env) == 0
    assert 'CONFIG_ENABLE=y\n' in conf.config
    assert 'CONFIG_FOLLOW=y\n' in conf.config

    # An explicit value in the seed takes precedence over the default.
    seed = tmp_path / 'seed'
    seed.write_text('CONFIG_FOLLOW=n\n')
    assert conf.defconfig(str(seed), extra_env=env) == 0
    assert 'CONFIG_ENABLE=y\n' in conf.config
    assert '# CONFIG_FOLLOW is not set\n' in conf.config


def test_output_path(conf, tmp_path):
    fragment = tmp_path / 'fragment'
    for path in ('./.config', str(tmp_path / 'custom.config')):
        env = {'KCONFIG_CONFIG': path, 'KCONFIG_FRAGMENT': str(fragment)}
        fragment.write_text('CONFIG_ENABLE=y\n')
        assert conf.defconfig('config', out_file=path, extra_env=env) == 0
        assert 'CONFIG_FOLLOW=y\n' in conf.config

        fragment.write_text('CONFIG_TEXT=custom\n')
        assert conf.olddefconfig('config', out_file=path, extra_env=env) == 0
        assert 'CONFIG_TEXT="custom"\n' in conf.config


def test_values(conf, tmp_path):
    assert apply(conf, tmp_path, 'CONFIG_TEXT=0\nCONFIG_ADDR=ff\n') == 0
    assert 'CONFIG_TEXT="0"\n' in conf.config
    assert 'CONFIG_ADDR=0xff\n' in conf.config
    assert apply(conf, tmp_path, 'CONFIG_TEXT="a # \\"b\\""\n') == 0
    assert 'CONFIG_TEXT="a # \\"b\\""\n' in conf.config


def test_optional(conf, tmp_path):
    assert apply(conf, tmp_path, '?CONFIG_MISSING=y\n?CONFIG_HIDDEN=y\n') == 0
    assert 'warning: unused option: MISSING' in conf.stderr
    assert 'warning: unused option: HIDDEN' in conf.stderr


def test_strict(conf, tmp_path):
    assert apply(conf, tmp_path, 'CONFIG_MISSING=y\nCONFIG_HIDDEN=y\n') != 0
    assert 'error: unused option: MISSING' in conf.stderr
    assert 'error: unused option: HIDDEN' in conf.stderr
    assert apply(conf, tmp_path, 'CONFIG_ENABLE=yes\n') != 0


def test_choice(conf, tmp_path):
    assert apply(conf, tmp_path, 'CONFIG_SECOND=y\n') == 0
    assert 'CONFIG_SECOND=y\n' in conf.config
    assert not conf.stderr
    assert apply(conf, tmp_path, 'CONFIG_FIRST=y\nCONFIG_SECOND=y\n') != 0
    assert 'conflicting choice' in conf.stderr


def test_choice_fallback(conf, tmp_path):
    assert apply(conf, tmp_path, '?CONFIG_FIRST=n\n?CONFIG_SECOND=n\n') == 0
    assert 'CONFIG_SECOND=y\n' in conf.config


def test_assignment_syntax(conf, tmp_path):
    assert apply(conf, tmp_path, '# comment\r\n# CONFIG_MODULES is not set\r\n'
                 '?CONFIG_MISSING=n\r\nCONFIG_TEXT=a=b') == 0
    assert '# CONFIG_MODULES is not set\n' in conf.config
    assert 'CONFIG_TEXT="a=b"\n' in conf.config
    assert 'warning: unused option: MISSING' in conf.stderr
    for line in ('?', 'CONFIG_TEXT', 'CONFIG_=y', 'CONFIG_BAD-NAME=y',
                 'CONFIG_TEXT="truncated\\', 'CONFIG_TEXT="value"junk'):
        assert apply(conf, tmp_path, line) != 0


def test_seed_syntax(conf, tmp_path):
    # Ordinary .config input allows a trailing suffix and ignores unquoted strings.
    seed = tmp_path / 'seed'
    seed.write_text('CONFIG_ENABLE=yes\nCONFIG_TEXT=0\nCONFIG_ADDR=ff\n')
    assert conf.olddefconfig(str(seed)) == 0
    assert 'CONFIG_ENABLE=y\n' in conf.config
    assert 'CONFIG_TEXT=""\n' in conf.config
    assert 'CONFIG_ADDR=ff\n' in conf.config


def test_fragment_errors(conf, tmp_path):
    assert apply(conf, tmp_path, 'CONFIG_FIRST=y\nCONFIG_FIRST=n\n') != 0
    assert 'duplicate setting' in conf.stderr
    assert apply(conf, tmp_path, 'CONFIG_ENABLE=y\nCONFIG_HIDDEN=y\n') == 0
    assert 'CONFIG_HIDDEN=y\n' in conf.config
    assert apply(conf, tmp_path, 'CONFIG_HIDDEN=y\nCONFIG_ENABLE=y\n') == 0
    assert 'CONFIG_HIDDEN=y\n' in conf.config


def test_modules(conf, tmp_path):
    assert apply(conf, tmp_path, '', KCONFIG_DEFAULT_MODULES='1') == 0
    assert 'CONFIG_DRIVER=m\n' in conf.config
    assert 'CONFIG_BUILTIN=m\n' in conf.config
    assert apply(conf, tmp_path, '', KCONFIG_DEFAULT_MODULES='keep-builtin') == 0
    assert 'CONFIG_DRIVER=m\n' in conf.config
    assert 'CONFIG_BUILTIN=y\n' in conf.config
    assert apply(conf, tmp_path, 'CONFIG_MODULES=n\n',
                 KCONFIG_DEFAULT_MODULES='1') == 0
    assert '# CONFIG_DRIVER is not set\n' in conf.config
    assert apply(conf, tmp_path, 'CONFIG_DRIVER=n\n',
                 KCONFIG_DEFAULT_MODULES='1') == 0
    assert '# CONFIG_DRIVER is not set\n' in conf.config
    assert apply(conf, tmp_path, '', KCONFIG_DEFAULT_MODULES='invalid') != 0
