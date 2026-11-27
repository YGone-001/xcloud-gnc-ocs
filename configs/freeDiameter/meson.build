freediameter_sysconfdir = join_paths(sysconfdir, 'freeDiameter')
meson.add_install_script(python3_exe, '-c',
        mkdir_p.format(freediameter_sysconfdir))

freediameter_conf = '''
    ocs.conf
'''.split()

foreach file : freediameter_conf
    gen = configure_file(
            input : file + '.in',
            output : file,
            configuration : conf_data)
    meson.add_install_script(python3_exe, '-c',
            install_conf.format(gen, freediameter_sysconfdir))
endforeach
