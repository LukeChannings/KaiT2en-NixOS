// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 André Eikmeyer <andre.eikmeyer@kait2en.org>

//! Enroll a finger from Linux.
//!
//! Experimental enrollment client. The capture loop is driven off the SEP's
//! status-notification stream (the sensor captures autonomously once armed);
//! `--commit` persists the sealed catacomb blobs.
//!
//! The 16-byte **unlock token** goes in the authData field: the SEP mints it on
//! passcode validation and rejects enroll with -3 without it (proven). It is the
//! credential-set ID produced by the host-mailbox registration recipe
//! (`tools/t2-sep-mint.py`: load keybag -> scrd ContextCreate(0x24) ->
//! PrepareContext(0x13) -> VerifyPolicy(0x03) -> aks verify-secret(0x21)).
//!
//! Two ways to supply it:
//!   * **integrated** (`--keybag <file>` or `--handle <n>`): this tool runs the
//!     recipe itself by spawning the mint with `--hold` (so the authorized
//!     credset stays live on `/dev/t2sep` for the whole enroll), reads the
//!     credset off its stdout, drives EnrollMode, then releases it on exit. The
//!     mint prompts for the keybag password on the terminal; the password never
//!     touches this process or argv.
//!   * **manual** (`--token <32-hex>`): you already ran the mint elsewhere
//!     (e.g. `t2-sep-mint.py --hold --show-credset`) and paste its credset.
//!
//! With no token the tool still sends the request so the -3 can be confirmed,
//! but it cannot enrol.
//!
//! Why only the credset (and not a host `SetCredentialAvailable`) is needed:
//! HYPOTHESES 13.1a/13.1b. The Linux host-mailbox scrd connection (ep10) holds
//! cap1=0xff0fffff / cap2=0, so it can AddCredential / VerifyPolicy but NOT the
//! gated SetCredentialAvailable (cap2 & 0x900 = sbio|sprl, internal apps only).
//! It does not need to: the macOS host enroll sequence never calls it either;
//! once the passcode credset is authorized, sbio marks the sensor device-group
//! available internally during the EnrollMode we drive, and the ACM store is a
//! global by-ID pool (12.2) so that marking is visible to this connection's
//! EnrollMode by-ID lookup.
//!
//! **Precondition — the user keybag must be UNLOCKED.** Authorizing the credset
//! (above) fixes EnrollMode's `-3`, but *sealing* the captured template into the
//! Catacomb needs the user keybag's class keys, i.e. the matcher keybag in the
//! unlocked state. The recipe does NOT provide that: `verify-secret` authorizes
//! a credential but does not unlock, and even an explicit host-mailbox unlock
//! would hit a different keybag instance than the matcher's (HYPOTHESES
//! 10.3/09.11d), with no credential-only unlock path. From Linux the keybag is
//! unlocked only by the warm workflow: log in on macOS this boot, then
//! warm-restart to Linux (cold pure-Linux unlock is G1/BRANCH C, unavailable).
//! This tool reads `GetSKSLockState` (0 = unlocked) over the same BridgeXPC
//! session before arming and refuses to proceed on a locked keybag unless you
//! pass `--ignore-lock`.
//!
//! Capture-loop note (proven by static RE of the T2 `sbio-triton` SEP app,
//! HYPOTHESES 09.4c/09.5-prep/09.5-prep.2): `RequestTopologyOfTemplate` (17) and
//! `EnrollContinue` (14) are SEP no-ops here — cmd 17 returns 45, cmd 14 returns
//! 22 — because the Mesa sensor engine advances the enrollment itself. So those
//! commands are sent only for macOS parity and their status is advisory, never
//! fatal; progress is read from the notification stream and `AlignmentData` (8).
//!
//! Needs no `t2sep`: this is BiometricKit over BridgeXPC. It does need the
//! `t2-touchid` daemon stopped so only one session is open.
//!
//! ```text
//! sudo systemctl stop kait2en-t2-touchid
//! # integrated: run the recipe + arm + capture in one command
//! sudo ./t2-bio-enroll --uid 501 --keybag user.kb --commit --yes
//! # manual: paste a credset minted separately
//! sudo ./t2-bio-enroll --uid 501 --token <32-hex> --yes
//! sudo systemctl start kait2en-t2-touchid
//! ```

