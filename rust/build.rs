use std::{fs, path::Path};

fn main() {
    cxx_build::bridges(["src/metrics/bridge.rs", "src/dns.rs"])
        // Include C++/Rust bridge headers as `#include "cxx/foo.h".
        .include("./")
        // Include C++ Ouinet headers as `#include "bar.h".
        .include("../src")
        // Don't include asio *.ipp headers as we're using a separately built library
        .define("BOOST_ASIO_SEPARATE_COMPILATION", None)
        .file("cxx/metrics.cpp")
        .file("cxx/record_processor.cpp")
        .file("cxx/dns.cpp")
        .std("c++23")
        .compile("rust-bridge");

    // Use `export LIBRARY_PATH="./build"` to tell the linker where to find libboost_asio.so
    println!("cargo:rustc-link-lib=ouinet_asio");
    println!("cargo:rerun-if-changed=src");
    println!("cargo:rerun-if-changed=cxx");
    println!("cargo:rerun-if-env-changed=CXXFLAGS");

    // The C++ bridge code includes Ouinet headers (see `.include("../src")` above), so it must be
    // rebuilt when any of them changes, otherwise it may end up using stale definitions (e.g., of
    // class layouts). Watch only the headers (not the whole directory) to avoid rebuilding it on
    // every change to a Ouinet source file.
    rerun_if_headers_changed(Path::new("../src"));
}

fn rerun_if_headers_changed(dir: &Path) {
    let entries = fs::read_dir(dir)
        .unwrap_or_else(|error| panic!("failed to read {}: {error}", dir.display()));

    for entry in entries {
        let path = entry
            .unwrap_or_else(|error| panic!("failed to read {}: {error}", dir.display()))
            .path();

        if path.is_dir() {
            rerun_if_headers_changed(&path);
        } else if matches!(
            path.extension().and_then(|ext| ext.to_str()),
            Some("h" | "hpp" | "ipp")
        ) {
            println!("cargo:rerun-if-changed={}", path.display());
        }
    }
}
