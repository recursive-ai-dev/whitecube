# Whitecube 0.19.1

Release date: 2026-12-31

## Summary

Whitecube 0.19.1 fixes Cube Editor on layered Ubuntu ISOs, where customizations could be missing from the live session and
never reached installed systems. It also contains everything in [0.19.0](RELEASE-0.19.0.md), which had no package of its own.

## Cube Editor 0.7.1

- **Edits missing from the live session**: on ISOs with alternative layers, such as Ubuntu Desktop 24.04 and 26.04, the
  editor selected the layer with the longest name, which the live session never starts from. It now reads the ISO's
  initramfs and selects the layer that is really booted.
- **Edits missing from installed systems**: Ubuntu's installer copies lower layers, which the editor left unchanged without
  saying so. The build now adds an installation image made of the original installable layers plus only the user's changes,
  and points every installer choice at it. The live session's own packages, accounts and settings stay out of it, unless
  the user's changes depend on them.
- **Unknown installers**: a build of a layered ISO now stops when its installer is not recognized, instead of finishing with
  an image that installs the original system. `cube-editor --cli run PROJECT build --live-only` builds such an image anyway.
- Projects that an earlier version extracted from the wrong layer stop with an explanation. Create a new project from the ISO.

## Known limits

- The minimal and full choices in Ubuntu's installer install the same customized system.
- Hardware-backed disk encryption is not offered, because it needs Ubuntu's original layers.
- On server ISOs with a second (HWE) kernel entry, that entry's live session is not customized. What it installs is.

## Packaging

- `zstd` is a new dependency of `whitecube-desktop` and `cube-editor`. It is needed to read Ubuntu's initramfs.

## Upgrading

Log out and back in to load the new compositor from 0.19.0. Cube Editor needs only to be reopened.

## Verification

- C, Python, Node, bus, portal and `wc-suite` test suites, with 17 new Cube Editor tests.
- A complete extract, customize and build of a small ISO with Ubuntu's layer names, run as root in a virtual machine with
  real OverlayFS and `dpkg`. The live session matched the edited system, the installed system differed from the original
  only by the edits, and `dpkg --audit` was clean.
- The separation step on the real layers of the Lubuntu 26.04.1 ISO: an unedited live system came back as the original
  install, with no differences in 11,019 paths, and one with an added package passed `dpkg --audit` and `apt-get check`.
- The installer files of the Ubuntu 24.04 and 26.04 desktop and server ISOs, rewritten by the editor and read back with
  Ubuntu's own installer code: every choice and language resolves to the customized image.
- Not yet tested: a full-size Ubuntu ISO, from build to installed system.
