# GitHub Accounts: a Python plugin, installed like any packaged plugin.
plugin_dir = get_option('datadir') / 'stillo/plugins'
install_data('org.stillo.GitHubAccounts.plugin', install_dir: plugin_dir)
install_data('github-accounts.py', install_dir: plugin_dir, install_mode: 'rwxr-xr-x')
test('github accounts', find_program('python3'), args: [files('check.py'), files('github-accounts.py')], timeout: 60)
test('github accounts events', find_program('python3'), args: [files('check-events.py'), files('github-accounts.py')])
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
                   'browser/icon-48.png', 'browser/icon-128.png', 'browser/README.md', 'browser/github-accounts.crx'),
             install_dir: get_option('datadir') / 'stillo' / 'browser' / 'github-accounts')
host_conf = configuration_data({'HOST': get_option('prefix') / get_option('libexecdir') / 'stillo' / 'stillo-github-browser-host'})
chromium_host = configure_file(input: 'browser/org.stillo.github_accounts.chromium.json.in',
                               output: 'org.stillo.github_accounts.json', configuration: host_conf)
firefox_host = configure_file(input: 'browser/org.stillo.github_accounts.firefox.json.in',
                              output: 'org.stillo.github_accounts.firefox.json', configuration: host_conf)
install_data(chromium_host, install_dir: '/etc/chromium/native-messaging-hosts')
install_data(chromium_host, install_dir: '/etc/opt/chrome/native-messaging-hosts')
install_data(firefox_host, rename: 'org.stillo.github_accounts.json', install_dir: '/usr/lib/mozilla/native-messaging-hosts')
# Turning on "Switch github.com too" in Settings installs the packed extension in Chromium, Chrome, Brave and
# Edge through machine policy (a pkexec helper writes one policy file per browser); turning it off removes it.
browser_dir = get_option('prefix') / get_option('datadir') / 'stillo' / 'browser' / 'github-accounts'
libexec_dir = get_option('prefix') / get_option('libexecdir') / 'stillo'
extension = import('fs').read('browser/manifest.json').split('"version": "')[1].split('"')[0]
extension_conf = configuration_data({'ID': 'lpbnpdipfdakcnogafbalgjhklhkdgpf', 'DATADIR': browser_dir,
                                     'VERSION': extension, 'LIBEXEC': libexec_dir})
install_data(configure_file(input: 'browser/github-accounts-updates.xml.in', output: 'github-accounts-updates.xml',
                            configuration: extension_conf), install_dir: get_option('datadir') / 'stillo' / 'browser' / 'github-accounts')
install_data(configure_file(input: 'stillo-github-browser-extension.in', output: 'stillo-github-browser-extension',
                            configuration: extension_conf), install_dir: get_option('libexecdir') / 'stillo',
             install_mode: 'rwxr-xr-x')
install_data(configure_file(input: 'org.stillo.github-accounts.policy.in', output: 'org.stillo.github-accounts.policy',
                            configuration: extension_conf), install_dir: get_option('datadir') / 'polkit-1' / 'actions')
