// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Signal Slot, Inc.
//! Compiles the rich UI (RICH_UI_SLINT_FILE, ui/cluster.slint, which imports
//! ui/medmon.slint) at build time; slint-build writes the generated Rust into
//! OUT_DIR, pulled in by `slint::include_modules!()` in src/lib.rs. The steps
//! are those of yakogl's examples/slint/rust/build.rs.
//!
//! `EmbedForSoftwareRenderer` pre-renders every font face and size the .slint
//! files use into bitmap glyphs and decodes the images into raw textures: the
//! no_std target has neither a font stack nor an image decoder.
//!
//! RICH_UI_INCLUDE_PATH: the directories on the Slint include path, separated
//! as in PATH (':'): the generated layout for the panel (ui/<panel>, the file
//! the safety layer is built from too) and the shared theme (platform/fw/ui).

fn main() {
    let ui = std::env::var("RICH_UI_SLINT_FILE").expect("RICH_UI_SLINT_FILE must name ui/cluster.slint (CMake passes it)");
    let include = std::env::var("RICH_UI_INCLUDE_PATH")
        .expect("RICH_UI_INCLUDE_PATH must name the panel's layout directory and platform/fw/ui (CMake passes it)");
    println!("cargo:rerun-if-env-changed=RICH_UI_SLINT_FILE");
    println!("cargo:rerun-if-env-changed=RICH_UI_INCLUDE_PATH");
    let paths: Vec<std::path::PathBuf> = std::env::split_paths(&include).collect();
    let config = slint_build::CompilerConfiguration::new()
        .with_include_paths(paths)
        .embed_resources(slint_build::EmbedResourcesKind::EmbedForSoftwareRenderer);
    slint_build::compile_with_config(&ui, config).expect("Slint compile failed");
}
