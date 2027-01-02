# Blippy Linux Packaging

Reproducible Linux desktop integration and packaging manifests for Blippy `1.2.1` (`com.blippy.Blippy`).

> **Status:** This tree contains packaging manifests, metadata, icons, and builder scripts only.
> Native Linux backend sources (`engine/native/linux_*.c`) and `blood_ui_upload_external_pixels` are
> pending next steps that require a Linux, WSL2, or CI build host to compile and test.

## Contents

- `blippy.desktop` — Freedesktop desktop entry (installed as `com.blippy.Blippy.desktop` to match AppStream `<launchable>`).
- `com.blippy.Blippy.metainfo.xml` — AppStream 1.0 metadata (`MIT`, version `1.2.1`).
- `icons/com.blippy.Blippy.{svg,png}` — App icons copied from `blippy-brand/{svg,png}/blippy-app-icon-dark.{svg,png}` (`512x512` PNG + scalable SVG).
- `flatpak/com.blippy.Blippy.yml` & `flatpak/build-flatpak.sh` — Freedesktop `24.08` Flatpak manifest and bundle builder.
- `arch/PKGBUILD` — Arch Linux / AUR package recipe.
- `deb/build-deb.sh` — Ubuntu / Linux Mint `.deb` builder using `dpkg-deb`.

## Quick Install (1-command)

### Flatpak

```bash
flatpak install --user ./com.blippy.Blippy.flatpak
```

### Arch Linux

```bash
cd packaging/linux/arch && makepkg -si
```

### Ubuntu / Linux Mint

```bash
sudo apt install ./blippy_1.2.1_amd64.deb
```

## Building Packages

Each builder expects a compiled Linux `x86_64` `blippy` binary (pass its path as `$1` or via `BLIPPY_BIN=/path/to/blippy`):

- **Flatpak:** `chmod +x flatpak/build-flatpak.sh && ./flatpak/build-flatpak.sh /path/to/blippy`
- **Arch:** `cd arch && BLIPPY_BIN=/path/to/blippy makepkg -si`
- **Debian/Ubuntu/Mint:** `chmod +x deb/build-deb.sh && ./deb/build-deb.sh /path/to/blippy`

## Build & Runtime Dependencies

### Flatpak (Freedesktop SDK 24.08)

```bash
flatpak remote-add --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo
flatpak install flathub org.freedesktop.Platform//24.08 org.freedesktop.Sdk//24.08
```

Note on permissions: `--share=network` in `flatpak/com.blippy.Blippy.yml` is only needed if the in-app update check remains enabled; remove it when shipping offline/distribution-managed builds.

### Arch Linux

```bash
sudo pacman -S --needed base-devel wayland libxkbcommon libxcb freetype2 harfbuzz fontconfig dbus vulkan-icd-loader pipewire libpulse ffmpeg libva curl
```

Optional: `nvidia-utils` for NVENC/NVDEC hardware acceleration and NVIDIA Vulkan support. (`curl` provides `libcurl.so`.)

### Ubuntu / Linux Mint

Build & packaging tools plus runtime libraries:

```bash
sudo apt update && sudo apt install -y \
  dpkg-dev pkg-config clang \
  libwayland-dev libxkbcommon-dev libxcb1-dev libxcb-randr0-dev \
  libfreetype-dev libharfbuzz-dev libfontconfig-dev libdbus-1-dev \
  libvulkan-dev libpipewire-0.3-dev libpulse-dev \
  libavcodec-dev libavformat-dev libva-dev libcurl4-openssl-dev
```

## Validation on Linux / CI

```bash
desktop-file-validate packaging/linux/blippy.desktop
appstreamcli validate --no-net packaging/linux/com.blippy.Blippy.metainfo.xml
shellcheck packaging/linux/flatpak/build-flatpak.sh packaging/linux/deb/build-deb.sh
```

## Login Autostart

The main desktop entry does not force autostart. To launch Blippy on login:

```bash
mkdir -p ~/.config/autostart
cp /usr/share/applications/com.blippy.Blippy.desktop ~/.config/autostart/
sed -i 's/^# X-GNOME-Autostart-enabled=true$/X-GNOME-Autostart-enabled=true/' ~/.config/autostart/com.blippy.Blippy.desktop
```
