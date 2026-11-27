libapp_sources = files('''
    ogs-app.h

    ogs-yaml.h
    ogs-context.h
    ogs-config.h
    ogs-init.h

    ogs-yaml.c
    ogs-context.c
    ogs-config.c
    ogs-init.c
'''.split())

yaml_dep = dependency('yaml-0.1')

libapp_inc = include_directories('.')

libapp = library('ogsapp',
    sources : libapp_sources,
    version : libogslib_version,
    c_args : '-DOGS_APP_COMPILATION',
    include_directories : [libapp_inc, libinc],
    dependencies : [libproto_dep, yaml_dep],
    install : true)

libapp_dep = declare_dependency(
    link_with : libapp,
    include_directories : [libapp_inc, libinc],
    dependencies : [libproto_dep, yaml_dep],
)
