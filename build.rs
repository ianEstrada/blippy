//! Recursos del .exe: el ícono (varios tamaños), los datos de versión y el manifest.
//! Un exe que dice qué es (producto, versión, que no pide administrador) es lo que esperan Windows y los
//! antivirus; sin eso, el de Windows lo marcaba como troyano por cómo se veía.

#[path = "src/ui_kit/icon_draw.rs"]
mod icon_draw;

use std::io::Write;

fn png(size: u32) -> Vec<u8> {
    let mut out = Vec::new();
    {
        let mut enc = png::Encoder::new(&mut out, size, size);
        enc.set_color(png::ColorType::Rgba);
        enc.set_depth(png::BitDepth::Eight);
        let mut w = enc.write_header().unwrap();
        w.write_image_data(&icon_draw::app_rgba(size)).unwrap();
    }
    out
}

fn main() {
    println!("cargo:rerun-if-changed=src/ui_kit/icon_draw.rs");
    println!("cargo:rerun-if-changed=build.rs");
    let out = std::path::PathBuf::from(std::env::var("OUT_DIR").unwrap());
    // Usar el .ico del brand (Blippy) en vez de generarlo programáticamente.
    let manifest_dir = std::path::PathBuf::from(std::env::var("CARGO_MANIFEST_DIR").unwrap());
    let brand_ico = manifest_dir.join("assets").join("blippy.ico");
    let ico_path = out.join("blippy.ico");
    std::fs::copy(&brand_ico, &ico_path).unwrap();
    println!("cargo:rerun-if-changed=assets/blippy.ico");

    let manifest_path = out.join("clippy.manifest");
    std::fs::write(&manifest_path, MANIFEST).unwrap();

    let rc_path = out.join("clippy.rc");
    let mut rc = std::fs::File::create(&rc_path).unwrap();
    let rc_str = |p: &std::path::Path| p.display().to_string().replace('\\', "\\\\");
    writeln!(rc, "1 ICON \"{}\"", rc_str(&ico_path)).unwrap();
    // 24 = RT_MANIFEST; id 1 = el manifest del proceso.
    writeln!(rc, "1 24 \"{}\"", rc_str(&manifest_path)).unwrap();
    write!(rc, "{}", version_info()).unwrap();
    embed_resource::compile(&rc_path, embed_resource::NONE);
}

/// Lo que se ve en Propiedades → Detalles, el Administrador de tareas y el mezclador de volumen.
fn version_info() -> String {
    let num = |k: &str| std::env::var(k).unwrap().parse::<u16>().unwrap();
    let (major, minor, patch) = (num("CARGO_PKG_VERSION_MAJOR"), num("CARGO_PKG_VERSION_MINOR"), num("CARGO_PKG_VERSION_PATCH"));
    let version = std::env::var("CARGO_PKG_VERSION").unwrap();
    let license = std::env::var("CARGO_PKG_LICENSE").unwrap();
    format!(
        r#"
1 VERSIONINFO
FILEVERSION {major},{minor},{patch},0
PRODUCTVERSION {major},{minor},{patch},0
FILEOS 0x40004
FILETYPE 0x1
BEGIN
  BLOCK "StringFileInfo"
  BEGIN
    BLOCK "040904B0"
    BEGIN
      VALUE "ProductName", "Blippy"
      VALUE "FileDescription", "Blippy"
      VALUE "FileVersion", "{version}"
      VALUE "ProductVersion", "{version}"
      VALUE "InternalName", "blippy"
      VALUE "OriginalFilename", "Blippy.exe"
      VALUE "LegalCopyright", "Clippy contributors, {license}"
    END
  END
  BLOCK "VarFileInfo"
  BEGIN
    VALUE "Translation", 0x409, 1200
  END
END
"#
    )
}

/// Corre con los permisos de quien lo abre (nunca pide administrador), es para Windows 10 y 11, y usa
/// DPI por monitor desde que arranca, lo mismo que ya pedían la bandeja y las ventanas al iniciar.
const MANIFEST: &str = r#"<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <assemblyIdentity type="win32" name="Blippy" version="1.0.0.0" processorArchitecture="amd64"/>
  <trustInfo xmlns="urn:schemas-microsoft-com:asm.v3">
    <security>
      <requestedPrivileges>
        <requestedExecutionLevel level="asInvoker" uiAccess="false"/>
      </requestedPrivileges>
    </security>
  </trustInfo>
  <compatibility xmlns="urn:schemas-microsoft-com:compatibility.v1">
    <application>
      <supportedOS Id="{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}"/>
    </application>
  </compatibility>
  <application xmlns="urn:schemas-microsoft-com:asm.v3">
    <windowsSettings>
      <dpiAware xmlns="http://schemas.microsoft.com/SMI/2005/WindowsSettings">true/pm</dpiAware>
      <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2</dpiAwareness>
    </windowsSettings>
  </application>
</assembly>
"#;
