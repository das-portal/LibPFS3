project(
  'libpfs3-linux',
  'c',
  version: '0.15.0',
  default_options: [
    'c_std=c11',
    'warning_level=3',
    'werror=false',
  ],
)

add_project_arguments('-D_FILE_OFFSET_BITS=64', language: 'c')
inc = include_directories('src')
fuse3 = dependency('fuse3', version: '>=3.14')
threads = dependency('threads')

libpfs3 = library(
  'pfs3',
  files('src/pfs3.c', 'src/pfs3_write.c', 'src/pfs3_transaction.c'),
  include_directories: inc,
  version: '0.15.0',
  soversion: '1',
  install: true,
)

install_headers('src/pfs3.h', subdir: 'libpfs3')

executable(
  'fusepfs3',
  'src/fusepfs3.c',
  include_directories: inc,
  link_with: libpfs3,
  dependencies: [fuse3, threads],
  install: true,
)

executable(
  'pfs3tool',
  'src/main.c',
  include_directories: inc,
  link_with: libpfs3,
  install: true,
)

executable(
  'pfs3rw',
  'src/rwtool.c',
  include_directories: inc,
  link_with: libpfs3,
  install: true,
)

executable(
  'pfs3stress',
  'src/stress.c',
  include_directories: inc,
  link_with: libpfs3,
  install: true,
)

executable('pfs3probe', 'src/probe.c',
  include_directories: inc,
  link_with: libpfs3,
  install: true)

executable('pfs3compat', 'src/compat.c', include_directories: inc, link_with: libpfs3, install: true)

executable('pfs3fulltest', 'src/fulltest.c', include_directories: inc, link_with: libpfs3, install: true)

executable('pfs3nearfull', 'src/nearfull.c', include_directories: inc, link_with: libpfs3, install: true)

executable('pfs3beta', 'src/beta.c', include_directories: inc, link_with: libpfs3, install: true)

executable('pfs3featuretest', 'src/featuretest.c', include_directories: inc, link_with: libpfs3, install: true)

executable('pfs3realdirtest', 'src/realdirtest.c', include_directories: inc, link_with: libpfs3, install: true)

executable('pfs3compare', 'src/compare.c', include_directories: inc, link_with: libpfs3, install: true)

executable('pfs3qualcase', 'src/qualcase.c', include_directories: inc, link_with: libpfs3, install: true)
