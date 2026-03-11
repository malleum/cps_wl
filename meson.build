project('cps-overlay', 'c',
  version : '0.1.0',
  default_options : ['c_std=c11', 'warning_level=2'])

wayland_client = dependency('wayland-client')
cairo = dependency('cairo')

cc = meson.get_compiler('c')
math = cc.find_library('m', required : false)

wayland_scanner = find_program('wayland-scanner')

layer_shell_xml = files('protocol/wlr-layer-shell-unstable-v1.xml')

layer_shell_header = custom_target('layer-shell-client-header',
  input : layer_shell_xml,
  output : 'wlr-layer-shell-unstable-v1-client-protocol.h',
  command : [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])

layer_shell_code = custom_target('layer-shell-protocol-code',
  input : layer_shell_xml,
  output : 'wlr-layer-shell-unstable-v1-protocol.c',
  command : [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

executable('cps-overlay',
  'src/main.c',
  layer_shell_header,
  layer_shell_code,
  dependencies : [wayland_client, cairo, math],
  install : true)
