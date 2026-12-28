//! OpenHarmony specifics of the local sidecar: where the CLI is found, what the spawned service's
//! environment looks like, and which home its files live under. An app launched by the system has
//! no login shell to ask for an environment, so the service runs with the app's own, completed
//! here.

#![forbid(unsafe_code)]

use std::collections::BTreeMap;
use std::path::{Path, PathBuf};
use std::sync::OnceLock;

/// An `opencode` executable to run as the local service, for an install the folders in
/// [`BIN_DIRS`] do not hold.
pub(super) const CLI_PATH_VAR: &str = "OPENCODE_DESKTOP_CLI_PATH";

/// Folders under the user's home that hold OpenHarmony CLI installs and the tools the service
/// runs (`rg`, `git`, language servers). They go in front of the service `PATH`, the way a
/// terminal that loads the same prefix puts them in front of the system ones.
const BIN_DIRS: &[&str] = &[".harmonybrew/bin", ".harmonybrew/sbin", ".local/bin"];

/// The XDG base variables the service's folders derive from, dropped when it runs under a
/// sandbox home so no inherited value sends it back to folders it cannot write.
const XDG_VARS: &[&str] = &["XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME"];

/// Where the local service keeps its files, and so which `service.json` registration the app and
/// the service agree on.
enum ServiceHome {
    /// The user's home with the default XDG folders: one service shared with an `opencode` run
    /// from a terminal.
    User,
    /// Folders in the app sandbox, for when the app cannot write under the user's home.
    Sandbox { home: PathBuf, state: PathBuf },
}

/// The command named by [`CLI_PATH_VAR`], when it is a file.
pub(super) fn cli_override(env: &BTreeMap<String, String>) -> Option<Vec<String>> {
    let path = env.get(CLI_PATH_VAR).map(|path| path.trim()).filter(|path| !path.is_empty())?;
    Path::new(path).is_file().then(|| vec![path.to_owned()])
}

/// The folder the service starts in: its `HOME`, when that folder exists.
pub(super) fn service_home_dir(env: &BTreeMap<String, String>) -> Option<PathBuf> {
    env.get("HOME").map(PathBuf::from).filter(|home| home.is_dir())
}

/// Adds the OpenHarmony CLI folders to `PATH` and, when the user's home is out of reach, moves
/// the service's folders into the app sandbox. Applied to the environment the app resolves the
/// CLI and `service.json` from, which is also the one the spawned service runs with.
pub(super) fn apply_service_env(env: &mut BTreeMap<String, String>) {
    if let Some(home) = rune::dirs::home_from(|k| std::env::var_os(k)) {
        prepend_bin_dirs(env, &home);
    }
    if let ServiceHome::Sandbox { home, state } = service_home() {
        for var in XDG_VARS {
            env.remove(*var);
        }
        env.insert("HOME".into(), home.to_string_lossy().into_owned());
        env.insert("XDG_STATE_HOME".into(), state.to_string_lossy().into_owned());
    }
}

fn prepend_bin_dirs(env: &mut BTreeMap<String, String>, home: &Path) {
    let mut dirs: Vec<PathBuf> = BIN_DIRS.iter().map(|dir| home.join(dir)).filter(|dir| dir.is_dir()).collect();
    if dirs.is_empty() {
        return;
    }
    if let Some(path) = env.get("PATH").filter(|path| !path.is_empty()) {
        dirs.extend(std::env::split_paths(path));
    }
    if let Ok(path) = std::env::join_paths(dirs) {
        env.insert("PATH".into(), path.to_string_lossy().into_owned());
    }
}

/// Resolved once: the first caller probes the user's home.
fn service_home() -> &'static ServiceHome {
    static HOME: OnceLock<ServiceHome> = OnceLock::new();
    HOME.get_or_init(|| {
        let user = rune::dirs::home_from(|k| std::env::var_os(k));
        if user.as_deref().is_some_and(home_is_writable) {
            eprintln!("opencode-rune: local service files go under the user's home");
            return ServiceHome::User;
        }
        let Some(data) = super::host::data_dir() else {
            eprintln!("opencode-rune: no app data folder for a sandbox service home; keeping the user's home");
            return ServiceHome::User;
        };
        let home = data.join("home");
        if std::fs::create_dir_all(&home).is_err() {
            eprintln!("opencode-rune: cannot create {} for a sandbox service home; keeping the user's home", home.display());
            return ServiceHome::User;
        }
        eprintln!("opencode-rune: local service files go under {}", home.display());
        ServiceHome::Sandbox { home, state: data }
    })
}

/// Whether a service could keep its registration, database and logs under `home`: it writes them
/// as it starts, so a home the app cannot write to cannot host one. Probed by creating the
/// registration folder and a file in it.
fn home_is_writable(home: &Path) -> bool {
    let dir = home.join(".local").join("state").join("opencode");
    if std::fs::create_dir_all(&dir).is_err() {
        return false;
    }
    let probe = dir.join(format!(".opencode-rune-probe-{}", std::process::id()));
    std::fs::File::create(&probe).is_ok_and(|_| std::fs::remove_file(&probe).is_ok())
}
