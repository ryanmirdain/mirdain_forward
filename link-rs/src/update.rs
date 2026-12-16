//! mirdain_link --update (Linux): replaces this Link's folder with the newest release from its
//! feed on mirdainsystems.com, the Sparkle-style XML Forward's own updates use. The package must
//! carry an Ed25519 signature from the LINUX release key built into Link. While the new folder is
//! downloaded and unpacked the service keeps running; it stops only for the folder swap.
//! mirdain_link --uninstall undoes install.sh and --install-service.

use crate::{critical, info};
use base64::Engine;
use std::path::{Path, PathBuf};
use std::process::Command;

const FEED_BASE: &str = match option_env!("FORWARD_UPDATE_FEED_BASE") {
    Some(url) => url,
    None => "https://mirdainsystems.com/forward/updates",
};
// Set by release builds (link-rs.yml); without it Link can't check packages, so it won't update.
const PUBLIC_KEY: Option<&str> = option_env!("FORWARD_UPDATE_PUBLIC_KEY_LINUX");
const SERVICE: &str = "mirdain-forward-link.service";
const UNIT: &str = "/etc/systemd/system/mirdain-forward-link.service";
const PATH_LINK: &str = "/usr/local/bin/mirdain_link";

/// The package folder this Link runs from, <folder>/bin/mirdain_link, as install.sh lays it out.
/// None for any other layout, such as a cargo build, which --update and --uninstall leave alone.
fn package_folder() -> Option<PathBuf> {
    let exe = std::env::current_exe().expect("this executable's path");
    let bin = exe.parent()?;
    (bin.file_name()? == "bin").then(|| bin.parent().map(Path::to_owned)).flatten()
}

/// The value of `name="…"` in the feed's single enclosure.
fn attribute<'a>(xml: &'a str, name: &str) -> &'a str {
    let start = xml.find(&format!(" {name}=\"")).unwrap_or_else(|| panic!("feed has no {name}")) + name.len() + 3;
    &xml[start..start + xml[start..].find('"').expect("closing quote")]
}

fn version(text: &str) -> Vec<u64> {
    text.split('.').map(|part| part.parse().expect("numeric version")).collect()
}

fn sudo(args: &[&str]) -> bool {
    Command::new("sudo").args(args).status().is_ok_and(|status| status.success())
}

fn with_suffix(path: &Path, suffix: &str) -> PathBuf {
    let mut name = path.as_os_str().to_owned();
    name.push(suffix);
    PathBuf::from(name)
}

pub async fn run() -> i32 {
    let Some(key) = PUBLIC_KEY.filter(|key| !key.is_empty()) else {
        critical!("This build of Link can't update itself: it was built without the update key. Install a release.");
        return 1;
    };
    let arch = match std::env::consts::ARCH {
        "aarch64" => "arm64",
        arch => arch,
    };
    let current = env!("CARGO_PKG_VERSION");
    let http = reqwest::Client::new();
    let feed = format!("{FEED_BASE}/link-linux-{arch}.xml");
    let xml = http.get(&feed).send().await.and_then(|r| r.error_for_status()).expect("read the update feed").text().await.expect("update feed");
    let latest = attribute(&xml, "sparkle:version");
    if version(latest) <= version(current) {
        info!("Link {current} is up to date.");
        return 0;
    }
    let url = attribute(&xml, "url");
    info!("Downloading Link {latest} from {url}");
    let package = http.get(url).send().await.and_then(|r| r.error_for_status()).expect("download the update").bytes().await.expect("update package");
    let base64 = base64::engine::general_purpose::STANDARD;
    let signature = base64.decode(attribute(&xml, "sparkle:edSignature")).expect("base64 signature");
    let public = ring::signature::UnparsedPublicKey::new(&ring::signature::ED25519, base64.decode(key).expect("base64 key"));
    if package.len().to_string() != attribute(&xml, "length") || public.verify(&package, &signature).is_err() {
        critical!("The downloaded Link {latest} isn't signed by Mirdain; nothing was changed.");
        return 1;
    }

    // <folder>/bin/mirdain_link: the whole package folder is replaced, ffmpeg and notices too.
    let Some(folder) = package_folder() else {
        critical!("Only an installed Link (<folder>/bin/mirdain_link) can update itself.");
        return 1;
    };
    let (staged, old) = (with_suffix(&folder, ".new"), with_suffix(&folder, ".old"));
    for leftover in [&staged, &old] {
        let _ = std::fs::remove_dir_all(leftover);
    }
    std::fs::create_dir(&staged).expect("create the update folder");
    let archive = staged.join("package.tar.gz");
    std::fs::write(&archive, &package).expect("save the update");
    let unpacked = Command::new("tar").arg("-xzf").arg(&archive).arg("-C").arg(&staged).arg("--strip-components=1").status();
    assert!(unpacked.is_ok_and(|status| status.success()), "unpack the update");
    std::fs::remove_file(&archive).expect("remove the update archive");

    let running = Command::new("systemctl").args(["is-active", "--quiet", SERVICE]).status().is_ok_and(|status| status.success());
    if running && !sudo(&["systemctl", "stop", SERVICE]) {
        critical!("Failed: sudo systemctl stop {SERVICE}");
        return 1;
    }
    std::fs::rename(&folder, &old).expect("move the old Link aside");
    std::fs::rename(&staged, &folder).expect("move the new Link in");
    std::fs::remove_dir_all(&old).expect("remove the old Link");
    if running && !sudo(&["systemctl", "start", SERVICE]) {
        critical!("Failed: sudo systemctl start {SERVICE}");
        return 1;
    }
    info!("Updated Link {current} to {latest}{}.", if running { " and restarted its service" } else { "" });
    0
}

/// mirdain_link --uninstall: stops and removes the mirdain-forward-link service, the mirdain_link
/// link on the PATH, this Link's package folder and its Link token (link.json), so installing
/// again asks for a new code. Forward's own settings stay.
pub fn uninstall() -> i32 {
    if Path::new(UNIT).exists() {
        for step in [&["systemctl", "disable", "--now", SERVICE][..], &["rm", "-f", UNIT], &["systemctl", "daemon-reload"]] {
            if !sudo(step) {
                critical!("Failed: sudo {}", step.join(" "));
                return 1;
            }
        }
        info!("Removed {SERVICE}");
    }
    let exe = std::env::current_exe().expect("this executable's path");
    if std::fs::canonicalize(PATH_LINK).is_ok_and(|target| target == exe) {
        if !sudo(&["rm", "-f", PATH_LINK]) {
            critical!("Failed: sudo rm -f {PATH_LINK}");
            return 1;
        }
        info!("Removed {PATH_LINK}");
    }
    let token = crate::config::app_data_dir().join("link.json");
    if token.exists() {
        std::fs::remove_file(&token).expect("remove link.json");
        info!("Removed this computer's Link token ({})", token.display());
    }
    if let Some(folder) = package_folder() {
        std::fs::remove_dir_all(&folder).expect("remove Link's folder");
        info!("Removed {}", folder.display());
    }
    info!("Uninstalled Mirdain Forward Link.");
    0
}
