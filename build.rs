//! Recursos del .exe: el ícono (varios tamaños), los datos de versión y el manifest.
//! Un exe que dice qué es (producto, versión, que no pide administrador) es lo que esperan Windows y los
//! antivirus; sin eso, el de Windows lo marcaba como troyano por cómo se veía.


use std::io::Write;

fn main() {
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

    build_blood_mp4_mux(&manifest_dir, &out);
    build_nvenc_host(&manifest_dir, &out);
}

fn find_llvm_tool(name: &str) -> Option<std::path::PathBuf> {
    if let Some(paths) = std::env::var_os("PATH") {
        for dir in std::env::split_paths(&paths) {
            let candidate = dir.join(name);
            if candidate.is_file() {
                return Some(candidate);
            }
        }
    }
    let llvm_candidate = std::path::PathBuf::from(r"C:\Program Files\LLVM\bin").join(name);
    if llvm_candidate.is_file() {
        return Some(llvm_candidate);
    }
    None
}

fn build_nvenc_host(manifest_dir: &std::path::Path, out: &std::path::Path) {
    let c_src = manifest_dir.join("native").join("nvenc_host.c");
    let c_hdr = manifest_dir.join("native").join("nvenc_host.h");
    println!("cargo:rerun-if-changed=native/nvenc_host.c");
    println!("cargo:rerun-if-changed=native/nvenc_host.h");

    let clang = find_llvm_tool("clang.exe")
        .expect("clang.exe not found in PATH or C:\\Program Files\\LLVM\\bin (required for nvenc_host.c)");
    let obj = out.join("nvenc_host.obj");
    let lib = out.join("nvenc_host.lib");

    let cc_status = std::process::Command::new(&clang)
        .args(["-c", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "--target=x86_64-pc-windows-msvc", "-o"])
        .arg(&obj)
        .arg(&c_src)
        .status()
        .unwrap_or_else(|e| panic!("failed to spawn {}: {e}", clang.display()));
    assert!(cc_status.success(), "compiling {} failed ({cc_status})", c_hdr.with_file_name("nvenc_host.c").display());

    let archiver_status = if let Some(llvm_lib) = find_llvm_tool("llvm-lib.exe") {
        let out_arg = format!("/out:{}", lib.display());
        std::process::Command::new(&llvm_lib)
            .arg(out_arg)
            .arg(&obj)
            .status()
            .unwrap_or_else(|e| panic!("failed to spawn {}: {e}", llvm_lib.display()))
    } else if let Some(lib_exe) = find_llvm_tool("lib.exe") {
        let out_arg = format!("/out:{}", lib.display());
        std::process::Command::new(&lib_exe)
            .arg(out_arg)
            .arg(&obj)
            .status()
            .unwrap_or_else(|e| panic!("failed to spawn {}: {e}", lib_exe.display()))
    } else if let Some(llvm_ar) = find_llvm_tool("llvm-ar.exe") {
        std::process::Command::new(&llvm_ar)
            .arg("rcs")
            .arg(&lib)
            .arg(&obj)
            .status()
            .unwrap_or_else(|e| panic!("failed to spawn {}: {e}", llvm_ar.display()))
    } else {
        panic!("no static archiver found (llvm-lib.exe, lib.exe, or llvm-ar.exe)");
    };
    assert!(archiver_status.success(), "archiving {} failed ({archiver_status})", lib.display());

    println!("cargo:rustc-link-search=native={}", out.display());
    println!("cargo:rustc-link-lib=static=nvenc_host");
}

fn find_blood_exe() -> Option<std::path::PathBuf> {
    if let Some(paths) = std::env::var_os("PATH") {
        for dir in std::env::split_paths(&paths) {
            let candidate = dir.join("blood.exe");
            if candidate.is_file() {
                return Some(candidate);
            }
        }
    }
    if let Some(local_app_data) = std::env::var_os("LOCALAPPDATA") {
        let candidate = std::path::PathBuf::from(local_app_data)
            .join("Programs")
            .join("Blood")
            .join("bin")
            .join("blood.exe");
        if candidate.is_file() {
            return Some(candidate);
        }
    }
    None
}

fn target_profile_dir(out: &std::path::Path) -> Option<&std::path::Path> {
    out.ancestors().find_map(|p| {
        (p.file_name() == Some(std::ffi::OsStr::new("build")))
            .then(|| p.parent())
            .flatten()
    })
}

fn build_blood_mp4_mux(manifest_dir: &std::path::Path, out: &std::path::Path) {
    println!("cargo:rustc-check-cfg=cfg(has_embedded_blood_mux)");
    println!("cargo:rerun-if-changed=blood/mp4_mux/mp4_mux.blood");
    println!("cargo:rerun-if-changed=blood/mp4_mux/package.blood");

    let Some(blood_exe) = find_blood_exe() else {
        println!("cargo:warning=blood.exe not found; skipping blippy_mp4_mux.dll build (will fall back to IMFSinkWriter)");
        return;
    };

    let dll_out = out.join("blippy_mp4_mux.dll");
    let pkg_dir = manifest_dir.join("blood").join("mp4_mux");

    let mut path_entries = Vec::new();
    if let Some(blood_dir) = blood_exe.parent() {
        path_entries.push(blood_dir.to_path_buf());
    }
    let llvm_bin = std::path::PathBuf::from(r"C:\Program Files\LLVM\bin");
    if llvm_bin.is_dir() {
        path_entries.push(llvm_bin);
    }
    if let Some(existing) = std::env::var_os("PATH") {
        path_entries.extend(std::env::split_paths(&existing));
    }
    let new_path = std::env::join_paths(path_entries).unwrap_or_default();

    let status = std::process::Command::new(&blood_exe)
        .current_dir(&pkg_dir)
        .env("PATH", new_path)
        .args(["build", "blippy_mp4_mux", "--emit", "cdylib", "-o"])
        .arg(&dll_out)
        .status();

    match status {
        Ok(s) if s.success() && dll_out.is_file() => {
            println!("cargo:rustc-cfg=has_embedded_blood_mux");
            println!("cargo:rustc-env=BLIPPY_MP4_MUX_DLL={}", dll_out.display());
            if let Some(profile_dir) = target_profile_dir(out) {
                let dst = profile_dir.join("blippy_mp4_mux.dll");
                if let Err(e) = std::fs::copy(&dll_out, &dst) {
                    println!("cargo:warning=failed to copy blippy_mp4_mux.dll to {}: {e}", dst.display());
                }
            }
        }
        Ok(s) => {
            println!("cargo:warning=blood build blippy_mp4_mux failed ({s}); will fall back to IMFSinkWriter");
        }
        Err(e) => {
            println!("cargo:warning=failed to spawn blood.exe: {e}; will fall back to IMFSinkWriter");
        }
    }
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
