//! Sets up the remote's smart-home keys as buttons by itself.
//!
//! When the bridge runs as a plugin on a hub with a remote that has smart-home keys (Harmony
//! Companion, Elite, Ultimate Home), it makes sure the hub has the plugin's "Matter buttons"
//! device and binds each key that is still free to that device's command, in every activity
//! and in Off. It only adds: a key the user bound to something else stays as it is.

use std::io;
use std::path::Path;

use serde_json::{Map, Value, json};

use crate::hub::{HubClient, HubError};

/// The plugin's id (manifest.json).
pub const PLUGIN_ID: &str = "harmony-matter";

/// The smart-home keys, by the names the hub's key maps use, in button order: `Button1` is
/// the first. The printed labels follow. The remote numbers the 2x2 pad down each column,
/// lights (left) before plugs (right): `Ha2` is Light 2 and `Ha3` is Plug 1, as presses on
/// a Companion showed (2026-12-11).
pub const KEYS: [(&str, &str); 6] = [
    ("Ha1", "Light 1"),
    ("Ha2", "Light 2"),
    ("Ha3", "Plug 1"),
    ("Ha4", "Plug 2"),
    ("RockerUp", "Dimmer +"),
    ("RockerDown", "Dimmer -"),
];

/// Remote models (`/api/rf/status` `slots[].model`) that have the smart-home keys.
const MODELS_WITH_KEYS: [&str; 3] = ["companion", "elite", "ultimate_home"];

/// The key map entries that apply in every activity that does not bind the key, and in Off. The
/// hub uses the first one a map has, as a whole: beside `"-1"` it never looks at `"default"`
/// (API.md 7.6).
const ANY_ACTIVITY: [&str; 2] = ["-1", "default"];

/// The file in the state directory that remembers the buttons.
const FILE_NAME: &str = "buttons";

/// The default button names: the keys' labels.
pub fn default_names() -> Vec<String> {
    KEYS.iter().map(|(_, label)| label.to_string()).collect()
}

/// The buttons the bridge had for the remote's keys last time. They stay when the hub cannot say
/// which remotes it has (its radio service starts after the plugin, or stopped): a Home app
/// forgets the automations of a button that is missing.
pub fn remembered(state_dir: &Path) -> Vec<String> {
    std::fs::read_to_string(state_dir.join(FILE_NAME))
        .unwrap_or_default()
        .lines()
        .filter(|l| !l.trim().is_empty())
        .take(crate::buttons::MAX_BUTTONS)
        .map(str::to_string)
        .collect()
}

/// Remembers the buttons for the next start.
pub fn remember(state_dir: &Path, names: &[String]) -> io::Result<()> {
    if remembered(state_dir) == names {
        return Ok(());
    }
    // Write beside the file and rename, as the endpoint registry does.
    let tmp = state_dir.join(format!("{FILE_NAME}.tmp"));
    std::fs::write(&tmp, names.join("\n") + "\n")?;
    std::fs::rename(tmp, state_dir.join(FILE_NAME))
}

/// Slots whose paired remote has the smart-home keys.
pub fn slots_with_keys(rf_status: &Value) -> Vec<u64> {
    let Some(slots) = rf_status.get("slots").and_then(Value::as_array) else {
        return Vec::new();
    };
    slots
        .iter()
        .filter(|s| s.get("active").and_then(Value::as_bool) == Some(true))
        .filter(|s| {
            s.get("model")
                .and_then(Value::as_str)
                .is_some_and(|m| MODELS_WITH_KEYS.contains(&m))
        })
        .filter_map(|s| s.get("slot").and_then(Value::as_u64))
        .collect()
}

/// The plugin's device in `GET /api/devices`, if there is one: its id and command names.
fn find_device(devices: &Value) -> Option<(String, Vec<String>)> {
    let list = devices.get("devices")?.as_array()?;
    let device = list
        .iter()
        .find(|d| d.get("plugin").and_then(Value::as_str) == Some(PLUGIN_ID))?;
    let id = match device.get("id").or_else(|| device.get("deviceId"))? {
        Value::String(s) => s.clone(),
        Value::Number(n) => n.to_string(),
        _ => return None,
    };
    let commands = device
        .get("commands")
        .and_then(Value::as_array)
        .map(|c| {
            c.iter()
                .filter_map(|c| c.get("name").and_then(Value::as_str).map(str::to_string))
                .collect()
        })
        .unwrap_or_default();
    Some((id, commands))
}

fn command(n: usize) -> Value {
    json!({ "name": format!("Button{n}"), "keyCode": format!("PLUGIN:{PLUGIN_ID}:Button{n}") })
}

