project('aacpd', 'c',
  version : '0.1.0',
  license : 'GPL-3.0-or-later',
  license_files : 'LICENSE',
  meson_version : '>= 1.1.0',
  default_options : [
    'c_std=gnu11',
    'warning_level=2',
    'buildtype=debugoptimized',
  ],
)

# sd_event_add_time_relative() and sd_event_source_disable_unref() need systemd >= 247
libsystemd = dependency('libsystemd', version : '>= 247')

cc = meson.get_compiler('c')
add_project_arguments(cc.get_supported_arguments('-Wno-unused-parameter'), language : 'c')

executable('aacpd', 'src/aacpd.c',
  dependencies : libsystemd,
  install : true,
)

# --- systemd user service ---
mac = get_option('airpods_mac')
if mac == ''
  error('Set the MAC address of your AirPods: meson setup build -Dairpods_mac=XX:XX:XX:XX:XX:XX (find it with: bluetoothctl devices)')
endif

unitdir = get_option('systemd_user_unit_dir')
if unitdir == ''
  # With --prefix=$HOME/.local this is ~/.local/share/systemd/user, which systemd --user searches
  unitdir = get_option('prefix') / get_option('datadir') / 'systemd' / 'user'
endif

conf = configuration_data()
conf.set('BINDIR', get_option('prefix') / get_option('bindir'))
conf.set('AIRPODS_MAC', mac)

configure_file(
  input : 'data/aacpd.service.in',
  output : 'aacpd.service',
  configuration : conf,
  install : true,
  install_dir : unitdir,
)
