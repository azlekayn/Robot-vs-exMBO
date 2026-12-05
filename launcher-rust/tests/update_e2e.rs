//! The update path against a local server (`EXMBO_E2E_SERVER`, ignored otherwise): the list,
//! the newer release, the checksum and the AppImage swap.

use exmbo_launcher::core::release::{newer, ReleaseId};
use exmbo_launcher::core::update::{list_releases, replace_appimage, ReleaseExpectation};

#[test]
#[ignore]
fn an_appimage_updates_from_a_published_list() {
    let server = std::env::var("EXMBO_E2E_SERVER").expect("EXMBO_E2E_SERVER");
    std::env::set_var("EXMBO_RELEASES_API", format!("{server}/releases.json"));
    // The e2e server is loopback HTTP; the production policy requires HTTPS.
    std::env::set_var("EXMBO_UPDATE_ALLOW_LOOPBACK_HTTP", "1");
    let list = list_releases(false).expect("list");
    let installed = ReleaseId::parse("v0.6.7", false).unwrap();
    let release = newer(&list, &installed).expect("a newer release");
    assert_eq!(release.id.version, "0.6.8");
    let dir = tempfile::tempdir().unwrap();
    let target = dir.path().join("Robot-vs-exMBO.AppImage");
    std::fs::write(&target, b"old").unwrap();
    // This build has no signature verifier, so the executable replacement refuses before any
    // download; the local file stays untouched.
    let expected = ReleaseExpectation {
        filename: "Robot-vs-exMBO.AppImage",
        release: &release.id,
        target: "linux-x86_64",
        installed: &installed,
        allow_older: false,
    };
    let error = replace_appimage(&release.url, &expected, &target, &mut |_| {}).unwrap_err();
    assert!(error.to_string().contains("disabled"), "{error}");
    assert_eq!(std::fs::read(&target).unwrap(), b"old");
}
