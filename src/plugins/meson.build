# The graphics card is read through the NVIDIA driver's own library when there is one, opened with dlopen().
executable('stillo-resource-monitor', 'monitor.c', 'monitor-gpu.c',
           dependencies: [dependency('gtk+-3.0'), dependency('ayatana-appindicator3-0.1'), dependency('dl', required: false)],
           install: true)
install_data('stillo-gpu-symbolic.svg', install_dir: get_option('datadir') / 'icons/hicolor/symbolic/devices')
# Its settings form, read by the plugin host and by the monitor (STILLO_PLUGIN_MANIFEST).
install_data('org.stillo.ResourceMonitor.plugin', install_dir: get_option('datadir') / 'stillo/resource-monitor')
subdir('github-accounts')
# Helper libraries for plugins written in Python, JavaScript and C (stillo-plugin.h, header only). The supervisor puts this directory on
# each plugin's PYTHONPATH and GJS_PATH (STILLO_PLUGIN_SDK overrides it).
install_data('sdk/stillo.py', 'sdk/stillo.js', 'sdk/stillo-plugin.h', install_dir: get_option('datadir') / 'stillo/plugin-sdk')
