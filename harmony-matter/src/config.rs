//! The configuration file.

use std::path::Path;

use serde::Deserialize;

use crate::hub::DEFAULT_PORT;
use crate::secrets::TokenSource;

/// The bridge's mDNS responder has this one.
const MDNS_PORT: u16 = 5353;

/// How Home apps present an activity.
#[derive(Debug, Clone, Copy, Default, PartialEq, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum DeviceKind {
    /// On/Off Plug-in Unit: an outlet.
    #[default]
    Plug,
    /// On/Off Light.
    Light,
}

#[derive(Debug, Clone, PartialEq, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Config {
    #[serde(default)]
    pub device_type: DeviceKind,
    /// Names of the buttons the remote's keys press: `Button1` is the first.
    #[serde(default)]
    pub buttons: Vec<String>,
    /// On the hub: set up the remote's smart-home keys as buttons by itself.
    #[serde(default = "yes")]
    pub remote_keys: bool,
    /// The UDP port Matter listens on.
    #[serde(default = "matter_port")]
    pub port: u16,
    /// The network adapter to use; left out, the bridge chooses one.
    #[serde(default)]
    pub interface: Option<String>,
    #[serde(rename = "hub", default)]
    pub hubs: Vec<HubConfig>,
    /// A dimmer switch that builds before 0.4.0 could follow. Read and ignored, so that their
    /// configuration still loads.
    #[serde(default)]
    rocker: serde::de::IgnoredAny,
}

#[derive(Debug, Clone, PartialEq, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct HubConfig {
    /// Prefix for activity names that exist on more than one hub.
    pub label: String,
    /// For the reader only: Matter cannot tell a Home app which room a device is in.
    #[serde(default)]
    pub room: Option<String>,
    pub host: String,
    #[serde(default)]
    pub port: Option<u16>,
    /// Where the hub's token comes from. Leave out for a hub without login, or for
    /// `127.0.0.1` on the hub itself.
    #[serde(default)]
    token: Option<TokenConfig>,
}

/// `{ env = "..." }` or `{ file = "..." }`: exactly one.
#[derive(Debug, Clone, PartialEq, Deserialize)]
#[serde(deny_unknown_fields)]
struct TokenConfig {
    env: Option<String>,
    file: Option<String>,
}

fn yes() -> bool {
    true
}

fn matter_port() -> u16 {
    rs_matter::MATTER_PORT
}

impl HubConfig {
    pub fn port(&self) -> u16 {
        self.port.unwrap_or(DEFAULT_PORT)
    }

    pub fn token_source(&self) -> Option<TokenSource> {
        let t = self.token.as_ref()?;
        t.env
            .clone()
            .map(TokenSource::Env)
            .or_else(|| t.file.clone().map(|f| TokenSource::File(f.into())))
    }
}

impl Config {
    pub fn parse(text: &str) -> Result<Self, String> {
        let config: Config = basic_toml::from_str(text).map_err(|e| e.to_string())?;
        if config.hubs.is_empty() {
            return Err("no [[hub]] in the configuration".to_string());
        }
        if config.port == 0 || config.port == MDNS_PORT {
            return Err(format!("port {} cannot be used for Matter", config.port));
        }
        if config.buttons.len() > crate::buttons::MAX_BUTTONS {
            return Err(format!("at most {} buttons", crate::buttons::MAX_BUTTONS));
        }
        if config.buttons.iter().any(|b| b.trim().is_empty()) {
            return Err("a button name must not be empty".to_string());
        }
        for (i, hub) in config.hubs.iter().enumerate() {
            if hub.host.trim().is_empty() || hub.label.trim().is_empty() {
                return Err(format!("hub {}: label and host must not be empty", i + 1));
            }
            if let Some(t) = &hub.token {
                if t.env.is_some() == t.file.is_some() {
                    return Err(format!(
                        "hub \"{}\": token needs exactly one of env, file",
                        hub.label
                    ));
                }
            }
            if config.hubs[..i]
                .iter()
                .any(|other| other.host == hub.host && other.port() == hub.port())
            {
                return Err(format!(
                    "hub \"{}\": host {} is listed twice",
                    hub.label, hub.host
                ));
            }
        }
        Ok(config)
    }

