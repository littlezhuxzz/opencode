//! OpenHarmony specifics of the local sidecar: where the CLI is found, what the spawned service's
//! environment looks like, and which home its files live under. An app launched by the system has
//! no login shell to ask for an environment, so the user's login-shell environment is captured
//! once at startup and merged into the service, terminal and agent environments here.

#![forbid(unsafe_code)]

use std::collections::BTreeMap;
use std::io::Read;
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::{Condvar, Mutex, OnceLock, PoisonError};
use std::time::{Duration, Instant};

/// An `opencode` executable to run as the local service, for an install the folders in
/// [`BIN_DIRS`] do not hold.
pub(super) const CLI_PATH_VAR: &str = "OPENCODE_DESKTOP_CLI_PATH";

/// Folders under the user's home that hold OpenHarmony CLI installs and the tools the service
/// runs (`rg`, `git`, language servers). They go in front of the service `PATH` only when no
/// login-shell snapshot is available. The user's own order puts `~/.local/bin` first, so the
/// `devecocli` their terminal runs is the one the service finds too.
const BIN_DIRS: &[&str] = &[".local/bin", ".harmonybrew/bin", ".harmonybrew/sbin"];

/// The XDG base variables the service's folders derive from, dropped when it runs under a
/// sandbox home so no inherited value sends it back to folders it cannot write.
const XDG_VARS: &[&str] = &["XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME"];

/// The shell HiShell runs, and the one the captured environment and the service's shells use.
const LOGIN_SHELL: &str = "/usr/bin/zsh";

/// The baseline PATH the capture shell starts from (the app launch environment plus `/bin`).
const LOGIN_BASE_PATH: &str = "/usr/local/bin:/data/app/bin:/data/service/hnp/bin:/usr/bin:/bin:/vendor/bin";

/// Separates the environment from whatever the user's rc prints before it.
const LOGIN_ENV_MARKER: &str = "__OPENCODE_OHOS_LOGIN_ENV__";

/// Written under the app data folder when capture succeeds, so the next launch starts with the
/// environment while this launch's capture runs.
const LOGIN_ENV_SNAPSHOT: &str = "ohos-login-env.json";
const LOGIN_ENV_VERSION: u32 = 1;
const LOGIN_CAPTURE_TIMEOUT: Duration = Duration::from_secs(12);
const LOGIN_CAPTURE_MAX: usize = 2 * 1024 * 1024;

/// How long the service environment waits for this launch's capture before starting with the
/// previous snapshot (or none).
const LOGIN_ENV_WAIT: Duration = Duration::from_secs(4);

/// The bundled device channel (`hdc` / `hdc-direct`) and the zsh rc shim that keeps it first on
/// `PATH` after the user's rc runs. On OpenHarmony the app cannot start an hdc server, so the
/// bundled Node client talks to the on-device hdcd over TCP instead.
const HDC_BRIDGE_ENV: &str = "OPENCODE_OHOS_HDC_BRIDGE";
const HDC_BRIDGE_DIR: &str = "ohos-bridge";
const HDC_ZDOTDIR_DIR: &str = "ohos-zdotdir";
const HDC_DISABLED_VALUES: &[&str] = &["0", "off", "false", "native", "disabled"];

/// Files of the `hdc-direct` package (v0.3.2, zero runtime dependencies) embedded in the app.
const HDC_DIRECT_FILES: &[(&str, &[u8])] = &[
    ("package.json", include_bytes!("../../../../assets/hdc-direct/package.json")),
    ("LICENSE", include_bytes!("../../../../assets/hdc-direct/LICENSE")),
    ("dist/src/auth.js", include_bytes!("../../../../assets/hdc-direct/dist/src/auth.js")),
    ("dist/src/cli.js", include_bytes!("../../../../assets/hdc-direct/dist/src/cli.js")),
    ("dist/src/index.js", include_bytes!("../../../../assets/hdc-direct/dist/src/index.js")),
    ("dist/src/proto.js", include_bytes!("../../../../assets/hdc-direct/dist/src/proto.js")),
    ("dist/src/session.js", include_bytes!("../../../../assets/hdc-direct/dist/src/session.js")),
    ("dist/src/targets.js", include_bytes!("../../../../assets/hdc-direct/dist/src/targets.js")),
];

