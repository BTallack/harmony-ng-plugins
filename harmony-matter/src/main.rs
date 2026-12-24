//! harmony-matter: a Hub's activities, and its remote's smart-home keys, as Matter devices.

mod bridge;
mod buttons;
mod commissioning;
mod config;
mod hub;
mod netif;
mod registry;
mod remote_keys;
mod secrets;
mod state;

use std::path::PathBuf;
use std::process::ExitCode;

use commissioning::Commissioning;
use config::Config;

const USAGE: &str = "\
usage:
  harmony-matter bridge [--config <file>] [--state-dir <dir>]
      Run the Matter bridge for the hubs of the configuration file.
      On a first start it prints the QR code and the manual pairing code.
  harmony-matter pairing-code [--state-dir <dir>]
      Print the QR code and the manual pairing code again.
  harmony-matter net-check
      Show the network adapters and whether the chosen one is ready for Matter.

State (Matter pairings and the setup passcode) is kept in --state-dir, else in the
directory named by HARMONY_MATTER_STATE, else in ~/.local/state/harmony-matter.
The configuration is --config, else HARMONY_MATTER_CONFIG, else config.toml in the state directory.
The bridge uses the wired LAN adapter, else Wi-Fi; HARMONY_MATTER_INTERFACE, or `interface` in
the configuration, names another.";

fn main() -> ExitCode {
    env_logger::Builder::from_env(env_logger::Env::default().default_filter_or("info"))
        // rs-matter logs the setup passcode (as QR and pairing code) from this module at
        // every start of an unpaired bridge. Keep it out of the log: `pairing-code` shows it.
        .filter_module("rs_matter_node", log::LevelFilter::Warn)
        // Memory bookkeeping, one line per allocation.
        .filter_module("rs_matter_stack::bump", log::LevelFilter::Warn)
        .init();
    let args: Vec<String> = std::env::args().skip(1).collect();
    let result = match args.first().map(String::as_str) {
        Some("bridge") => options(&args[1..]).and_then(|o| bridge_command(&o)),
        Some("pairing-code") => options(&args[1..]).and_then(|o| pairing_code(&o)),
        Some("net-check") => net_check(),
        _ => Err(USAGE.to_string()),
    };
    match result {
        Ok(()) => ExitCode::SUCCESS,
        Err(message) => {
            eprintln!("{message}");
            ExitCode::FAILURE
        }
    }
}

/// Options of the commands that use the state directory.
struct Options {
    state_dir: PathBuf,
    config: Option<PathBuf>,
}

/// `--state-dir`, else `HARMONY_MATTER_STATE`, else the per-user default; and `--config`,
/// else `HARMONY_MATTER_CONFIG`, else `config.toml` in the state directory.
fn options(args: &[String]) -> Result<Options, String> {
    let mut state_dir = std::env::var_os("HARMONY_MATTER_STATE").map(PathBuf::from);
    let mut config = std::env::var_os("HARMONY_MATTER_CONFIG").map(PathBuf::from);
    let mut it = args.iter();
    while let Some(arg) = it.next() {
        let target = match arg.as_str() {
            "--state-dir" => &mut state_dir,
            "--config" => &mut config,
            _ => return Err(USAGE.to_string()),
        };
        *target = Some(PathBuf::from(it.next().ok_or_else(|| USAGE.to_string())?));
    }
    let state_dir = match state_dir {
        Some(dir) => dir,
        None => {
            let base = std::env::var_os("XDG_STATE_HOME")
                .map(PathBuf::from)
                .or_else(|| {
                    std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".local/state"))
                });
            base.map(|b| b.join("harmony-matter"))
                .ok_or_else(|| "cannot find a state directory; pass --state-dir".to_string())?
        }
    };
    Ok(Options { state_dir, config })
}

