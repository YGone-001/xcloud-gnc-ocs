libdiameter_common_sources = files('''
    ogs-diameter-common.h

    message.h
    logger.h
    stats.h
    base.h

    libapp_sip.c
    dict.c
    message.c
    logger.c
    stats.c
    config.c
    util.c
    init.c
'''.split())

libdiameter_common_inc = include_directories('.')

# At this point, xCloud always use the subproject of freeDiameter
freeDiameter_proj = subproject('freeDiameter')
libfdcore_dep = freeDiameter_proj.get_variable('libfdcore_dep')

libdiameter_common_cc_flags = ['-DOGS_DIAM_COMPILATION']
libdiameter_common_cc_flags += cc.get_supported_arguments([
    '-Wno-missing-prototypes',
    '-Wno-missing-declarations',
    '-Wno-discarded-qualifiers',
    '-Wno-incompatible-pointer-types',
    '-Wno-strict-prototypes',
])

libdiameter_common = library('ogsdiameter-common',
    sources : libdiameter_common_sources,
    version : libogslib_version,
    c_args : libdiameter_common_cc_flags,
    include_directories : [libdiameter_common_inc, libinc],
    dependencies : [libcore_dep, libfdcore_dep, libapp_dep],
    install : true)

libdiameter_common_dep = declare_dependency(
    link_with : libdiameter_common,
    include_directories : [libdiameter_common_inc, libinc],
    dependencies : [libcore_dep, libfdcore_dep, libapp_dep])