/// Shell state that is not the user's environment; never stored or applied.
const SHELL_INTERNAL_KEYS: &[&str] = &["_", "SHLVL", "PWD", "OLDPWD", "TERM"];

/// Keys the app manages itself; the user's login shell must not override them.
const LOGIN_ENV_SKIP: &[&str] = &[
    "HOME",
    "PATH",
    "PWD",
    "OLDPWD",
    "SHELL",
    "_",
    "SHLVL",
    "TERM",
    "COLORTERM",
    "LANG",
    "LC_CTYPE",
    "LC_ALL",
    "TMPDIR",
    "XDG_CONFIG_HOME",
    "XDG_DATA_HOME",
    "XDG_STATE_HOME",
    "XDG_CACHE_HOME",
    "LD_LIBRARY_PATH",
    "OPENCODE_CLIENT",
    "OPENCODE_DESKTOP_CLI_PATH",
    "OPENCODE_EXPERIMENTAL_ICON_DISCOVERY",
    "OPENCODE_EXPERIMENTAL_FILEWATCHER",
];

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

/// Adds the user's login-shell environment (or, before it is available, the OpenHarmony CLI
/// folders) to the service `PATH` and, when the user's home is out of reach, moves the service's
/// folders into the app sandbox. Applied to the environment the app resolves the CLI and
/// `service.json` from, which is also the one the spawned service runs with.
pub(super) fn apply_service_env(env: &mut BTreeMap<String, String>, wait_for_login_shell_env: bool) {
    if !apply_login_shell_env(env, wait_for_login_shell_env)
        && let Some(home) = rune::dirs::home_from(|k| std::env::var_os(k))
    {
        prepend_bin_dirs(env, &home);
    }
    if let ServiceHome::Sandbox { home, state } = service_home() {
        for var in XDG_VARS {
            env.remove(*var);
        }
        env.insert("HOME".into(), home.to_string_lossy().into_owned());
        env.insert("XDG_STATE_HOME".into(), state.to_string_lossy().into_owned());
    }
    apply_hdc_bridge(env);
}

/// Starts this launch's login-shell capture. The service environment waits for it separately, so
/// an early caller never blocks the UI while zsh runs the user's rc.
pub(crate) fn prewarm_login_shell_env() {
    prewarm();
}

fn prewarm() {
    let _ = hdc_bridge();
    let _ = login_env();
    LOGIN_ENV_STARTED.get_or_init(|| {
        let spawned = std::thread::Builder::new()
            .name("opencode-ohos-login-env".into())
            .spawn(|| {
                let captured = capture_login_shell_env();
                if let Some((shell, env)) = captured {
                    eprintln!(
                        "opencode-rune: captured login shell environment: {shell} ({} vars)",
                        env.len()
                    );
                    write_login_env_snapshot(&shell, &env);
                    let login = login_env();
                    let mut state = login.state.lock().unwrap_or_else(PoisonError::into_inner);
                    state.shell = Some(shell);
                    state.env = Some(env);
                    state.done = true;
                    login.ready.notify_all();
                    return;
                }
                eprintln!("opencode-rune: login shell capture unavailable; keeping the app environment");
                let login = login_env();
                let mut state = login.state.lock().unwrap_or_else(PoisonError::into_inner);
                state.done = true;
                login.ready.notify_all();
            });
        if spawned.is_err() {
            let login = login_env();
            let mut state = login.state.lock().unwrap_or_else(PoisonError::into_inner);
            state.done = true;
            login.ready.notify_all();
        }
    });
}

struct LoginEnv {
    state: Mutex<LoginEnvState>,
    ready: Condvar,
}

#[derive(Default)]
struct LoginEnvState {
    env: Option<BTreeMap<String, String>>,
    shell: Option<String>,
    done: bool,
}

static LOGIN_ENV: OnceLock<LoginEnv> = OnceLock::new();
static LOGIN_ENV_STARTED: OnceLock<()> = OnceLock::new();

fn login_env() -> &'static LoginEnv {
    LOGIN_ENV.get_or_init(|| {
        let persisted = read_login_env_snapshot();
        LoginEnv {
            state: Mutex::new(LoginEnvState {
                env: persisted.as_ref().map(|(env, _)| env.clone()),
                shell: persisted.map(|(_, shell)| shell),
                done: false,
            }),
            ready: Condvar::new(),
        }
    })
}