/// Binds the first `count` keys to `Button1`... of the device, where the key is free, in the
/// entry the map falls back to: `"-1"`, else `"default"`, else a new `"-1"`. Returns the keys it bound; `Err` when the map is left as it is
/// for a reason worth saying.
pub fn bind_keys(
    map: &mut Value,
    device_id: &str,
    count: usize,
) -> Result<Vec<&'static str>, String> {
    let root = map.as_object_mut().ok_or("the key map is not an object")?;
    if !root.contains_key("activities") {
        if root
            .keys()
            .any(|k| k != "remote" && k != "devices" && k != "layers")
        {
            // An old map with the activities at the top level (API.md 7.6): not edited.
            return Err("the key map has the old layout".to_string());
        }
        root.insert("activities".to_string(), Value::Object(Map::new()));
    }
    let activities = root
        .get_mut("activities")
        .and_then(Value::as_object_mut)
        .ok_or("the key map's activities are not an object")?;
    let fallback = ANY_ACTIVITY
        .into_iter()
        .find(|name| activities.contains_key(*name));
    let filled = activities
        .iter()
        .filter(|(_, v)| v.as_object().is_some_and(|o| !o.is_empty()))
        .count();
    if fallback.is_none() && filled == 1 {
        // A key such a map does not bind uses its only activity's entry; a "-1" entry would
        // end that (API.md 7.6).
        return Err("the key map has one activity and no \"-1\" entry".to_string());
    }
    // A "-1" entry beside "default" would turn off every key bound there.
    let name = fallback.unwrap_or(ANY_ACTIVITY[0]);
    let entry = activities
        .entry(name)
        .or_insert_with(|| Value::Object(Map::new()));
    let Some(entry) = entry.as_object_mut() else {
        return Err(format!("the key map's \"{name}\" entry is not an object"));
    };
    let mut bound = Vec::new();
    for (n, (key, _)) in KEYS.iter().take(count).enumerate() {
        if entry.contains_key(*key) {
            continue;
        }
        entry.insert(
            key.to_string(),
            json!({
                "type": "command",
                "action": "device_cmd",
                "deviceId": device_id,
                "command": format!("Button{}", n + 1),
            }),
        );
        bound.push(*key);
    }
    Ok(bound)
}

/// The slots of the hub's remotes with the smart-home keys. While the hub's radio service does
/// not run, the hub answers with empty slots; that is an error here, not "no remote".
pub async fn find_slots(hub: &HubClient) -> Result<Vec<u64>, HubError> {
    let status = hub.get_value("/api/rf/status").await?;
    if radio_stopped(&status) {
        return Err(HubError::Protocol(
            "the hub's radio service is not running yet".to_string(),
        ));
    }
    Ok(slots_with_keys(&status))
}

fn radio_stopped(rf_status: &Value) -> bool {
    // The hub's stand-in answer has a number here, the service's own a boolean.
    matches!(rf_status.get("running"), Some(v) if *v == json!(false) || *v == json!(0))
}

