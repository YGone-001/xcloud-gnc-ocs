libproto_sources = files('''
    ogs-proto.h

    types.h
    conv.h
    event.h
    timer.h

    types.c
    conv.c
    event.c
    timer.c
'''.split())

libproto_inc = include_directories('.')

libproto = library('ogsproto',
    sources : libproto_sources,
    version : libogslib_version,
    c_args : '-DOGS_PROTO_COMPILATION',
    include_directories : [libproto_inc, libinc],
    dependencies : libcore_dep,
    install : true)

libproto_dep = declare_dependency(
    link_with : libproto,
    include_directories : [libproto_inc, libinc],
    dependencies : libcore_dep)
