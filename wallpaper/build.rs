//! Compiles the vendored C device layer (video, stills, HTTP) and links the
//! GStreamer libraries it needs.
//!
//! These three files are the platform devices from the Wallpaper prototype:
//! the compositor pipeline, the WIC still compositor and the WinHTTP
//! transfer. They contain no engine logic; states and scenarios live in
//! wallpaper-core.

use std::process::Command;

fn pkg_config(package: &str, flag: &str) -> String {
    let output = Command::new("pkg-config")
        .arg(flag)
        .arg(package)
        .output()
        .unwrap_or_else(|error| panic!("pkg-config {flag} {package}: {error}"));
    if !output.status.success() {
        panic!(
            "pkg-config {flag} {package} failed: {}",
            String::from_utf8_lossy(&output.stderr)
        );
    }
    String::from_utf8_lossy(&output.stdout).trim().to_string()
}

fn main() {
    println!("cargo:rerun-if-changed=native/video.c");
    println!("cargo:rerun-if-changed=native/still.c");
    println!("cargo:rerun-if-changed=native/http.c");
    println!("cargo:rerun-if-changed=native/overlay.c");
    println!("cargo:rerun-if-changed=native/clock_rust.c");
    println!("cargo:rerun-if-changed=native/clock_engine.c");
    println!("cargo:rerun-if-changed=native/clock_engine.h");
    println!("cargo:rerun-if-changed=../glass/include/glass.h");
    println!("cargo:rerun-if-changed=../glass/src/glass.c");
    println!("cargo:rerun-if-changed=../glass/src/glass_ios_metrics.c");
    println!("cargo:rerun-if-changed=../glass/include/glass_ios_metrics.h");
    println!("cargo:rerun-if-changed=../glass/src/glass_cpu.c");
    println!("cargo:rerun-if-changed=../glass/src/glass_win32.c");
    println!("cargo:rerun-if-changed=native/clock-outline.h");
    println!("cargo:rerun-if-changed=native/clock-union.h");
    println!("cargo:rerun-if-changed=native/overlay.h");
    println!("cargo:rerun-if-changed=native/rust-glass-layer.h");
    println!("cargo:rerun-if-env-changed=PKG_CONFIG_PATH");

    let packages = [
        "gstreamer-1.0",
        "gstreamer-app-1.0",
        "gstreamer-video-1.0",
        "gstreamer-d3d11-1.0",
        "glib-2.0",
    ];
    let mut defines: Vec<String> = Vec::new();
    let mut includes: Vec<String> = Vec::new();
    let mut lib_dirs: Vec<String> = Vec::new();
    let mut libs: Vec<String> = Vec::new();

    for package in packages {
        for flag in pkg_config(package, "--cflags").split_whitespace() {
            if let Some(value) = flag.strip_prefix("-I") {
                includes.push(value.to_string());
            } else if let Some(value) = flag.strip_prefix("-D") {
                defines.push(value.to_string());
            }
        }
        for flag in pkg_config(package, "--libs").split_whitespace() {
            if let Some(value) = flag.strip_prefix("-L") {
                lib_dirs.push(value.to_string());
            } else if let Some(value) = flag.strip_prefix("-l") {
                libs.push(value.to_string());
            }
        }
    }

    let mut build = cc::Build::new();
    build
        .files(["native/video.c", "native/still.c", "native/http.c", "native/overlay.c",
                "native/clock_rust.c", "native/clock_engine.c", "../glass/src/glass.c",
                "../glass/src/glass_ios_metrics.c", "../glass/src/glass_cpu.c", "../glass/src/glass_win32.c"])
        .include("native")
        .include("../glass/include")
        .warnings(false)
        // The D3D11 helpers are marked unstable in the GStreamer headers; the
        // device and memory pools this file uses have been stable in practice
        // since 1.22. The define only silences the header's notice.
        .define("GST_USE_UNSTABLE_API", None)
        .flag_if_supported("-std=gnu11");
    for include in &includes {
        build.include(include);
    }
    for define in &defines {
        let mut parts = define.splitn(2, '=');
        build.define(parts.next().unwrap_or(define), parts.next());
    }
    build.compile("wallpaper_native");

    for dir in lib_dirs {
        println!("cargo:rustc-link-search=native={dir}");
    }
    for lib in libs {
        println!("cargo:rustc-link-lib=dylib={lib}");
    }
    for lib in [
        "d3d11",
        "dxgi",
        "dcomp",
        "winhttp",
        "crypt32",
        "ole32",
        "oleaut32",
        "windowscodecs",
        "gdi32",
        "msimg32",
        "gdiplus",
        "user32",
        "dwmapi",
        "wtsapi32",
        "comctl32",
    ] {
        println!("cargo:rustc-link-lib=dylib={lib}");
    }
}