/// Merges the captured login environment into `env`: `PATH` replaces the service one (the rc's
/// full result), other variables override the app's, and the app-managed keys stay as they are.
/// Returns whether the snapshot was available (and so the fallback `BIN_DIRS` prefix is not
/// needed). With `wait`, waits for this launch's capture if it is still running.
pub(super) fn apply_login_shell_env(env: &mut BTreeMap<String, String>, wait: bool) -> bool {
    prewarm();
    let login = login_env();
    let mut state = login.state.lock().unwrap_or_else(PoisonError::into_inner);
    if wait && !state.done {
        let deadline = Instant::now() + LOGIN_ENV_WAIT;
        while !state.done {
            let remaining = deadline.saturating_duration_since(Instant::now());
            if remaining.is_zero() {
                break;
            }
            let (next, timeout) = login
                .ready
                .wait_timeout(state, remaining)
                .unwrap_or_else(PoisonError::into_inner);
            state = next;
            if timeout.timed_out() {
                break;
            }
        }
    }
    let snapshot = state.env.clone();
    let shell = state.shell.clone();
    drop(state);
    let Some(snapshot) = snapshot else { return false; };
    for (key, value) in &snapshot {
        if key == "PATH" || LOGIN_ENV_SKIP.contains(&key.as_str()) {
            continue;
        }
        env.insert(key.clone(), value.clone());
    }
    let has_path = if let Some(path) = snapshot.get("PATH") {
        env.insert("PATH".into(), path.clone());
        true
    } else {
        false
    };
    if let Some(shell) = shell.filter(|shell| Path::new(shell).is_file()) {
        env.insert("SHELL".into(), shell);
    }
    has_path
}

fn capture_login_shell_env() -> Option<(String, BTreeMap<String, String>)> {
    let home = rune::dirs::home_from(|k| std::env::var_os(k))?;
    if !home.is_dir() || !Path::new(LOGIN_SHELL).is_file() {
        return None;
    }
    let mut cmd = Command::new(LOGIN_SHELL);
    cmd.arg("-ilc")
        .arg(format!("printf '%s\\0{LOGIN_ENV_MARKER}\\0'; env -0"))
        .current_dir(&home)
        .env_clear()
        .env("HOME", &home)
        .env("PATH", LOGIN_BASE_PATH)
        .env("LANG", std::env::var("LANG").unwrap_or_else(|_| "en_US.UTF-8".into()))
        .env("TERM", "dumb")
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::null());
    if let Some(tmp) = std::env::var_os("TMPDIR") {
        cmd.env("TMPDIR", tmp);
    }
    let mut child = cmd.spawn().ok()?;
    let mut stdout = child.stdout.take()?;
    let reader = std::thread::spawn(move || {
        let mut out = Vec::new();
        let mut limited = stdout.by_ref().take((LOGIN_CAPTURE_MAX + 1) as u64);
        let _ = limited.read_to_end(&mut out);
        out
    });
    let deadline = Instant::now() + LOGIN_CAPTURE_TIMEOUT;
    let exited = loop {
        match child.try_wait() {
            Ok(Some(status)) => break Some(status),
            Ok(None) if Instant::now() < deadline => std::thread::sleep(Duration::from_millis(20)),
            _ => {
                let _ = child.kill();
                let _ = child.wait();
                break None;
            }
        }
    };
    let output = reader.join().ok()?;
    if !exited?.success() || output.len() > LOGIN_CAPTURE_MAX {
        return None;
    }
    let parsed = parse_login_env(&output)?;
    if parsed.is_empty() {
        return None;
    }
    Some((LOGIN_SHELL.to_owned(), parsed))
}

fn parse_login_env(raw: &[u8]) -> Option<BTreeMap<String, String>> {
    let mut entries = raw.split(|byte| *byte == 0);
    entries.find(|entry| *entry == LOGIN_ENV_MARKER.as_bytes())?;
    let mut env = BTreeMap::new();
    for entry in entries {
        let Ok(entry) = std::str::from_utf8(entry) else { continue; };
        let Some((key, value)) = entry.split_once('=') else { continue; };
        if !is_env_key(key) || value.is_empty() || SHELL_INTERNAL_KEYS.contains(&key) {
            continue;
        }
        env.insert(key.to_owned(), value.to_owned());
    }
    Some(env)
}

