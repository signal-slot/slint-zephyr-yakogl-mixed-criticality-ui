// SPDX-License-Identifier: Apache-2.0
fn main() {
    let src = std::env::var("MCUI_APP_SRC").unwrap_or_else(|_| env!("CARGO_MANIFEST_DIR").to_string());
    let ui = std::path::Path::new(&src).join("ui/demo.slint");
    let config = slint_build::CompilerConfiguration::new()
        .embed_resources(slint_build::EmbedResourcesKind::EmbedForSoftwareRenderer);
    slint_build::compile_with_config(ui, config).unwrap();
    slint_build::print_rustc_flags().unwrap();
}