fn bridge_command(options: &Options) -> Result<(), String> {
    let dir = &options.state_dir;
    let config_path = options
        .config
        .clone()
        .unwrap_or_else(|| dir.join("config.toml"));
    let config = Config::load(&config_path)?;
    let (commissioning, created) = Commissioning::load_or_create(dir)
        .map_err(|e| format!("state directory {}: {e}", dir.display()))?;
    println!("State directory: {}", dir.display());
    println!("Configuration:   {}", config_path.display());
    if created {
        println!("New setup passcode generated. To add the bridge to a home, use:");
        commissioning
            .print_pairing_info(bridge::VENDOR_ID, bridge::PRODUCT_ID)
            .map_err(|e| format!("pairing code: {e:?}"))?;
    }
    let plan = bridge::plan(&config, dir)?;
    if plan.slots.is_empty() {
        log::warn!("no activities known yet; the bridge has no devices until a hub answers");
    }
    check_port(config.port, &config_path)?;
    match bridge::run(dir, &commissioning, plan).map_err(|e| format!("bridge stopped: {e:?}"))? {
        bridge::Outcome::Restart { pause } => restart(pause),
    }
}

/// Another Matter program on the same machine may have the port; rs-matter's own error does not
/// say so. Any other problem with the socket is left for rs-matter to report.
fn check_port(port: u16, config_path: &std::path::Path) -> Result<(), String> {
    match std::net::UdpSocket::bind((std::net::Ipv6Addr::UNSPECIFIED, port)) {
        Err(e) if e.kind() == std::io::ErrorKind::AddrInUse => Err(format!(
            "UDP port {port} is already used by another program on this machine (another Matter \
             device or bridge?). Set another one in {}, above [[hub]]: port = {}",
            config_path.display(),
            if port == u16::MAX { port - 1 } else { port + 1 }
        )),
        _ => Ok(()),
    }
}

/// Starts this program again in the same process, with the same arguments, so that the hub keeps
/// the process it started. Used when the set of endpoints has to change: rs-matter's stack is
/// built once per process.
fn restart(pause: std::time::Duration) -> Result<(), String> {
    use std::os::unix::process::CommandExt;
    let exe = std::env::current_exe().map_err(|e| format!("cannot restart: {e}"))?;
    let error = std::process::Command::new(exe)
        .args(std::env::args_os().skip(1))
        .env(bridge::RESTART_PAUSE, pause.as_secs().to_string())
        .exec();
    Err(format!("cannot restart: {error}"))
}

fn pairing_code(options: &Options) -> Result<(), String> {
    let dir = &options.state_dir;
    let (commissioning, _) = Commissioning::load_or_create(dir)
        .map_err(|e| format!("state directory {}: {e}", dir.display()))?;
    commissioning
        .print_pairing_info(bridge::VENDOR_ID, bridge::PRODUCT_ID)
        .map_err(|e| format!("pairing code: {e:?}"))
}

fn net_check() -> Result<(), String> {
    let adapters = netif::adapters().map_err(|e| format!("cannot list network adapters: {e}"))?;
    let wanted = netif::wanted_from_env();
    let chosen = netif::choose(&adapters, wanted.as_deref());
    for a in &adapters {
        let mark = if chosen.is_some_and(|c| c.index == a.index) {
            "*"
        } else {
            " "
        };
        let addrs: Vec<String> = a
            .ipv4
            .iter()
            .map(|ip| ip.to_string())
            .chain(a.ipv6.iter().map(|ip| ip.to_string()))
            .collect();
        println!(
            "{mark} {:<38} {:<4} index {:<3} {}",
            a.name,
            if a.up { "up" } else { "down" },
            a.index,
            addrs.join(", ")
        );
    }
    match chosen {
        None => Err("no connected Ethernet or Wi-Fi adapter found for Matter".to_string()),
        Some(a) if !a.has_ipv6() => Err(format!(
            "\"{}\" has no IPv6 address. Matter needs IPv6. {}.",
            a.name,
            netif::IPV6_HINT
        )),
        Some(a) => {
            println!("\"{}\" is ready for Matter.", a.name);
            Ok(())
        }
    }
}
