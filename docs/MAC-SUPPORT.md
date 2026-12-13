# Stillo Linux on Intel Macs (2012–2017)

What the Stillo image does for older Intel MacBook Pro, MacBook Air and iMac models, what was tested, and what only a
real Mac can confirm. Apple silicon Macs (2020 and later) are not supported.

## Starting the image

Write the ISO to a USB stick, plug it in, and hold **Option (Alt)** while the Mac starts. Choose **EFI Boot** in
Apple's boot picker. These Macs have 64-bit EFI, which the image supports. If the screen stays black, try another
USB port.

## What the image handles

| Part | Macs | What Stillo does |
|---|---|---|
| Wi-Fi, BCM4360 (14e4:43a0) | MacBook Pro 13" 2013–2015, MacBook Air 2013–2017, 15" 2013–2014 | Broadcom's `wl` driver is on the image, built for its kernel. On a Mac that uses it, the installer has Drivers install `broadcom-wl-dkms` (needs internet, which `wl` itself provides), so it is rebuilt for every kernel. Other computers drop it. |
| Wi-Fi, BCM43602 (14e4:43ba) | MacBook Pro 15" 2015, 2016–2017 | Open `brcmfmac` driver, started with `feature_disable=0x82000`, but only when this card is present (`/etc/modprobe.d/stillo-mac.conf`). |
| AMD Radeon R9 M370X and other GCN 1.0 chips | MacBook Pro 15" 2015 (11,5), iMacs 2014–2015 | On Apple hardware only, `radeon` drives these chips instead of `amdgpu`. Since Linux 6.19 `amdgpu` is the default, and on these Macs the screen goes black or the Mac switches off. |
| Retina display | All Retina models | The desktop and the login screen start at 150% on a panel at least 1200 pixels tall with at least 192 pixels per inch (200% only from 260). Apps that support fractional scaling (GTK 4, Firefox, Chromium) draw sharply at 150%. You can change it in Settings > Displays. |
| Fans | All | `mbpfan` runs where Apple's SMC is present and is skipped everywhere else. |
| Keyboard and trackpad, 2015 and earlier | USB `bcm5974` | Works in the kernel with no setup. |
| Keyboard and trackpad, 2016–2017 | SPI `applespi` | The kernel driver loads by itself. The installer adds its modules to the initramfs so you can type the disk passphrase. |
| FaceTime HD camera (14e4:1570) | 2013–2015 | Settings > Drivers offers `facetimehd` from the AUR. It is not installed automatically, because it is an out-of-tree driver that sometimes breaks on new kernels. |
| Processor microcode, Bluetooth | All | Drivers adds them during the install. |

## Tested

All tests ran in a private, memory-capped QEMU virtual machine reporting itself as "Apple Inc. MacBookPro11,5":

- The live image boots, and the Apple rules apply: `radeon si_support=1` and `amdgpu si_support=0`.
- `mbpfan` stays off, as it should, because a virtual machine has no Apple SMC.
- The BCM43602 rule picks the right option against a fake PCI tree.
- Drivers chooses `wl` and the camera correctly against fake 13" and 15" mid-2015 hardware.
- A full install (Btrfs, LTS kernel) completes with no warnings. Without `wl` in use, it drops `wl` and the kernel headers, and the installed system keeps the Mac rules.

## Needs a real Mac

- Apple's boot picker with the USB stick.
- Wi-Fi on either card. This includes the install path that keeps `wl`, and BCM4331 on 2012 models, where the open
  `b43` driver needs firmware that is not shipped.
- Fan speeds under load.
- Graphics switching (`apple_gmux`) on 15" models with two GPUs.
- The 150% default on a real Retina panel.
- The keyboard at the disk passphrase prompt on 2016–2017 models.
- The camera driver.

## Known gaps

- **2016–2017 internal speakers and microphone:** the Cirrus CS8409 codec in these Macs needs an out-of-tree driver
  (`snd_hda_macbookpro`), so they stay silent. HDMI and USB audio work.
- **Touch Bar:** not supported, so its function keys are missing.
- **NVIDIA GT 750M (MacBook Pro 15" 2014):** NVIDIA's current drivers no longer support it. It runs on the open
  `nouveau` driver.
