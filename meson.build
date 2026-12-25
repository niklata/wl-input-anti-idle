project('wl-input-anti-idle', 'c',
  default_options: ['c_std=c23', 'warning_level=3'],
  meson_version: '>=1.8.0',
  version: '1.0.0',
  license: 'GPLv3')

add_project_arguments('-D_XOPEN_SOURCE=700', '-D_GNU_SOURCE', '-DPROG_VERSION="@0@"'.format(meson.project_version()),
                      '-fno-exceptions', '-Wimplicit-fallthrough', '-Wformat=2', '-Wformat-nonliteral', '-Wformat-security',
                      '-Wshadow', '-Wpointer-arith', '-Wno-unused-parameter', '-Wsign-conversion', '-Wstrict-overflow',
                      '-Wundef', '-Wnull-dereference', '-Wwrite-strings', language : 'c')

scanner = find_program('wayland-scanner')
scanner_private_code = generator(scanner, output: '@BASENAME@-protocol.c', arguments: ['private-code', '@INPUT@', '@OUTPUT@'])
scanner_client_header = generator(scanner, output: '@BASENAME@-client-protocol.h', arguments: ['client-header', '@INPUT@', '@OUTPUT@'])

wl_protocols = dependency('wayland-protocols')
wl_protocol_dir = wl_protocols.get_variable('pkgdatadir')

protocols_src = [
  scanner_private_code.process(wl_protocol_dir / 'stable/xdg-shell/xdg-shell.xml'),
  scanner_private_code.process(wl_protocol_dir / 'unstable/idle-inhibit/idle-inhibit-unstable-v1.xml'),
  scanner_private_code.process('wlr-layer-shell-unstable-v1.xml'),
]
protocols_headers = [
  scanner_client_header.process(wl_protocol_dir / 'stable/xdg-shell/xdg-shell.xml'),
  scanner_client_header.process(wl_protocol_dir / 'unstable/idle-inhibit/idle-inhibit-unstable-v1.xml'),
  scanner_client_header.process('wlr-layer-shell-unstable-v1.xml'),
]

wl_client = dependency('wayland-client')
lib_protocols = static_library('protocols', protocols_src + protocols_headers, dependencies: wl_client)
protocols_dep = declare_dependency(link_with: lib_protocols, sources: protocols_headers)

udev = dependency('libudev')

executable('wl-input-anti-idle', ['nk/posix/safe_io.c', 'main.c'],
           dependencies: [wl_client, udev, protocols_dep],
           install: true)
