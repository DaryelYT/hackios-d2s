# HackiOS D2S

Experimental XNU/iOS bring-up for the global Samsung Galaxy Note 10+ (`SM-N975F`, codename `d2s`, Exynos 9825). This is an independent, community project and is not affiliated with Samsung or Apple.

## Best-known boot image

The recommended test image is available in [GitHub Releases](https://github.com/serranobanial-cloud/hackios-d2s/releases/latest):

- `boot_d2s_xnu_clean_singlecore.img`
- Size: 17,168,404 bytes
- SHA-256: `251419273d1ffc7ad63560930007c6ca89b66af355ae26629b7454f4300a697b`

It uses the successful XNU CI build `44105943856` (commit `04701751`), D2S patches `0125`-`0130`, `cpus=1`, and `d2sfb_scale=1`. The shim omits the experimental Mali probe. The image was written to BOOT and verified by read-back hash; the most recent installation has not yet been rebooted, so its display scaling and touchscreen behavior still need on-device verification.

This is experimental software, not a daily-use operating system. Back up the device and understand the risks before attempting any device installation. The image does not include an iOS root filesystem or Apple IPSW.

## Source and build

See [D2S_GUIDE.md](D2S_GUIDE.md) for the architecture, prerequisites, build steps, source layout, and current device status. The repository includes the D2S shim sources, boot-image tooling, device-tree files, and D2S XNU patches. The XNU source tree and a suitable patched kernel build are separate prerequisites; the guide describes the required inputs.

The D2S rootfs staging scripts install a low-priority launchd job that removes only app and temporary caches when free space falls below 1 GiB. This is part of a newly staged root filesystem, not the existing boot-image release; the current device root has not been modified.

## Credits and licensing

This repository is a fork of [cappedcat1710/ios-d2s](https://github.com/cappedcat1710/ios-d2s). The original repository credits [@david-42069](https://github.com/david-42069) for the Galaxy Note 10+ (`d2s`) port. The fork relationship and upstream history are retained.

XNU-derived patches are subject to the Apple Public Source License (APSL) 2.0 and their applicable notices. Other components retain their respective upstream notices and licenses; this repository does not claim ownership of Apple's software.
