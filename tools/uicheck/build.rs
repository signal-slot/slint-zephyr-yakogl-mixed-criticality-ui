// SPDX-License-Identifier: Apache-2.0
//! Compiles both designs -- the rich cluster and the safety layer -- against
//! the SAME generated layout, which is the whole point of the check that
//! follows. Each goes to its own generated file so the two bins can include
//! one each; `slint::include_modules!()` would pull in both and their globals
//! would collide.
//!
//! Inputs, all absolute paths from run.sh:
//!   UICHECK_CLUSTER  the rich design: this repository's
//!                    supervisor/rich_ui/ui/cluster.slint, or yakogl's
//!                    examples/slint/ui/cluster.slint
//!   UICHECK_SAFETY   the safety design (platform/fw/ui/safety.slint)
//!   MCUI_LAYOUT_DIR  ui/<panel>/, on the Slint include path
//!   UICHECK_INCLUDE  platform/fw/ui, on the include path after the layout
//!                    (the theme this repository's rich design shares)
//!
//! A rich design that declares `app-draws-fuel` (this repository's) gets
//! the cfg `uicheck_app_draws_fuel`, so rich.rs sets it; yakogl's has none.
use std::path::PathBuf;

fn compile(src: &str, out_name: &str, env_name: &str, software: bool) {
    let src = PathBuf::from(std::env::var(src).unwrap_or_else(|_| panic!("{src} must be set")));
    let layout = PathBuf::from(std::env::var("MCUI_LAYOUT_DIR").expect("MCUI_LAYOUT_DIR"));
    let mut include = vec![layout];
    include.extend(std::env::var("UICHECK_INCLUDE").ok().map(PathBuf::from));
    let out = PathBuf::from(std::env::var("OUT_DIR").unwrap()).join(out_name);
    let kind = if software {
        // What the safe core does: bitmap glyphs pre-rendered at build time.
        slint_build::EmbedResourcesKind::EmbedForSoftwareRenderer
    } else {
        slint_build::EmbedResourcesKind::EmbedFiles
    };
    let config = slint_build::CompilerConfiguration::new()
        .with_include_paths(include)
        .embed_resources(kind);
    let deps = slint_build::compile_with_output_path(&src, &out, config)
        .unwrap_or_else(|e| panic!("slint compile {}: {e}", src.display()));
    for d in deps {
        println!("cargo:rerun-if-changed={}", d.display());
    }
    println!("cargo:rustc-env={env_name}={}", out.display());
}

fn main() {
    for v in ["UICHECK_CLUSTER", "UICHECK_SAFETY", "MCUI_LAYOUT_DIR", "UICHECK_INCLUDE"] {
        println!("cargo:rerun-if-env-changed={v}");
    }
    println!("cargo::rustc-check-cfg=cfg(uicheck_app_draws_fuel)");
    let rich = std::env::var("UICHECK_CLUSTER").expect("UICHECK_CLUSTER must be set");
    let text = std::fs::read_to_string(&rich).unwrap_or_else(|e| panic!("{rich}: {e}"));
    if text.contains("in property <bool> app-draws-fuel") {
        println!("cargo:rustc-cfg=uicheck_app_draws_fuel");
    }
    compile("UICHECK_CLUSTER", "cluster.rs", "UICHECK_CLUSTER_RS", false);
    compile("UICHECK_SAFETY", "safety.rs", "UICHECK_SAFETY_RS", true);
}