fn is_env_key(key: &str) -> bool {
    let mut bytes = key.bytes();
    matches!(bytes.next(), Some(b'A'..=b'Z' | b'a'..=b'z' | b'_'))
        && bytes.all(|byte| byte.is_ascii_alphanumeric() || byte == b'_')
}

#[derive(serde::Serialize, serde::Deserialize)]
struct LoginEnvSnapshot {
    version: u32,
    shell: String,
    env: BTreeMap<String, String>,
}

fn login_env_snapshot_path() -> Option<PathBuf> {
    super::host::data_dir().map(|data| data.join(LOGIN_ENV_SNAPSHOT))
}

fn write_login_env_snapshot(shell: &str, env: &BTreeMap<String, String>) {
    let Some(path) = login_env_snapshot_path() else { return; };
    if let Some(parent) = path.parent() {
        let _ = std::fs::create_dir_all(parent);
    }
    let snapshot = LoginEnvSnapshot {
        version: LOGIN_ENV_VERSION,
        shell: shell.to_owned(),
        env: env.clone(),
    };
    let Ok(text) = serde_json::to_vec(&snapshot) else { return; };
    let tmp = path.with_extension("json.tmp");
    if std::fs::write(&tmp, text).is_ok() {
        let _ = std::fs::rename(&tmp, &path);
    }
}

fn read_login_env_snapshot() -> Option<(BTreeMap<String, String>, String)> {
    let raw = std::fs::read(login_env_snapshot_path()?).ok()?;
    let snapshot: LoginEnvSnapshot = serde_json::from_slice(&raw).ok()?;
    if snapshot.version != LOGIN_ENV_VERSION {
        return None;
    }
    let env: BTreeMap<String, String> = snapshot
        .env
        .into_iter()
        .filter(|(key, value)| {
            is_env_key(key) && !value.is_empty() && !SHELL_INTERNAL_KEYS.contains(&key.as_str())
        })
        .collect();
    if env.is_empty() {
        return None;
    }
    let shell = if Path::new(&snapshot.shell).is_file() {
        snapshot.shell
    } else {
        LOGIN_SHELL.to_owned()
    };
    Some((env, shell))
}

struct HdcBridge {
    bin: PathBuf,
    keys: PathBuf,
    zdotdir: Option<PathBuf>,
}

/// The bridge is prepared once: the bundled hdc-direct runtime, its launchers, and the rc shim.
fn hdc_bridge() -> Option<&'static HdcBridge> {
    static BRIDGE: OnceLock<Option<HdcBridge>> = OnceLock::new();
    BRIDGE
        .get_or_init(|| {
            if hdc_bridge_disabled() {
                remove_hdc_bridge();
                return None;
            }
            let data = super::host::data_dir()?;
            let root = data.join(HDC_BRIDGE_DIR);
            let bin = root.join("bin");
            let keys = root.join("hdc");
            let runtime = root.join("hdc-direct");
            if write_hdc_runtime(&runtime).is_err() || write_hdc_launchers(&bin, &keys, &runtime).is_err() {
                eprintln!(
                    "opencode-rune: could not prepare the bundled hdc-direct bridge under {}",
                    root.display()
                );
                return None;
            }
            let zdotdir = data.join(HDC_ZDOTDIR_DIR);
            let zdotdir = ensure_zdotdir_shim(&zdotdir, &bin).then_some(zdotdir);
            Some(HdcBridge { bin, keys, zdotdir })
        })
        .as_ref()
}

fn hdc_bridge_disabled() -> bool {
    std::env::var(HDC_BRIDGE_ENV)
        .ok()
        .map(|value| value.trim().to_ascii_lowercase())
        .is_some_and(|value| HDC_DISABLED_VALUES.contains(&value.as_str()))
}

fn remove_hdc_bridge() {
    let Some(data) = super::host::data_dir() else { return; };
    let _ = std::fs::remove_dir_all(data.join(HDC_BRIDGE_DIR));
    let _ = std::fs::remove_dir_all(data.join(HDC_ZDOTDIR_DIR));
}

