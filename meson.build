project('fastdlp', 'c', version: '0.1.0',
  default_options: ['c_std=gnu17', 'warning_level=2', 'strip=true'])

gtk4 = dependency('gtk4', version: '>=4.12')
gio_unix = dependency('gio-unix-2.0')
libm = meson.get_compiler('c').find_library('m', required: false)

gnome = import('gnome')
app_resources = gnome.compile_resources('fastdlp-resources',
  'data/fastdlp.gresource.xml',
  source_dir: 'assets',
  c_name: 'fastdlp')
ytdlp_dir = meson.current_source_dir() / 'vendor' / 'yt-dlp'

executable('fastdlp', ['src/main.c', app_resources],
  dependencies: [gtk4, gio_unix, libm],
  c_args: [
    '-DFASTDLP_YTDLP_DIR="' + ytdlp_dir + '"',
    '-DFASTDLP_VERSION="' + meson.project_version() + '"',
  ],
  install: true)

install_subdir('vendor/yt-dlp',
  install_dir: get_option('datadir') / 'fastdlp',
  exclude_files: ['.git'],
  exclude_directories: ['.git', '__pycache__'])

engine_regression = executable('engine-regression', ['tests/regression.c', app_resources],
  dependencies: [gtk4, gio_unix, libm], install: false)
test('engine-regression', engine_regression, timeout: 30)
xvfb_run = find_program('xvfb-run', required: false)
if xvfb_run.found()
  test('gui-regression', xvfb_run,
    args: ['-a', engine_regression],
    env: ['FASTDLP_TEST_GUI=1', 'GTK_A11Y=none', 'GSK_RENDERER=cairo'], timeout: 30)
endif

install_data('data/io.github.fastdlp.desktop',
  install_dir: get_option('datadir') / 'applications')
install_data('assets/app-icon.svg',
  install_dir: get_option('datadir') / 'icons/hicolor/scalable/apps',
  rename: 'io.github.fastdlp.svg')
install_data('assets/app-icon.png',
  install_dir: get_option('datadir') / 'icons/hicolor/256x256/apps',
  rename: 'io.github.fastdlp.png')
gnome.post_install(gtk_update_icon_cache: true, update_desktop_database: true)
