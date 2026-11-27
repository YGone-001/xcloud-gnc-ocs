xcloud_sysconfdir = join_paths(sysconfdir, 'xcloud')
meson.add_install_script(python3_exe, '-c',
        mkdir_p.format(xcloud_sysconfdir))

xcloud_conf = '''
    ocs.yaml
'''.split()

foreach file : xcloud_conf
    gen = configure_file(
            input : file + '.in',
            output : file,
            configuration : conf_data)
    meson.add_install_script(python3_exe, '-c',
            install_conf.format(gen, xcloud_sysconfdir))
endforeach