    pub fn load(path: &Path) -> Result<Self, String> {
        let text = std::fs::read_to_string(path).map_err(|e| format!("{}: {e}", path.display()))?;
        Self::parse(&text).map_err(|e| format!("{}: {e}", path.display()))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn token_forms() {
        let c = Config::parse(
            "device_type = \"light\"\n[[hub]]\nlabel = \"A\"\nhost = \"h1\"\ntoken = { env = \"T\" }\n\
             [[hub]]\nlabel = \"B\"\nhost = \"127.0.0.1\"\nport = 8090\n\
             [[hub]]\nlabel = \"C\"\nhost = \"h3\"\ntoken = { file = \"/data/t\" }\n",
        )
        .unwrap();
        assert_eq!(c.device_type, DeviceKind::Light);
        assert_eq!(c.hubs[0].token_source(), Some(TokenSource::Env("T".into())));
        assert_eq!(c.hubs[1].token_source(), None);
        assert_eq!(c.hubs[1].port(), 8090);
        assert_eq!(
            c.hubs[2].token_source(),
            Some(TokenSource::File("/data/t".into()))
        );
    }

    #[test]
    fn port_and_interface() {
        let hub = "[[hub]]\nlabel = \"A\"\nhost = \"h\"\n";
        let c = Config::parse(hub).unwrap();
        assert_eq!((c.port, c.interface), (5540, None));
        let c = Config::parse(&format!("port = 5541\ninterface = \"eth0\"\n{hub}")).unwrap();
        assert_eq!((c.port, c.interface.as_deref()), (5541, Some("eth0")));
        for bad in ["port = 0\n", "port = 5353\n", "port = 70000\n"] {
            assert!(Config::parse(&format!("{bad}{hub}")).is_err(), "{bad:?}");
        }
    }

    #[test]
    fn buttons() {
        let c = Config::parse(
            "buttons = [\"Lights\", \"Curtain\"]\n[[hub]]\nlabel = \"A\"\nhost = \"h\"\n",
        )
        .unwrap();
        assert_eq!(c.buttons, ["Lights", "Curtain"]);
    }

    #[test]
    fn a_rocker_of_an_older_build_is_ignored() {
        let hub = "[[hub]]\nlabel = \"A\"\nhost = \"h\"\n";
        for rocker in [
            "rocker = \"Dimmer\"\n",
            "rocker = { name = \"Dimmer\", ip = \"::1\" }\n",
        ] {
            let c = Config::parse(&format!("{rocker}{hub}")).unwrap();
            assert_eq!(c.hubs.len(), 1);
        }
    }

    #[test]
    fn rejects_mistakes() {
        for bad in [
            "",
            "device_type = \"lamp\"\n[[hub]]\nlabel = \"A\"\nhost = \"h\"\n",
            "[[hub]]\nlabel = \"A\"\n",
            "[[hub]]\nlabel = \"A\"\nhost = \"h\"\ntoken = { file = \"x\", env = \"y\" }\n",
            "[[hub]]\nlabel = \"A\"\nhost = \"h\"\ntoken = {}\n",
            "[[hub]]\nlabel = \"A\"\nhost = \"h\"\ntokn = \"x\"\n",
            "[[hub]]\nlabel = \"A\"\nhost = \"h\"\n[[hub]]\nlabel = \"B\"\nhost = \"h\"\n",
            "buttons = [\"A\", \" \"]\n[[hub]]\nlabel = \"A\"\nhost = \"h\"\n",
            "buttons = [\"1\",\"2\",\"3\",\"4\",\"5\",\"6\",\"7\",\"8\",\"9\"]\n[[hub]]\nlabel = \"A\"\nhost = \"h\"\n",
        ] {
            assert!(Config::parse(bad).is_err(), "{bad:?}");
        }
    }
}
