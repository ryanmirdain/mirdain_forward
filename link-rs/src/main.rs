//! Mirdain Forward Link: connects Mirdain for the organization printers this computer can reach,
//! without windows, beside Mirdain Forward or on its own. On its own it signs in with a Link token
//! of its own (sign_in.rs), kept in link.json. Mirdain Forward starts it with --forward-login, to
//! use Forward's sign-in and chosen organization from Forward's settings, which it only reads.

mod account;
mod config;
mod console;
mod json;
mod link_service;
mod log;
mod org_socket;
mod printer_link;
mod printers;
mod sign_in;
mod status_channel;
mod status_report;
#[cfg(target_os = "linux")]
mod update;
mod ws;

use account::Account;
use clap::Parser;
use config::Config;
use console::Console;
use json::J;
use link_service::Outputs;
use serde_json::Value;
use status_channel::StatusChannel;
use std::sync::Arc;

const FORWARD_API_URL: &str = match option_env!("FORWARD_API_URL") {
    Some(url) => url,
    None => "https://api.mirdainsystems.com",
};

/// Connects Mirdain for the organization's printers on this network.
#[derive(Parser)]
#[command(name = "mirdain_link", about, version)]
struct Options {
    /// Mirdain API to connect to.
    #[arg(long = "api-url", value_name = "url", default_value = FORWARD_API_URL)]
    api_url: String,
    /// Use Mirdain Forward's sign-in and organization instead of Link's own Link token.
    #[arg(long = "forward-login")]
    forward_login: bool,
    /// Organization ID, instead of Forward's chosen one. Only with --forward-login.
    #[arg(long, value_name = "id")]
    organization: Option<String>,
    /// Exit when this process, Mirdain Forward, is gone.
    #[arg(long = "parent-pid", value_name = "pid")]
    parent_pid: Option<String>,
    /// Log plain lines instead of the live display, even in a terminal. Automatic when output isn't
    /// a terminal (systemd, a pipe or a file).
    #[arg(long)]
    plain: bool,
    /// Link this computer if it isn't yet, then install and start Link as the systemd service
    /// mirdain-forward-link, run as you. Run it without sudo: it asks for sudo itself.
    #[cfg(target_os = "linux")]
    #[arg(long = "install-service")]
    install_service: bool,
    /// Replace this Link with the newest release, stopping and starting the
    /// mirdain-forward-link service around it if it's running.
    #[cfg(target_os = "linux")]
    #[arg(long)]
    update: bool,
    /// Stop and remove the mirdain-forward-link service, mirdain_link on the PATH, this installed
    /// Link and its Link token. Run it without sudo: it asks for sudo itself.
    #[cfg(target_os = "linux")]
    #[arg(long)]
    uninstall: bool,
}

/// Exits Link, showing the console's last lines first.
fn exit(code: i32) -> ! {
    log::flush();
    std::process::exit(code)
}

/// Installs this binary as the systemd service mirdain-forward-link, run as the current user so it
/// uses the Link token this user linked with, and starts it. Writing the unit and running
/// systemctl go through sudo, which asks for the password in the terminal.
#[cfg(target_os = "linux")]
fn install_link_service(api_url: &str) -> i32 {
    use std::process::Command;
    let unit_path = "/etc/systemd/system/mirdain-forward-link.service";
    let binary = std::env::current_exe().expect("this executable's path");
    let mut exec = format!("\"{}\" --plain", binary.display());
    if api_url != FORWARD_API_URL {
        exec += &format!(" --api-url \"{api_url}\"");
    }
    let user = unsafe { std::ffi::CStr::from_ptr((*libc::getpwuid(libc::getuid())).pw_name) }.to_string_lossy().to_string();
    let unit = format!(
        "[Unit]\nDescription=Mirdain Forward Link\nWants=network-online.target\nAfter=network-online.target\n\n\
         [Service]\nType=simple\nUser={user}\nWorkingDirectory={}\nExecStart={exec}\nRestart=on-failure\nRestartSec=5\nTimeoutStopSec=20\n\n\
         [Install]\nWantedBy=multi-user.target\n",
        binary.parent().expect("executable's folder").display()
    );
    let file = std::env::temp_dir().join(format!("mirdain-forward-link-{}.service", std::process::id()));
    std::fs::write(&file, unit).expect("write the service unit");
    let steps: [Vec<&str>; 4] = [
        vec!["install", "-m", "644", file.to_str().expect("UTF-8 path"), unit_path],
        vec!["systemctl", "daemon-reload"],
        vec!["systemctl", "enable", "mirdain-forward-link.service"],
        // Restart, not start: an earlier install keeps running the old binary otherwise.
        vec!["systemctl", "restart", "mirdain-forward-link.service"],
    ];
    for step in steps {
        if !Command::new("sudo").args(&step).status().is_ok_and(|status| status.success()) {
            let _ = std::fs::remove_file(&file);
            critical!("Failed: sudo {}", step.join(" "));
            return 1;
        }
    }
    let _ = std::fs::remove_file(&file);
    info!("Installed and started mirdain-forward-link.service ({unit_path}). Logs: journalctl -u mirdain-forward-link -f");
    0
}

