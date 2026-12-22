platform_dir = get_option('prefix') / get_option('libexecdir') / 'stillo'
system_backend = get_option('system_backend')
if system_backend == 'auto'
  if meson.is_cross_build()
    error('Select -Dsystem_backend for the target distribution')
  endif
  system_backend = run_command(find_program('stillo-platform'), 'packages', check: true).stdout().strip()
endif
message('System package integration: ' + system_backend)
install_data('stillo-platform', install_dir: platform_dir, install_mode: 'rwxr-xr-x')

# Use the same distribution detection as the package backend. Cross builds can set the target explicitly.
edition = get_option('ubuntu_theme')
ubuntu_theme = edition == 'enabled'
if edition == 'auto' and system_backend == 'apt' and not meson.is_cross_build()
  ubuntu_theme = run_command(find_program('stillo-platform'), 'base', check: true).stdout().strip() == 'ubuntu'
endif
if ubuntu_theme
  add_project_arguments('-DSTILLO_UBUNTU_THEME=1', language: 'c')
endif
message('Ubuntu appearance: ' + ubuntu_theme.to_string())