fn write_hdc_runtime(runtime: &Path) -> std::io::Result<()> {
    for entry in HDC_DIRECT_FILES {
        let (relative, bytes) = *entry;
        let path = runtime.join(relative);
        if let Some(parent) = path.parent() {
            std::fs::create_dir_all(parent)?;
        }
        if std::fs::read(&path).is_ok_and(|current| current.as_slice() == bytes) {
            continue;
        }
        std::fs::write(path, bytes)?;
    }
    Ok(())
}

fn write_hdc_launchers(bin: &Path, keys: &Path, runtime: &Path) -> std::io::Result<()> {
    std::fs::create_dir_all(bin)?;
    std::fs::create_dir_all(keys)?;
    let key_dir = shell_quote(&keys.to_string_lossy());
    let cli = shell_quote(&runtime.join("dist/src/cli.js").to_string_lossy());
    let direct = bin.join("hdc-direct");
    let script = format!(
        "#!/bin/sh\n\
         # opencode 生成（可安全删除，下次启动重建）：随包 hdc-direct 启动器。\n\
         # 用 PATH 上的 node 执行随包 hdc-direct 客户端；缺 node 或资产时退出 127。\n\
         HDC_KEY_DIR={key_dir}\n\
         export HDC_KEY_DIR\n\
         CLI={cli}\n\
         if [ ! -f \"$CLI\" ]; then\n\
           echo \"hdc-direct: bundled runtime missing ($CLI)\" >&2\n\
           exit 127\n\
         fi\n\
         NODE_BIN=\"$(command -v node 2>/dev/null || true)\"\n\
         if [ -z \"$NODE_BIN\" ]; then\n\
           echo \"hdc-direct: node not found in PATH\" >&2\n\
           exit 127\n\
         fi\n\
         exec \"$NODE_BIN\" \"$CLI\" \"$@\"\n"
    );
    write_launcher(&direct, &script)?;
    let hdc = bin.join("hdc");
    let script = format!(
        "#!/bin/sh\n\
         # opencode 生成（可安全删除，下次启动重建）：hdc 转发到随包 hdc-direct。\n\
         HDC_KEY_DIR={key_dir}\n\
         export HDC_KEY_DIR\n\
         exec {direct_quoted} \"$@\"\n",
        direct_quoted = shell_quote(&direct.to_string_lossy()),
    );
    write_launcher(&hdc, &script)
}

fn write_launcher(path: &Path, script: &str) -> std::io::Result<()> {
    if std::fs::read_to_string(path).ok().as_deref() != Some(script) {
        std::fs::write(path, script)?;
    }
    std::fs::set_permissions(path, std::fs::Permissions::from_mode(0o755))
}

fn shell_quote(value: &str) -> String {
    format!("'{}'", value.replace('\'', "'\\''"))
}

