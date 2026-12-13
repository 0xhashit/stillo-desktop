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