#[tokio::main]
async fn main() {
    // ring, not aws-lc-rs, keeps every TLS dependency permissively licensed.
    #[allow(deprecated)]
    rustls::crypto::ring::default_provider().install_default().expect("TLS provider");
    let options = Options::parse();
    #[cfg(target_os = "linux")]
    if options.update {
        if unsafe { libc::getuid() } == 0 {
            critical!("Run --update as the user Link was installed as, without sudo: it asks for sudo itself.");
            exit(1);
        }
        exit(update::run().await);
    }
    let api_url = options.api_url.clone();
    #[cfg(target_os = "linux")]
    let install_service = options.install_service;
    #[cfg(not(target_os = "linux"))]
    let install_service = false;
    #[cfg(target_os = "linux")]
    if install_service && (unsafe { libc::getuid() } == 0 || options.forward_login) {
        critical!("Run --install-service as the user the service should run as, without sudo or --forward-login.");
        exit(1);
    }
    #[cfg(target_os = "linux")]
    if options.uninstall {
        if unsafe { libc::getuid() } == 0 {
            critical!("Run --uninstall as the user Link was installed as, without sudo: it asks for sudo itself.");
            exit(1);
        }
        exit(update::uninstall());
    }

    // Started by Mirdain Forward: stop with it, even when it quits without stopping Link (it
    // crashed or was killed). Its children then belong to another process.
    #[cfg(unix)]
    if let Some(parent) = &options.parent_pid {
        let parent: i64 = parent.parse().unwrap_or(0);
        tokio::spawn(async move {
            let mut check = tokio::time::interval_at(
                tokio::time::Instant::now() + std::time::Duration::from_secs(2),
                std::time::Duration::from_secs(2),
            );
            loop {
                check.tick().await;
                if unsafe { libc::getppid() } as i64 != parent {
                    exit(0);
                }
            }
        });
    }

    let forward_login = options.forward_login;
    let mut config = Config::open(if forward_login { "printers.json" } else { "link.json" });
    let account = Arc::new(Account::new(&config.section("account"), &api_url));

    // On its own in a terminal, Link shows a live display instead of log lines. Beside Forward,
    // its output is Forward's. Installing prints the linking code as plain lines, so sudo's prompt
    // doesn't land in the display.
    let console = (!forward_login && !install_service && !options.plain && Console::available()).then(|| {
        let console = Console::start(&api_url);
        log::use_console(console.clone());
        console
    });
    // Tells Mirdain Forward, when it's running, each printer's state for its Link menu.
    let outputs = Arc::new(Outputs { channel: StatusChannel::start(), console: console.clone() });
    let run = |organization: i64| {
        info!("Mirdain Forward Link started for organization {organization} on {api_url}");
        tokio::spawn(link_service::run(account.clone(), api_url.clone(), organization, outputs.clone()));
    };

    if forward_login {
        if !account.signed_in() {
            critical!("Mirdain Forward isn't signed in. Sign in from Forward, then start Link again.");
            exit(1);
        }
        let organization = match &options.organization {
            Some(id) => id.trim().parse::<i32>().unwrap_or(0) as i64,
            None => account.organization(),
        };
        if organization <= 0 {
            critical!("Choose an organization in Mirdain Forward, or pass --organization.");
            exit(1);
        }
        run(organization);
        // Signed out (the refresh token was rejected): nothing left to connect with.
        account.signed_out.notified().await;
        exit(1);
    }

    // Link's own Link token, for the API it was made on.
    let saved = config.section("link");
    let linked = !saved.at("token").text().is_empty() && saved.at("api_url").text() == api_url;
    #[cfg(target_os = "linux")]
    if install_service && linked {
        exit(install_link_service(&api_url));
    }
    let link = if linked {
        saved
    } else {
        let Some(grant) = sign_in::sign_in(&account, console.as_deref()).await else { exit(1) };
        let mut link = grant.clone();
        link["api_url"] = Value::from(api_url.clone());
        config.set_section("link", link.clone());
        info!("Linked as {}", grant.at("name").text());
        #[cfg(target_os = "linux")]
        if install_service {
            exit(install_link_service(&api_url));
        }
        link
    };
    account.use_link_token(link.at("token").text());
    if let Some(console) = &console {
        console.linked(link.at("name").text(), link.at("org_id").int());
    }
    run(link.at("org_id").int());
    // Revoked: forget it, so Link asks for a new code when it starts again.
    account.signed_out.notified().await;
    critical!("Mirdain no longer accepts this computer's Link token. Start Link again to link it.");
    config.set_section("link", Value::Object(Default::default()));
    exit(1);
}