use std::io::BufRead;
use std::process::{Child, Command, Stdio};
use std::time::Duration;

use anyhow::{Context, Result, bail};
use t2_biometrickit::{Event, Session, proto};

/// Holds the minting child (`t2-sep-mint.py --hold`) alive for the duration of
/// the enroll so its authorized credset stays resolvable on `/dev/t2sep`, and
/// releases it (SIGTERM -> the mint closes the device) when dropped.
struct MintGuard(Child);

impl Drop for MintGuard {
    fn drop(&mut self) {
        // SAFETY: a kill(2) on our own child's pid; harmless if already gone.
        unsafe { libc::kill(self.0.id() as libc::pid_t, libc::SIGTERM); }
        let _ = self.0.wait();
    }
}

/// Run the host-mailbox registration recipe by spawning the mint with `--hold`
/// and read back the 16-byte credential-set ID. stdin/stderr are inherited so
/// the mint can prompt for the keybag password on the terminal (getpass reads
/// /dev/tty, not our pipe) and show its diagnostics; only stdout is captured,
/// whose single line is the credset hex.
fn run_mint(args: &Args) -> Result<(MintGuard, Vec<u8>)> {
    let mut cmd = Command::new("python3");
    cmd.arg(&args.mint)
        .arg("--hold")
        .arg("--show-credset")
        .arg("--uid").arg(args.uid.to_string())
        .arg("--session").arg(args.session.to_string());
    if let Some(kb) = &args.keybag { cmd.arg("--keybag").arg(kb); }
    if let Some(h) = args.handle { cmd.arg("--handle").arg(h.to_string()); }
    cmd.stdout(Stdio::piped());
    let mut child = cmd.spawn().with_context(|| {
        format!("failed to spawn the mint: python3 {} (set --mint or $T2_SEP_MINT)", args.mint)
    })?;
    let stdout = child.stdout.take().expect("piped stdout");
    let mut reader = std::io::BufReader::new(stdout);
    // The mint authorizes (prompting for the password on the tty), prints the
    // 32-hex credset to stdout with flush, then blocks on SIGTERM. Take the
    // first well-formed hex line; anything else before it is stray output.
    let mut line = String::new();
    loop {
        line.clear();
        if reader.read_line(&mut line)? == 0 {
            let status = child.wait()?;
            bail!("the mint exited before printing a credset ({status}); authorization failed");
        }
        let t = line.trim();
        if t.len() == 32 && t.bytes().all(|b| b.is_ascii_hexdigit()) {
            let token = (0..32)
                .step_by(2)
                .map(|i| u8::from_str_radix(&t[i..i + 2], 16))
                .collect::<Result<Vec<u8>, _>>()?;
            return Ok((MintGuard(child), token));
        }
    }
}

struct Args {
    uid: u32,
    token: Vec<u8>,
    keybag: Option<String>,
    handle: Option<i32>,
    session: u64,
    mint: String,
    commit: bool,
    yes: bool,
    ignore_lock: bool,
}

fn parse_args() -> Result<Args> {
    let mut uid = 501u32;
    let mut token = Vec::new();
    let mut keybag = None;
    let mut handle = None;
    let mut session = 1u64;
    let mut mint = std::env::var("T2_SEP_MINT").unwrap_or_else(|_| "tools/t2-sep-mint.py".into());
    let mut commit = false;
    let mut yes = false;
    let mut ignore_lock = false;
    let mut it = std::env::args().skip(1);
    while let Some(a) = it.next() {
        match a.as_str() {
            "--uid" => uid = it.next().and_then(|v| v.parse().ok()).ok_or_else(|| anyhow::anyhow!("--uid needs a number"))?,
            "--token" => {
                let hex = it.next().ok_or_else(|| anyhow::anyhow!("--token needs hex"))?;
                if hex.len() != 32 || !hex.is_ascii() {
                    bail!("--token needs exactly 32 ASCII hex digits");
                }
                token = (0..hex.len()).step_by(2)
                    .map(|i| u8::from_str_radix(&hex[i..i + 2], 16))
                    .collect::<Result<_, _>>()?;
            }
            "--keybag" => keybag = Some(it.next().ok_or_else(|| anyhow::anyhow!("--keybag needs a path"))?),
            "--handle" => handle = Some(it.next().and_then(|v| v.parse().ok()).filter(|&h| h > 0).ok_or_else(|| anyhow::anyhow!("--handle needs a positive number"))?),
            "--session" => session = it.next().and_then(|v| v.parse().ok()).ok_or_else(|| anyhow::anyhow!("--session needs a number"))?,
            "--mint" => mint = it.next().ok_or_else(|| anyhow::anyhow!("--mint needs a path"))?,
            "--commit" => commit = true,
            "--yes" => yes = true,
            "--ignore-lock" => ignore_lock = true,
            other => bail!("unknown argument {other}"),
        }
    }
    // Integrated mode (keybag/handle -> run the recipe here) is mutually
    // exclusive with a pre-minted --token.
    if !token.is_empty() && (keybag.is_some() || handle.is_some()) {
        bail!("--token is mutually exclusive with --keybag/--handle (integrated mode mints its own)");
    }
    Ok(Args { uid, token, keybag, handle, session, mint, commit, yes, ignore_lock })
}

