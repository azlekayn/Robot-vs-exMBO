//! Embeds `assets/robot-vs-exmbo.ico` into the Windows executable, so Explorer, the taskbar and a
//! shortcut to the exe show the Robot vs exMBO icon (R92). Nothing happens on other systems.
//! It also forwards the release tag (`EXMBO_RELEASE_TAG`) into the binary.

fn main() {
    println!("cargo:rerun-if-env-changed=EXMBO_RELEASE_TAG");
    if let Ok(tag) = std::env::var("EXMBO_RELEASE_TAG") {
        if !tag.is_empty() {
            println!("cargo:rustc-env=EXMBO_RELEASE_TAG={tag}");
        }
    }
    println!("cargo:rerun-if-changed=build.rs");
    println!("cargo:rerun-if-changed=assets/robot-vs-exmbo.ico");
    embed_icon();
}

fn embed_icon() {
    if std::env::var("CARGO_CFG_TARGET_OS").as_deref() != Ok("windows") {
        return;
    }
    let version = std::env::var("CARGO_PKG_VERSION").unwrap_or_default();
    let mut resource = winresource::WindowsResource::new();
    resource.set_icon("assets/robot-vs-exmbo.ico");
    // Explorer's Details tab: the product is Robot vs exMBO, not the internal crate name.
    resource
        .set("ProductName", "Robot vs exMBO")
        .set("FileDescription", "Robot vs exMBO")
        .set("OriginalFilename", "exMBO-Launcher.exe")
        .set("FileVersion", &version)
        .set("ProductVersion", &version)
        .set("CompanyName", "Robot vs exMBO contributors")
        .set("LegalCopyright", "GPL-2.0-or-later");
    // Without the Windows SDK's resource compiler the exe is still built, without its icon.
    if let Err(error) = resource.compile() {
        println!("cargo:warning=the launcher is built without its icon: {error}");
    }
}
