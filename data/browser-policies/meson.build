# Chromium-based browsers delete saved passwords they cannot decrypt, for example after the keyring key they were
# saved with is missing or different (docs/KEYRING.md, "Data loss"). This machine policy keeps them. The browser
# shows "Managed by your organization" because of it.
policy_dirs = ['chromium/policies/managed', 'opt/chrome/policies/managed', 'brave/policies/managed',
               'opt/edge/policies/managed']
foreach dir : policy_dirs
  install_data('stillo-keep-passwords.json', install_dir: get_option('sysconfdir') / dir)
endforeach
