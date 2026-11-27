libdbi_sources = files('''
    ogs-dbi.h

    ogs-mongoc.h

    ogs-mongoc.c
    subscription.c
    session.c
    ims.c
'''.split())

libmongoc_dep = dependency('libmongoc-1.0', required : false)
if not libmongoc_dep.found()
    libmongoc_dep = dependency('mongoc2')
endif

libdbi_public_c_args = []

if cc.has_header('mongoc/mongoc.h', dependencies : libmongoc_dep)
    libdbi_public_c_args += '-DOGS_HAVE_MONGOC_MONGOC_H'
elif cc.has_header('mongoc.h', dependencies : libmongoc_dep)
    libdbi_public_c_args  += '-DOGS_HAVE_MONGOC_H'
else
    error('mongoc header not found')
endif

libdbi_c_args = [
    '-DOGS_DBI_COMPILATION',
] + libdbi_public_c_args

libdbi_inc = include_directories('.')

libdbi = library('ogsdbi',
    sources : libdbi_sources,
    version : libogslib_version,
    c_args : libdbi_c_args,
    include_directories : [libdbi_inc, libinc],
    dependencies : [libproto_dep, libmongoc_dep],
    install : true)

libdbi_dep = declare_dependency(
    link_with : libdbi,
    include_directories : [libdbi_inc, libinc],
    compile_args : libdbi_public_c_args,
    dependencies : [libproto_dep, libmongoc_dep])
