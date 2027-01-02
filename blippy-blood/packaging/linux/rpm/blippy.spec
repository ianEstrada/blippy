Name:           blippy
Version:        %{?_version}%{!?_version:1.2.1}
Release:        1%{?dist}
Summary:        Ultra-lightweight instant replay and video editor

License:        GPL-3.0-or-later
URL:            https://github.com/ianEstrada/blippy
ExclusiveArch:  x86_64

# Runtime libraries are dlopen()'d at runtime for zero-overhead idle footprint.
Recommends:     pipewire-libs
Recommends:     libva
Recommends:     libwayland-client
Recommends:     libX11
Recommends:     ffmpeg-free

%description
Blippy is an ultra-lightweight instant replay recorder and video clip editor
built for low CPU, memory, and disk overhead.

%install
rm -rf %{buildroot}
install -Dm755 "%{_blippy_bin}" "%{buildroot}/usr/bin/blippy"
install -Dm644 "%{_linux_dir}/blippy.desktop" \
  "%{buildroot}/usr/share/applications/com.blippy.Blippy.desktop"
install -Dm644 "%{_linux_dir}/com.blippy.Blippy.metainfo.xml" \
  "%{buildroot}/usr/share/metainfo/com.blippy.Blippy.metainfo.xml"
install -Dm644 "%{_linux_dir}/icons/com.blippy.Blippy.svg" \
  "%{buildroot}/usr/share/icons/hicolor/scalable/apps/com.blippy.Blippy.svg"
install -Dm644 "%{_linux_dir}/icons/com.blippy.Blippy.png" \
  "%{buildroot}/usr/share/icons/hicolor/512x512/apps/com.blippy.Blippy.png"

%files
%attr(0755,root,root) /usr/bin/blippy
/usr/share/applications/com.blippy.Blippy.desktop
/usr/share/metainfo/com.blippy.Blippy.metainfo.xml
/usr/share/icons/hicolor/scalable/apps/com.blippy.Blippy.svg
/usr/share/icons/hicolor/512x512/apps/com.blippy.Blippy.png

%changelog
* Fri Jan 01 2027 Blippy Contributors <https://github.com/ianEstrada/blippy> - 1.2.1-1
- Initial Linux RPM packaging for Blippy