/// Makes sure the plugin's device exists with the commands of `count` buttons and binds the free
/// keys of the remotes in `slots`. Running it again changes nothing that is already there.
/// **Changes the hub's devices and key maps.**
pub async fn setup(hub: &HubClient, slots: &[u64], count: usize) -> Result<(), HubError> {
    if slots.is_empty() || count == 0 {
        return Ok(());
    }
    let count = count.min(KEYS.len());
    let wanted: Vec<Value> = (1..=count).map(command).collect();
    let device_id = match find_device(&hub.get_value("/api/devices").await?) {
        Some((id, have)) => {
            let missing: Vec<Value> = wanted
                .iter()
                .filter(|c| !have.iter().any(|h| Some(h.as_str()) == c["name"].as_str()))
                .cloned()
                .collect();
            if !missing.is_empty() {
                let mut commands: Vec<Value> = have.iter().map(|n| json!({ "name": n })).collect();
                commands.extend(missing);
                hub.post_value(
                    "/api/device-save",
                    &json!({ "deviceId": id, "commands": commands }),
                )
                .await?;
                log::info!("remote keys: added button commands to device {id}");
            }
            id
        }
        None => {
            let answer = hub
                .post_value(
                    "/api/device-save",
                    &json!({
                        "name": "Matter buttons",
                        "plugin": PLUGIN_ID,
                        "hideOnRemote": true,
                        "commands": wanted,
                    }),
                )
                .await?;
            let id = answer
                .get("deviceId")
                .and_then(Value::as_str)
                .ok_or_else(|| HubError::Protocol("device-save gave no deviceId".to_string()))?
                .to_string();
            log::info!("remote keys: created the \"Matter buttons\" device {id}");
            id
        }
    };
    for slot in slots {
        let path = format!("/api/rf-mapping?slot={slot}");
        let mut map = hub.get_value(&path).await?;
        match bind_keys(&mut map, &device_id, count) {
            Ok(bound) if bound.is_empty() => {}
            Ok(bound) => {
                hub.post_value(&format!("/api/rf-mapping-save?slot={slot}"), &map)
                    .await?;
                log::info!("remote keys: slot {slot}: bound {}", bound.join(", "));
            }
            Err(why) => log::warn!("remote keys: slot {slot} left as it is: {why}"),
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn finds_remotes_with_keys() {
        let status = json!({ "slots": [
            { "slot": 1, "model": "companion", "active": true },
            { "slot": 2, "model": "ultimate_one", "active": true },
            { "slot": 3, "model": "elite", "active": false },
            { "slot": 4, "model": "ultimate_home", "active": true },
        ]});
        assert_eq!(slots_with_keys(&status), [1, 4]);
        assert!(slots_with_keys(&json!({})).is_empty());
    }

    #[test]
    fn finds_the_plugin_device() {
        let devices = json!({ "devices": [
            { "id": "1", "name": "TV" },
            { "id": "7", "plugin": "harmony-matter", "commands": [{ "name": "Button1" }] },
        ]});
        assert_eq!(
            find_device(&devices),
            Some(("7".into(), vec!["Button1".into()]))
        );
        assert_eq!(find_device(&json!({ "devices": [] })), None);
    }

    #[test]
    fn binds_only_free_keys_in_the_any_activity_entry() {
        let mut map = json!({
            "activities": {
                "1": { "Menu": {} },
                "2": { "Menu": {} },
                "-1": { "Ha2": { "action": "activity_start", "activityId": "1" } },
            },
            "remote": "Harmony Companion",
        });
        let bound = bind_keys(&mut map, "9", 6).unwrap();
        assert_eq!(bound, ["Ha1", "Ha3", "Ha4", "RockerUp", "RockerDown"]);
        let any = &map["activities"]["-1"];
        assert_eq!(any["Ha2"]["action"], "activity_start"); // the user's own binding stays
        assert_eq!(any["Ha1"]["command"], "Button1");
        assert_eq!(any["Ha3"]["command"], "Button3");
        assert_eq!(any["RockerDown"]["command"], "Button6");
        assert_eq!(any["Ha1"]["deviceId"], "9");
        assert_eq!(map["remote"], "Harmony Companion");
        // A second run changes nothing.
        assert!(bind_keys(&mut map, "9", 6).unwrap().is_empty());
    }

    #[test]
    fn binds_in_default_when_that_is_the_entry_in_use() {
        let mut map = json!({
            "activities": {
                "1": { "Menu": {} },
                "default": { "Ha1": { "action": "activity_start", "activityId": "1" }, "Mute": {} },
            },
        });
        assert_eq!(bind_keys(&mut map, "9", 3).unwrap(), ["Ha2", "Ha3"]);
        // No "-1" entry: it would hide the bindings of "default".
        assert!(map["activities"].get("-1").is_none());
        let default = &map["activities"]["default"];
        assert_eq!(default["Ha1"]["action"], "activity_start");
        assert_eq!(default["Ha2"]["command"], "Button2");
        assert!(default.get("Mute").is_some());
        assert!(bind_keys(&mut map, "9", 3).unwrap().is_empty());

        // With both, the hub uses "-1" only.
        let mut both = json!({ "activities": { "-1": {}, "default": { "Mute": {} } } });
        assert_eq!(bind_keys(&mut both, "9", 1).unwrap(), ["Ha1"]);
        assert_eq!(both["activities"]["-1"]["Ha1"]["command"], "Button1");
        assert_eq!(both["activities"]["default"], json!({ "Mute": {} }));

        let mut broken = json!({ "activities": { "default": null } });
        assert!(bind_keys(&mut broken, "9", 1).is_err());
        assert_eq!(broken, json!({ "activities": { "default": null } }));
    }

    #[test]
    fn a_stopped_radio_service_is_not_a_hub_without_remotes() {
        assert!(radio_stopped(&json!({ "running": 0, "slots": [] })));
        assert!(radio_stopped(&json!({ "running": false, "slots": [] })));
        assert!(!radio_stopped(&json!({ "running": true, "slots": [] })));
        assert!(!radio_stopped(&json!({ "slots": [] })));
    }

    #[test]
    fn remembers_the_buttons() {
        let dir =
            std::env::temp_dir().join(format!("harmony-matter-buttons-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        assert!(remembered(&dir).is_empty());
        std::fs::create_dir_all(&dir).unwrap();
        remember(&dir, &default_names()).unwrap();
        assert_eq!(remembered(&dir), default_names());
        std::fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn names_the_buttons_by_the_printed_labels() {
        // The pad is numbered down each column: Ha2 is the second light, Ha3 the first plug.
        assert_eq!(
            default_names(),
            [
                "Light 1", "Light 2", "Plug 1", "Plug 2", "Dimmer +", "Dimmer -"
            ]
        );
    }

    #[test]
    fn binds_as_many_keys_as_buttons() {
        let mut map = json!({});
        assert_eq!(bind_keys(&mut map, "9", 2).unwrap(), ["Ha1", "Ha2"]);
    }

    #[test]
    fn leaves_maps_it_would_change_the_meaning_of() {
        let mut one = json!({ "activities": { "1": { "Menu": {} } } });
        assert!(bind_keys(&mut one, "9", 6).is_err());
        let mut old = json!({ "1": { "Menu": {} } });
        assert!(bind_keys(&mut old, "9", 6).is_err());
        assert_eq!(old, json!({ "1": { "Menu": {} } }));
    }
}