/// The zsh startup files that relay through the real `ZDOTDIR` and keep the bridge first on
/// `PATH` after the user's rc: `.zshenv` (every shell), `.zshrc` (interactive), `.zlogin`
/// (login); `.zprofile` only relays.
fn zdotdir_shim_files(shim: &Path, bridge_bin: &Path) -> [(&'static str, String); 4] {
    let shim_dir = shell_quote(&shim.to_string_lossy());
    let bridge_dir = shell_quote(&bridge_bin.to_string_lossy());
    let prelude = |file: &str| {
        format!(
            "# opencode 生成（可安全删除，下次启动重建）：应用内终端的 ZDOTDIR 垫片。\n\
             OPENCODE_OHOS_SHIM_ZDOTDIR={shim_dir}\n\
             if [ -z \"${{OPENCODE_OHOS_USER_ZDOTDIR:-}}\" ]; then OPENCODE_OHOS_USER_ZDOTDIR=\"${{OPENCODE_OHOS_REAL_ZDOTDIR:-${{HOME:-/}}}}\"; fi\n\
             ZDOTDIR=\"$OPENCODE_OHOS_USER_ZDOTDIR\"\n\
             if [ -f \"$ZDOTDIR/{file}\" ]; then . \"$ZDOTDIR/{file}\"; fi\n\
             OPENCODE_OHOS_USER_ZDOTDIR=\"${{ZDOTDIR:-${{HOME:-/}}}}\"\n\
             ZDOTDIR=\"$OPENCODE_OHOS_SHIM_ZDOTDIR\"\n"
        )
    };
    let pin = format!(
        "OPENCODE_OHOS_BRIDGE_BIN={bridge_dir}\n\
         if [ -d \"$OPENCODE_OHOS_BRIDGE_BIN\" ]; then\n\
           OPENCODE_OHOS_PATH_DIRS=(\"$OPENCODE_OHOS_BRIDGE_BIN\")\n\
           for OPENCODE_OHOS_PATH_DIR in ${{(s.:.)PATH}}; do\n\
             [ -z \"$OPENCODE_OHOS_PATH_DIR\" ] && continue\n\
             [ \"$OPENCODE_OHOS_PATH_DIR\" = \"$OPENCODE_OHOS_BRIDGE_BIN\" ] && continue\n\
             OPENCODE_OHOS_PATH_DIRS+=(\"$OPENCODE_OHOS_PATH_DIR\")\n\
           done\n\
           export PATH=\"${{(j.:.)OPENCODE_OHOS_PATH_DIRS}}\"\n\
           unset OPENCODE_OHOS_PATH_DIRS OPENCODE_OHOS_PATH_DIR OPENCODE_OHOS_BRIDGE_BIN\n\
         fi\n"
    );
    let restore = "export ZDOTDIR=\"$OPENCODE_OHOS_USER_ZDOTDIR\"\n\
                   unset OPENCODE_OHOS_USER_ZDOTDIR OPENCODE_OHOS_SHIM_ZDOTDIR OPENCODE_OHOS_REAL_ZDOTDIR\n";
    let zshenv = format!(
        "{}{}\nif [[ ! -o interactive && ! -o login ]]; then\n{}fi\n",
        prelude(".zshenv"),
        pin,
        restore
    );
    let zprofile = prelude(".zprofile");
    let zshrc = format!(
        "{}{}\nif [[ ! -o login ]]; then\n{}fi\n",
        prelude(".zshrc"),
        pin,
        restore
    );
    let zlogin = format!("{}{}\n{}", prelude(".zlogin"), pin, restore);
    [(".zshenv", zshenv), (".zprofile", zprofile), (".zshrc", zshrc), (".zlogin", zlogin)]
}

fn ensure_zdotdir_shim(shim: &Path, bridge_bin: &Path) -> bool {
    if !bridge_bin.is_dir() || std::fs::create_dir_all(shim).is_err() {
        return false;
    }
    for (name, content) in zdotdir_shim_files(shim, bridge_bin) {
        let path = shim.join(name);
        if std::fs::read_to_string(&path).ok().as_deref() == Some(content.as_str()) {
            continue;
        }
        if std::fs::write(&path, content).is_err() {
            return false;
        }
    }
    true
}

fn apply_hdc_bridge(env: &mut BTreeMap<String, String>) {
    let Some(bridge) = hdc_bridge() else { return; };
    prepend_path(env, &bridge.bin);
    env.insert("HDC_KEY_DIR".into(), bridge.keys.to_string_lossy().into_owned());
    let Some(zdotdir) = &bridge.zdotdir else { return; };
    let shim = zdotdir.to_string_lossy().into_owned();
    let real = env
        .get("OPENCODE_OHOS_REAL_ZDOTDIR")
        .cloned()
        .or_else(|| env.get("ZDOTDIR").filter(|value| !value.is_empty() && value.as_str() != shim).cloned())
        .or_else(|| env.get("HOME").cloned())
        .unwrap_or_else(|| "/".into());
    env.insert("OPENCODE_OHOS_REAL_ZDOTDIR".into(), real);
    env.insert("ZDOTDIR".into(), shim);
}

fn prepend_path(env: &mut BTreeMap<String, String>, dir: &Path) {
    let dir = dir.to_string_lossy().into_owned();
    let mut entries = vec![dir.clone()];
    if let Some(path) = env.get("PATH") {
        entries.extend(
            std::env::split_paths(path)
                .map(|entry| entry.to_string_lossy().into_owned())
                .filter(|entry| !entry.is_empty() && *entry != dir),
        );
    }
    env.insert("PATH".into(), entries.join(":"));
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
