//! Discord Rich Presence.
//!
//! A background thread owns the Discord IPC connection. The UI thread only
//! updates a small shared state and an "last input" timestamp, so presence keeps
//! working (and switches to Idle) even while the window is hidden and egui is
//! not repainting.
//!
//! Art assets live on the built-in Discord application ([`DISCORD_APP_ID`]):
//! `prism_light` (active) and `prism_dark` (idle), uploaded from
//! `assets/logo/png/prism-*-1024.png`.

use std::sync::atomic::{AtomicI64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use discord_rich_presence::activity::{Activity, Assets, Timestamps};
use discord_rich_presence::{DiscordIpc, DiscordIpcClient};

/// Prism's Discord application. Client ids are public (they appear in every
/// user's activity), so shipping it in the binary is safe. It owns the
/// `prism_light` and `prism_dark` art assets.
pub const DISCORD_APP_ID: &str = "1580394766087233739";
/// Seconds without input before the presence switches to Idle.
pub const IDLE_AFTER_SECS: i64 = 10 * 60;
const ASSET_ACTIVE: &str = "prism_light";
const ASSET_IDLE: &str = "prism_dark";
const TICK: Duration = Duration::from_secs(2);
const RETRY_SECS: i64 = 15;

#[derive(Clone, Default, PartialEq)]
pub struct PresenceInput {
    pub enabled: bool,
    pub show_profile: bool,
    pub profile: Option<String>,
    pub activity: String,
}

#[derive(Clone, PartialEq)]
pub enum Status {
    Disabled,
    Connecting,
    Connected { idle: bool },
    Unavailable(String),
}

struct Shared {
    input: PresenceInput,
    status: Status,
}

pub struct Presence {
    shared: Arc<Mutex<Shared>>,
    last_input: Arc<AtomicI64>,
}

fn now_ms() -> i64 {
    std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_millis() as i64).unwrap_or(0)
}

impl Presence {
    pub fn start() -> Self {
        let shared = Arc::new(Mutex::new(Shared { input: PresenceInput::default(), status: Status::Disabled }));
        let last_input = Arc::new(AtomicI64::new(now_ms()));
        let (s, l) = (shared.clone(), last_input.clone());
        std::thread::Builder::new().name("discord-rpc".into()).spawn(move || run(s, l)).ok();
        Self { shared, last_input }
    }

    /// Call whenever the user interacts with the window.
    pub fn touch(&self) {
        self.last_input.store(now_ms(), Ordering::Relaxed);
    }

    pub fn update(&self, input: PresenceInput) {
        let mut s = self.shared.lock().unwrap();
        if s.input != input {
            s.input = input;
        }
    }

    pub fn status(&self) -> Status {
        self.shared.lock().unwrap().status.clone()
    }
}

/// What was last sent to Discord, so unchanged presences are not re-sent.
#[derive(PartialEq)]
struct Sent {
    details: String,
    state: String,
    idle: bool,
    start: i64,
}

fn run(shared: Arc<Mutex<Shared>>, last_input: Arc<AtomicI64>) {
    let mut client: Option<DiscordIpcClient> = None;
    let mut sent: Option<Sent> = None;
    let mut retry_at = 0i64;
    // Elapsed time restarts whenever the user goes idle or comes back.
    let mut phase_start = now_ms();
    let mut was_idle = false;

    loop {
        std::thread::sleep(TICK);
        let input = shared.lock().unwrap().input.clone();
        let set_status = |st: Status| shared.lock().unwrap().status = st;

        if !input.enabled {
            if let Some(mut c) = client.take() {
                let _ = c.clear_activity();
                let _ = c.close();
            }
            sent = None;
            set_status(Status::Disabled);
            continue;
        }

        let now = now_ms();
        let idle = now - last_input.load(Ordering::Relaxed) >= IDLE_AFTER_SECS * 1000;
        if idle != was_idle {
            was_idle = idle;
            phase_start = if idle { last_input.load(Ordering::Relaxed) + IDLE_AFTER_SECS * 1000 } else { now };
        }

        if client.is_none() {
            if now < retry_at {
                continue;
            }
            set_status(Status::Connecting);
            let mut c = DiscordIpcClient::new(DISCORD_APP_ID);
            match c.connect() {
                Ok(()) => {
                    client = Some(c);
                    sent = None;
                }
                Err(e) => {
                    retry_at = now + RETRY_SECS * 1000;
                    set_status(Status::Unavailable(describe(&e.to_string())));
                    continue;
                }
            }
        }

        let details = match (&input.profile, input.show_profile) {
            (Some(p), true) => format!("Profile: {p}"),
            (Some(_), false) => "Working on a game".to_string(),
            (None, _) => "No profile loaded".to_string(),
        };
        let state = if idle { "Idle".to_string() } else { input.activity.clone() };
        let want = Sent { details, state, idle, start: phase_start };
        if sent.as_ref() == Some(&want) {
            set_status(Status::Connected { idle });
            continue;
        }

        let c = client.as_mut().unwrap();
        let activity = Activity::new()
            .details(want.details.as_str())
            .state(want.state.as_str())
            .timestamps(Timestamps::new().start(want.start))
            .assets(
                Assets::new()
                    .large_image(if idle { ASSET_IDLE } else { ASSET_ACTIVE })
                    .large_text(if idle { "Prism (idle)" } else { "Prism" }),
            );
        match c.set_activity(activity) {
            Ok(()) => {
                sent = Some(want);
                set_status(Status::Connected { idle });
            }
            Err(e) => {
                // Discord closed or restarted: drop the client and reconnect later.
                if let Some(mut c) = client.take() {
                    let _ = c.close();
                }
                sent = None;
                retry_at = now + RETRY_SECS * 1000;
                set_status(Status::Unavailable(describe(&e.to_string())));
            }
        }
    }
}

fn describe(err: &str) -> String {
    let lower = err.to_ascii_lowercase();
    if lower.contains("pipe") || lower.contains("socket") || lower.contains("connect") || lower.contains("not found") {
        "Discord is not running".to_string()
    } else {
        err.to_string()
    }
}
