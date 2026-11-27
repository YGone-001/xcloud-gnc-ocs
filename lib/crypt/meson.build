libcrypt_sources = files('''
    ogs-crypt.h

    ogs-aes.h
    ogs-aes-cmac.h
    ogs-sha1.h
    ogs-sha1-hmac.h
    ogs-sha2.h
    ogs-sha2-hmac.h
    milenage.h
    snow-3g.h
    zuc.h
    kasumi.h
    ogs-kdf.h
    ecc.h

    ogs-aes.c
    ogs-aes-cmac.c
    ogs-sha1.c
    ogs-sha1-hmac.c
    ogs-sha2.c
    ogs-sha2-hmac.c
    milenage.c
    snow-3g.c
    zuc.c
    kasumi.c

    ogs-kdf.c
    ogs-base64.c

    curve25519-donna.c
    ecc.c

    openssl/snow3g.h
    openssl/snow_core.c
'''.split())

libcrypt_inc = include_directories('.')

libcrypt = library('ogscrypt',
    sources : libcrypt_sources,
    version : libogslib_version,
    c_args : '-DOGS_CRYPT_COMPILATION',
    include_directories : [libcrypt_inc, libinc],
    dependencies : libproto_dep,
    install : true)

libcrypt_dep = declare_dependency(
    link_with : libcrypt,
    include_directories : [libcrypt_inc, libinc],
    dependencies : libproto_dep)