fn hex(b: &[u8]) -> String { b.iter().map(|x| format!("{x:02x}")).collect() }

fn main() -> Result<()> {
    let args = parse_args()?;
    if !args.yes {
        eprintln!(
            "This writes to the SEP: it arms a real enrollment. Pass --yes.\n\
             Pass --commit to persist the sealed catacomb blobs after capture.\n\
             integrated: t2-bio-enroll --uid N --keybag <file> [--commit] --yes\n\
             manual:     t2-bio-enroll --uid N --token <32-hex> [--commit] --yes"
        );
        std::process::exit(2);
    }
    let mut s = Session::open(None, None)?;
    println!("session open, uid {}", args.uid);

    // Precondition: the matcher keybag must be UNLOCKED to seal a new template.
    // GetSKSLockState(0x27) over this BridgeXPC session reads the matcher's own
    // keybag lock field (keybag+0x26c): 0 = unlocked, non-zero (e.g. 0x55) =
    // locked. Checked here, before minting, so a locked keybag fails fast
    // without prompting for the password. See the module docs for why the
    // recipe cannot unlock it from Linux.
    match s.sks_lock_state(args.uid) {
        Ok(0) => println!("keybag unlocked (GetSKSLockState 0x0)."),
        Ok(state) if args.ignore_lock => {
            println!("keybag LOCKED (GetSKSLockState {state:#x}); continuing anyway (--ignore-lock).");
        }
        Ok(state) => {
            println!("keybag is LOCKED (GetSKSLockState {state:#x}).");
            println!(
                "Enrol needs the user keybag unlocked. From Linux that only comes from the warm path:\n\
                 log in on macOS this boot, then warm-restart to Linux (cold pure-Linux unlock is\n\
                 G1/BRANCH C, unavailable). The recipe can authorize the credset but the SEP refuses\n\
                 to seal a new template while the keybag is locked. Pass --ignore-lock to arm anyway."
            );
            return Ok(());
        }
        Err(error) => eprintln!(
            "warning: could not read keybag lock state ({error}); continuing. If the SEP refuses to\n\
             seal the template, the keybag is likely locked (do a macOS login, then warm-restart)."
        ),
    }

    // Obtain the credset token. In integrated mode run the registration recipe
    // now and keep its /dev/t2sep connection held (via the guard) for the whole
    // enroll, so the authorized credset stays resolvable by EnrollMode's by-ID
    // lookup; it is released when `_mint` drops at the end of main.
    let mut _mint: Option<MintGuard> = None;
    let token: Vec<u8> = if !args.token.is_empty() {
        args.token.clone()
    } else if args.keybag.is_some() || args.handle.is_some() {
        eprintln!("running the registration recipe via {} ...", args.mint);
        let (guard, tok) = run_mint(&args)?;
        eprintln!("credset authorized; held on /dev/t2sep for the enroll.\n");
        _mint = Some(guard);
        tok
    } else {
        eprintln!("warning: no --token/--keybag/--handle given; the SEP will reject EnrollMode with -3.\n");
        Vec::new()
    };

    let before = s.read_identities(args.uid)?.len();
    println!("identities before: {before}");

    // The 20-byte device group: first record of GetBioDeviceList (bytes 4..24).
    let (_, list) = s.raw_command(proto::GET_BIO_DEVICE_LIST, 0, &[], 264)?;
    let device_group: Vec<u8> = if list.len() >= 24 { list[4..24].to_vec() } else { vec![0u8; 20] };
    println!("device group: {}", hex(&device_group));

    // Arm the enrollment.
    let status = s.enroll_begin(args.uid, &token, &device_group)?;
    if status != 0 {
        println!("EnrollMode rejected: status {status} ({status:#x})");
        if token.is_empty() {
            println!("expected: without the 16-byte unlock token the SEP returns -3.");
        }
        s.cancel()?;
        return Ok(());
    }
    println!("EnrollMode accepted. Press and lift the finger repeatedly.\n");

    // Capture loop: advance once per accepted image, track progress, stop when
    // the SEP signals completion or we stop seeing progress.
    let mut captures = 0;
    let mut done = false;
    for _ in 0..400 {
        match s.next_event(Duration::from_secs(20))? {
            Some(Event::FingerDown) => println!("  finger down"),
            Some(Event::FingerUp) => {
                println!("  finger up  (capture {captures})");
                captures += 1;
            }
            Some(Event::Status(code)) => {
                // Progress records come through as status-bearing events. The
                // Mesa sensor engine advances the capture autonomously, so the
                // host only observes; a new identity (checked below) ends it.
                println!("  status {code}");
                match code {
                    proto::STATUS_REQUEST_FINGER_OFF => {
                        // Pull the alignment graphic (a real read) for progress;
                        // its status is advisory on the T2, so log, do not abort.
                        let (st, _) = s.raw_command(proto::ALIGNMENT_DATA, 0, &[], 3060)?;
                        if st != 0 { println!("    AlignmentData status {st:#x} (advisory)"); }
                        // EnrollContinue is a SEP no-op (returns 22); sent for
                        // macOS parity only. Never fatal.
                        let st = s.enroll_continue()?;
                        if st != 0 { println!("    EnrollContinue status {st} (advisory; SEP auto-advances)"); }
                    }
                    proto::STATUS_REQUEST_TOPOLOGY => {
                        // Phase-1 end. RequestTopologyOfTemplate (17) is a SEP
                        // no-op (returns 45) that only feeds the macOS UI, so it
                        // is skipped entirely. Keep observing the stream.
                        let st = s.enroll_continue()?;
                        if st != 0 { println!("    EnrollContinue status {st} (advisory)"); }
                    }
                    _ => {}
                }
            }
            Some(Event::MatchResult { .. }) => {}
            Some(other) => println!("  event {other:?}"),
            None => { println!("  (timeout waiting for finger)"); break; }
        }
        // Re-read identities cheaply to detect the new one appearing.
        if s.read_identities(args.uid)?.len() > before {
            done = true;
            break;
        }
    }

    let after = s.read_identities(args.uid)?;
    println!("\nidentities after: {} (was {before})", after.len());
    for id in after {
        println!("  slot {} uuid {}", id.slot, hex(&id.uuid));
    }

    if !done {
        println!("\nenrollment did not complete; nothing to persist.");
        s.cancel()?;
        return Ok(());
    }

    println!("\nnew template is enrolled in the SEP for this session.");
    if args.commit {
        // Persist the sealed catacomb blobs while the session is still live:
        // PrepareSaveCatacomb (61) / CompleteSaveCatacomb (62) /
        // ConfirmSaveCatacomb (63), all v2. The SEP produces the seal; we only
        // store it. 24-byte components: user_<uid> and master (0xffffffff).
        let user = s.save_catacomb_component(&proto::catacomb_user(args.uid))?;
        let user_path = format!("user_{:08x}.cat", args.uid);
        std::fs::write(&user_path, &user)?;
        let master = s.save_catacomb_component(&proto::catacomb_master())?;
        std::fs::write("master.cat", &master)?;
        println!("persisted {user_path} ({} B) + master.cat ({} B)", user.len(), master.len());
    } else {
        println!("(pass --commit to persist the sealed catacomb blobs)");
    }
    s.cancel()?;
    Ok(())
}
