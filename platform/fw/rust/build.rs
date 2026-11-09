// SPDX-License-Identifier: Apache-2.0
//! Compiles the safety-layer UI (ui/safety.slint) at build time; the generated
//! Rust is pulled in by `slint::include_modules!()` in src/lib.rs.
//! `EmbedForSoftwareRenderer` pre-renders every font face and size the .slint
//! files use into bitmap glyphs: the safe core has no font stack.
//!
//! MCUI_LAYOUT_DIR is the panel's generated layout (ui/<panel>/ in this
//! repository), put on the Slint include path so that `import ... from
//! "cluster-layout.slint"` resolves to the right one. It is how the design is
//! told which panel it is being built for, and it is the same directory the
//! rich UI is built against, so the two layers cannot disagree.
fn main() {
    let ui = std::env::var("SLINT_UI_FILE").unwrap_or_else(|_| {
        format!("{}/../ui/safety.slint", std::env::var("CARGO_MANIFEST_DIR").unwrap())
    });
    let layout = std::env::var("MCUI_LAYOUT_DIR")
        .expect("MCUI_LAYOUT_DIR must name the generated layout for this panel");
    println!("cargo:rerun-if-env-changed=SLINT_UI_FILE");
    println!("cargo:rerun-if-env-changed=MCUI_LAYOUT_DIR");
    let config = slint_build::CompilerConfiguration::new()
        .with_include_paths(vec![layout.into()])
        .embed_resources(slint_build::EmbedResourcesKind::EmbedForSoftwareRenderer);
    slint_build::compile_with_config(&ui, config).expect("Slint compile failed");
}
