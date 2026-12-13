# GitHub Accounts: a Python plugin, installed like any packaged plugin.
plugin_dir = get_option('datadir') / 'stillo/plugins'
install_data('org.stillo.GitHubAccounts.plugin', install_dir: plugin_dir)
install_data('github-accounts.py', install_dir: plugin_dir, install_mode: 'rwxr-xr-x')
test('github accounts', find_program('python3'), args: [files('check.py'), files('github-accounts.py')], timeout: 60)
# The GitHub mark and the overview widget's symbols, tinted by the desktop like any symbolic icon.
install_data(files('icons/stillo-github-symbolic.svg', 'icons/stillo-github-pull-request-symbolic.svg',
                   'icons/stillo-github-review-symbolic.svg', 'icons/stillo-github-issue-symbolic.svg',
                   'icons/stillo-github-bell-symbolic.svg', 'icons/stillo-github-check-symbolic.svg',
                   'icons/stillo-github-failed-symbolic.svg', 'icons/stillo-github-running-symbolic.svg'),
             install_dir: get_option('datadir') / 'icons' / 'hicolor' / 'scalable' / 'status')
# The browser extension (load it once in Chromium, Chrome or Firefox) and its native messaging host, which
# tells it the active account so github.com switches with the desktop. See browser/README.md.
install_data('stillo-github-browser-host', install_dir: get_option('libexecdir') / 'stillo', install_mode: 'rwxr-xr-x')
install_data(files('browser/manifest.json', 'browser/background.js', 'browser/content.js', 'browser/page.js',
                   'browser/icon-48.png', 'browser/icon-128.png', 'browser/README.md'),
             install_dir: get_option('datadir') / 'stillo' / 'browser' / 'github-accounts')
host_conf = configuration_data({'HOST': get_option('prefix') / get_option('libexecdir') / 'stillo' / 'stillo-github-browser-host'})
chromium_host = configure_file(input: 'browser/org.stillo.github_accounts.chromium.json.in',
                               output: 'org.stillo.github_accounts.json', configuration: host_conf)
firefox_host = configure_file(input: 'browser/org.stillo.github_accounts.firefox.json.in',
                              output: 'org.stillo.github_accounts.firefox.json', configuration: host_conf)
install_data(chromium_host, install_dir: '/etc/chromium/native-messaging-hosts')
install_data(chromium_host, install_dir: '/etc/opt/chrome/native-messaging-hosts')
install_data(firefox_host, rename: 'org.stillo.github_accounts.json', install_dir: '/usr/lib/mozilla/native-messaging-hosts')
