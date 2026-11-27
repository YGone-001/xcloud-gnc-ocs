subdir('openapi')

libsbi_sources = files('''
    contrib/multipart_parser.c

    custom/links.c

    yuarel.c
    types.c
    conv.c
    timer.c
    message.c

    mhd-server.c
    nghttp2-server.c
    server.c

    client.c
    context.c

    nnrf-build.c
    nnrf-handler.c
    nnrf-path.c
    
    path.c
    nf-sm.c
'''.split())

libsbi_inc = include_directories('.')

sbi_cc_flags = ['-DOGS_SBI_COMPILATION']

libgnutls_dep = dependency('gnutls', required : true)
libssl_dep = dependency('libssl', required : true)
libcrypto_dep = dependency('libcrypto', required : true)
libnghttp2_dep = dependency('libnghttp2', version: '>=1.18.1')
libmicrohttpd_dep = dependency('libmicrohttpd', version: '>=0.9.40')
libcurl_dep = dependency('libcurl', version: '>=7.52.1')

libsbi = library('ogssbi',
    sources : libsbi_sources,
    version : libogslib_version,
    c_args : sbi_cc_flags,
    include_directories : [libsbi_inc, libinc],
    dependencies : [libcrypt_dep,
                    libapp_dep,
                    libsbi_openapi_dep,
                    libgnutls_dep,
                    libssl_dep,
                    libcrypto_dep,
                    libnghttp2_dep,
                    libmicrohttpd_dep,
                    libcurl_dep],
    install_rpath : libdir,
    install : true)

libsbi_dep = declare_dependency(
    link_with : libsbi,
    include_directories : [libsbi_inc, libinc],
    dependencies : [libcrypt_dep,
                    libapp_dep,
                    libsbi_openapi_dep,
                    libgnutls_dep,
                    libssl_dep,
                    libcrypto_dep,
                    libnghttp2_dep,
                    libmicrohttpd_dep,
                    libcurl_dep])
