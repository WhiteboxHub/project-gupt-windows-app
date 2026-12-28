use std::env;
use std::path::PathBuf;
use std::process::Command;

fn main() {
    #[cfg(target_os = "macos")]
    compile_macos_recorder();
    tauri_build::build();
}

#[cfg(target_os = "macos")]
fn compile_macos_recorder() {
    println!("cargo:rerun-if-changed=native/macos_recorder.h");
    println!("cargo:rerun-if-changed=native/macos_recorder.m");

    let out_dir = PathBuf::from(env::var("OUT_DIR").expect("OUT_DIR not set"));
    let obj_path = out_dir.join("macos_recorder.o");
    let lib_path = out_dir.join("libgupt_macos_recorder.a");

    let mut clang = Command::new("/usr/bin/clang");
    clang.args([
        "-fobjc-arc",
        "-O2",
        "-mmacosx-version-min=12.0",
        "-Wall",
        "-Wno-deprecated-declarations",
        "-c",
        "native/macos_recorder.m",
        "-o",
    ]);
    clang.arg(&obj_path);

    if let Ok(sdk) = Command::new("/usr/bin/xcrun")
        .args(["--sdk", "macosx", "--show-sdk-path"])
        .output()
    {
        if sdk.status.success() {
            let sdk_path = String::from_utf8_lossy(&sdk.stdout).trim().to_string();
            if !sdk_path.is_empty() {
                clang.args(["-isysroot", &sdk_path]);
            }
        }
    }

    let status = clang
        .status()
        .expect("failed to invoke /usr/bin/clang for macos_recorder.m");
    assert!(status.success(), "clang failed to compile native/macos_recorder.m");

    let ar_status = Command::new("/usr/bin/ar")
        .arg("rcs")
        .arg(&lib_path)
        .arg(&obj_path)
        .status()
        .expect("failed to invoke /usr/bin/ar");
    assert!(ar_status.success(), "ar failed to archive libgupt_macos_recorder.a");

    println!("cargo:rustc-link-search=native={}", out_dir.display());
    println!("cargo:rustc-link-lib=static=gupt_macos_recorder");
    println!("cargo:rustc-link-lib=framework=AppKit");
    println!("cargo:rustc-link-lib=framework=AVFoundation");
    println!("cargo:rustc-link-lib=framework=CoreGraphics");
    println!("cargo:rustc-link-lib=framework=CoreMedia");
    println!("cargo:rustc-link-lib=framework=CoreVideo");
    println!("cargo:rustc-link-lib=framework=Foundation");
    println!("cargo:rustc-link-arg=-weak_framework");
    println!("cargo:rustc-link-arg=ScreenCaptureKit");
}
