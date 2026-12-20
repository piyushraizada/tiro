# Tiro — Real-Time Dictation for Windows

**Version 1.5.0**

This is the specification for Tiro 1.5.0 as built and shipped. Every number and
behaviour below is taken from the implementation (`src/main.cpp`,
`src/punctuation.cpp`), and every requirement has at least one scenario in §7.

Where the product has a limitation, this document states the limitation as a
requirement rather than omitting it. There is no history here: no superseded
design, no revision log, no future intent dressed as present behaviour.

---

## 1. Overview

Tiro is a tray application that turns speech into text in whatever control has
focus. A global hotkey opens the microphone, a streaming speech model running on
the local CPU decodes it, and the transcript is typed into the target window as
Unicode input.

- **On device, always.** No network calls, no telemetry, no cloud service.
- **Portable.** One executable; models are folders beside it; nothing is
  installed and nothing requires elevation.
- **Quiet.** One tray icon, one pop-up at a time, and no window unless the user
  asks for one.

**Priorities, in order:** accurate words; a toggle that works first time; never
typing into the wrong window; punctuation last.

---

## 2. Scope

### 2.1 In scope

Tray-resident dictation in a single local desktop session: capture, streaming
recognition, Unicode injection, microphone and model selection, a configurable
hotkey, optional Startup registration, a selectable punctuation rewrite, and the
diagnostics needed to support all of it.

### 2.2 Out of scope for 1.5.0

- Remote Desktop, session switching, resume-from-sleep recovery.
- Following the Windows default capture device *while* listening (§5.1.5).
- Voice commands, spoken punctuation, command grammars.
- A self-written punctuation middleware (the model's own punctuation is the
  product behaviour).
- Installers, services, drivers, scheduled tasks, machine-wide settings.
- Localization: the UI is English only, whatever language the model emits.

---

## 3. User interface

### 3.1 Tray icon

One icon, three states, each a distinct `.ico` loaded from the resources at
16 px (`SM_CXSMICON`).

| State | Asset | Tooltip | Meaning |
|---|---|---|---|
| Loading | `res/tiro_loading.ico` | `Tiro - starting` | Process up, engine not ready |
| Off | `res/tiro_off.ico` | `Tiro - off` | Engine resident, microphone closed |
| On | `res/tiro_on.ico` | `Tiro - listening` | Microphone open, decoding |

The artwork is the application's eye — a dark metal collar around a red-orange
lens:

- **Loading:** pale grey arcs circle the collar; no lens glow.
- **Off:** dark lens, a red band glowing along the lower rim.
- **On:** lit lens, a green band along the lower rim.

Band colour is the primary cue, band position the secondary, so "starting" can
never be mistaken for "off" at 16×16. Each size (16/24/32/48) is drawn for that
size, and each element carries a thin contrasting halo so the icon reads on
light and dark taskbars.

**State rules**

- The process starts in Loading and leaves it when the engine reports ready.
- If the engine fails at startup the state stays Loading for the life of that
  process: pale arc, microphone and model submenus greyed, and Exit is the only
  useful action. Recovery is a restart.
- Every stop path ends in Off: user stop, focus loss, device loss, engine
  failure after a successful start, opening a dialog, changing the model.
- The shell icon is added once and then modified. An Explorer restart re-adds
  the icon and re-registers the hotkey.

### 3.2 Pop-ups

Two classes, never visible together.

| | Eyeball status pop-up | Message notification |
|---|---|---|
| When | Whenever dictation is On | Any information, warning or error |
| Content | Animated eyeball, no text | Text only |
| Backdrop | Transparent, per-pixel alpha | Opaque panel in the current app theme |
| Size | 148 px square | Measured from the text + 28 px padding, 360×80 minimum |
| Position | Bottom-right of the primary work area, 16 px from both edges | Primary monitor work area, 16 px from right and bottom |
| Lifetime | As long as dictation is On | Exactly 5 s |
| Interaction | The badge is a stop button (hand cursor); the rest of the square is transparent to the mouse | None; clicks pass through |

The eyeball animates on a 33 ms timer and opens with input level (gain 1600;
attack 562, release 210 — the fraction of the remaining gap closed each tick,
registry-tunable). Attack and release were both 25% faster until 1.4.1, which
read as jitter rather than liveliness at conversational volume. It confirms the
microphone is being heard; it says nothing about recognition.

The eye belongs to the On state, not to the audio: it appears when dictation
turns on and stays until dictation ends, so a quiet microphone (or a silent
dictation) never makes it vanish and then reappear. It is also a **stop
button**: clicking the badge ends the session exactly as the hotkey does,
including the drain (§5.9.3), and never takes focus or the caret from the
document, so the mouse is a third way to end dictation. Only the drawn circle
answers a click; the transparent corners of the 148 px square belong to
whatever is underneath.

A message replaces the eyeball at once, is topmost, never takes focus, and
cannot be clicked or hovered to stay. Its text is also written to the log at
`INFO`. When the message expires the eye returns if dictation is still On.

### 3.3 Tray menu

Rebuilt from live state on every right-click, so devices plugged in and model
folders copied while the app runs appear without a restart.

| # | Item | Behaviour |
|---|---|---|
| 1 | **Select Microphone ▸** | `(System default)` then each active capture device by friendly name (max 90), current choice checked. Greyed while Loading; `(no microphones)` when none. Choosing while Off stores it; while On reopens capture immediately and restores the previous device if the new one fails. |
| 2 | **Select Model ▸** | Usable models by manifest name (max 90), active one checked. Greyed while Loading; `(no models found)` when none. Choosing another ends dictation, unloads the engine, stores the choice; the model loads at the next turn-on. |
| 3 | *separator* | |
| 4 | **Configure Hotkey…** | Opens §3.5. |
| 5 | **Disable Eyeball Animation** | Checked when the eyeball is off; applies immediately, hiding a visible pop-up. |
| 6 | **Punctuation ▸** | Submenu with **Built-in (Punctuation Model Off)** (checked when `Polish=0`, fresh-install default), **Auto-Correct After Dictating** (`Polish=1, PolishStyle=0`, default when the model is enabled), and **Auto-Correct While Dictating** (`Polish=1, PolishStyle=1`). Applies on the next dictation session without a restart; lazily starts loading `models\punctuation` when first enabled. |
| 7 | **Enable at Startup** | Checked while `%APPDATA%\…\Startup\Tiro.lnk` exists, re-derived from the file each time the menu opens. |
| 8 | *separator* | |
| 9 | **Restart** | Hands off to a fresh process and exits (§5.8.4). |
| 10 | **About** | Opens §3.4. |
| 11 | **Exit** | Terminates immediately, no confirmation, from any state. |

There is no start/stop menu item: **left-clicking the icon** toggles dictation.
Clicking the eyeball pop-up is the other mouse surface, and it only ever ends a
session (§3.2).

### 3.4 About dialog

Modal, centred, opened from the menu or `--debug --about`; it ends dictation
first. Contents:

```
Tiro 1.5.0 (<commit hash>)

Author:     Piyush Raizada
Vibe coded with Hermes Agent (Nous Research), Qwen/Qwen3.8-Flash-Next,
deepseek-ai/DeepSeek-V4.1-Flash-1017 and Gemini 4 Carbon

Log file:
<full path to app.log>

Speech model:       NVIDIA Nemotron — NVIDIA Open Model License
Punctuation model:  Horizon Labs — Apache License 2.0 (included)
Speech engine:      Nemotron streaming transducer, direct ONNX Runtime
Inference runtime:  ONNX Runtime <version> — MIT License (statically linked)

Full licence texts in LICENSE.txt and NOTICE.txt beside the executable.
```

**Copy details** copies that text to the clipboard and relabels itself
"Copied". **Close** closes the dialog, never the application.

### 3.5 Configure Hotkey dialog

Modal, centred, opened from the menu or `--debug --hotkey`. It ends dictation
first and unregisters the global hotkey while open, so keystrokes reach the
dialog instead of toggling dictation.

- Shows the current combination, or `(none)` when none is registered.
- Captures key-down events only. Bare modifiers are ignored; **Esc** cancels;
  every other key is accepted whatever its glyph.
- Renders `Ctrl+Alt+Shift+Win+<key>` in that order, naming `A`-`Z`, `0`-`9`,
  `F1`-`F12`, Space, Enter, Tab, Esc, arrows, `` ` ``, `-`, `=`; anything else
  shows as `?`.
- **OK** refuses in this order: no key (*Press a combination first.*), no
  modifier (*A shortcut needs at least one modifier.*), combination owned by
  another program (*That shortcut is already in use.*, dialog stays open).
- On success the combination is registered, written to the registry, and
  `hotkey changed to <combo>` is logged.
- **Clear** unregisters and stores 0/0; the tray left-click remains.
- **Cancel** or Esc leaves the previous combination registered.
- No notification is shown for any outcome.

---

## 4. Requirement index

| ID | Area | Section |
|---|---|---|
| FR-1 | Audio capture | §5.1 |
| FR-2 | Transcription engine | §5.2 |
| FR-3 | CPU topology | §5.3 |
| FR-4 | Target selection and injection | §5.4 |
| FR-5 | State machine and toggle | §5.5 |
| FR-6 | Notifications | §5.6 |
| FR-7 | Configuration | §5.7 |
| FR-8 | Lifecycle | §5.8 |
| FR-9 | Robustness and timing | §5.9 |
| FR-10 | Logging and privacy | §5.10 |
| FR-11 | Diagnostics | §5.11 |

---

## 5. Functional requirements

### 5.1 FR-1 Audio capture

1. **Format contract.** 16 kHz, mono, 16-bit PCM, converted to float32 in
   process. Capture delivers exactly that.
2. **Windows does the conversion.** The stream is opened shared-mode with
   `AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_EVENTCALLBACK`.
   The audio engine's channel matrixer and sample-rate converter do the work.
   The application contains no resampler, no downmixer and no third-party audio
   library.
3. **Device choice.** With no stored device, the system default console capture
   endpoint. With a stored id, that device. The id is persisted as
   `HKCU\Software\Tiro\DeviceId` and reused across restarts.
4. **Stored device missing.** `ERROR_NOT_FOUND` produces the log line
   `saved microphone not found: falling back to the system default`, the stored
   value is cleared and the default device opens. A device that exists but will
   not open is an error (§5.9).
5. **No live default-device following.** The default is resolved when capture
   opens — at turn-on and at a microphone change — not while listening. Plugging
   in a headset mid-dictation does not move the stream; an endpoint that
   disappears surfaces through FR-1.7. This is a known limitation.
6. **Device list.** Active capture endpoints only, by friendly name. Disabled,
   unplugged and ghost endpoints are not listed.
7. **Device loss.** A failing `GetNextPacketSize` or a buffer flagged
   `AUDCLNT_E_DEVICE_INVALIDATED` posts device-lost: the engine stops, capture
   closes, the state returns to Off and a notification explains it. The next
   turn-on restarts the engine.
8. **Lifetime.** While On the stream stays open with no duration limit. While
   Off, capture is closed: the microphone is not held and no audio reaches the
   model.
9. **Capture thread.** One thread owns the stream: it waits on the capture event
   with a 50 ms timeout, drains every packet, and pushes samples to the engine
   queue. Packets flagged `AUDCLNT_BUFFERFLAGS_SILENT` are not pushed.

### 5.2 FR-2 Transcription engine

1. **Models are data.** The engine reads `models\<folder>\model.json` beside the
   executable; a folder counts as a model if it is a directory containing that
   manifest. The manifest must supply file names for `encoder`, `decoder`,
   `joiner` and `tokens`, relative to the folder — the shipped manifest nests
   them in a `files` object, and the reader looks for those four keys wherever
   they appear, so the exact nesting is not load-bearing. `name` is the menu
   label; without it the folder name is used. Every other field (`family`,
   `sample_rate`, `language`, `chunk_ms`, `license`, `notice`, `source`) is
   documentation the code never reads.
2. **One engine.** Direct ONNX Runtime C API — encoder, decoder and joint
   sessions, statically linked, in process, CPU only. No server, no Python,
   no helper process.
3. **Load timing.** The model loads once, on a background thread, 1.2 s after
   the message window exists — before the user dictates, so the first toggle is
   not delayed by a cold load. Loading ends the Loading state.
4. **Residency.** The recogniser survives toggles: a toggle opens or closes
   capture and gates audio. The process therefore holds the model's memory for
   its lifetime and uses no measurable CPU while Off.
5. **Decoding.** Streaming greedy search, feature dimension 128, 560 ms chunks
   (8960 samples), CPU provider. Inference threads default to 1, applied to
   each of the encoder, decoder and joint sessions, so the shipped default is
   three inference threads in total. The mel front-end and decoder state
   handling follow the ONNX Runtime GenAI Nemotron Speech implementation.
6. **Streaming delivery.** Audio is decoded in 100 ms slices and each slice's
   new text is typed immediately. The stream is never reset inside a session: a
   pause closes a *log segment*, not the decoder, so the next sentence keeps its
   left context. Segment boundaries (2.4 s silence, 20 s speech) are bookkeeping.
7. **No revision.** Greedy decoding appends. If a result ever diverges from what
   was typed, the divergence is logged and that utterance stops being typed
   rather than rewriting the document.
8. **Recovery.** Startup failure leaves the state Loading with a notification
   and no retry; recovery is a restart. Runtime failure, device loss and model
   change leave the engine stopped; the next turn-on restarts it, loading the
   newly selected model if one was chosen.
9. **Model change.** Stops dictation, unloads the recogniser, stores the choice,
   logs `model selected: <name> (loads at the next dictation start)`. Nothing
   reloads until the next turn-on.

### 5.3 FR-3 CPU topology

1. **Discovery.** `GetLogicalProcessorInformationEx(RelationProcessorCore)`.
2. **Hybrid detection.** Performance cores are the logical processors whose
   cores report the highest `EfficiencyClass`. On homogeneous CPUs, where every
   core reports 0, all physical cores are used and the fallback is logged at
   `DEBUG`.
3. **Pinning is process-wide.** Before the recogniser creates threads, the
   process affinity mask is set to the P-core logical set; the log records
   `core pinning: <n> P-core logicals (0x<mask>)`. Pinning is skipped, with a
   logged reason, when disabled by `PinCores=0`, when the topology cannot be
   read, on multiple processor groups, when the mask is implausible, or on a
   non-hybrid CPU.
4. **No thread-level tuning.** No per-thread affinity mask, no thread priority
   change anywhere in the application.

### 5.4 FR-4 Target selection and injection

1. **Target.** The foreground window at turn-on, unless it is the shell, the
   taskbar or the desktop, in which case the last real application window is
   used. Tiro's own windows are never targets.
2. **No target.** Turn-on with no usable target closes capture immediately (the
   microphone never stays live with nothing to type into) and notifies:
   *No window to type into. Click into the document you want to dictate to, then
   turn dictation on.*
3. **Focus hand-back.** If the target is not focused — typical for a tray
   turn-on — the app calls `SetForegroundWindow`, waits 60 ms, and logs
   `focus returned to the target window` or `focus could not be returned; click
   into the document to continue`.
4. **Window ownership.** Focus counts as inside the target when the foreground
   window is the target or one of its children.
5. **Focus watch.** A 250 ms timer ends dictation when focus moves to another
   application. Shell surfaces (taskbar, tray overflow, Tiro's own windows, start
   menu) are ignored while focus has not yet been confirmed inside the target and
   for 800 ms after turn-on, so the click that starts dictation does not stop it.
   Clicking the desktop ends dictation.
6. **Injection.** `SendInput` with `KEYEVENTF_UNICODE`: one `INPUT` per UTF-16
   code unit, down then up. No virtual-key mapping, no `WM_CHAR`, no clipboard,
   no pacing in the dictation path. Surrogate pairs are sent as their two code
   units. Nothing is substituted: newline, tab and carriage return are typed as
   themselves if the model emits them.
7. **Spacing.** Segments are appended verbatim. A single space is inserted
   before a segment only when it is the first of a session, the last character
   typed was not whitespace, and the new text does not start with whitespace. No
   trailing space is ever added.
8. **Refusals.** A segment is discarded with a log line if the target window is
   gone or is not focused when the injector is about to type. Nothing is held for
   a later window.
9. **Drain typing (§5.9.3).** After a user stop the injector may return focus to
   the target once and type the remaining tail; if focus cannot be returned the
   tail is discarded.
10. **Queue.** Up to 16 pending segments; on overflow the oldest is dropped with
    a warning. A segment that takes more than 1 s to type is logged as a warning
    with its duration.
11. **Known limitation.** `SendInput` cannot deliver keystrokes to windows at a
    higher integrity level (elevated applications, secure desktop, Task Manager)
    and the OS reports no error; text for such a window is lost silently. This is
    accepted.

### 5.5 FR-5 State machine and toggle

1. **States.** `Loading`, `Off`, `On` — one global state, mirrored by the tray
   icon (§3.1) and by whether capture is open.
2. **Turn-on.** Refused with a notification when no capture device exists.
   Otherwise: restart the engine if it is stopped, open capture, record target
   and focus, set On, show the eyeball.
3. **User turn-off.** Close capture first, then drain (§5.9.3), then Off. The
   user has three ways to ask for it: the hotkey, a tray left-click, and a
   click on the eyeball while it is up. All three are the same stop — the drain
   still types the last words.
4. **Forced turn-off.** Focus loss, device loss, engine failure, opening a
   dialog or changing the model stop immediately: injector queue cleared,
   pending audio dropped, capture closed, Off. In-flight words are discarded by
   design.
5. **Loading.** Toggling while Loading is ignored and logged; Exit works from
   every state.
6. **Click guard.** A turn-on within 500 ms of an automatic focus-loss stop is
   ignored, so the click that moved focus away cannot immediately restart
   dictation.
7. **Toggle and stop surfaces.** Tray left-click and the global hotkey toggle
   either way; a click on the eyeball ends a session and never starts one, and
   the click never takes focus from the document.

### 5.6 FR-6 Notifications

1. **One at a time.** A message replaces the current message and the eyeball;
   a turn-on replaces a message with the eyeball; a message that expires while
   dictation is still On gives the eye back. The eye has no timer of its own.
2. **Behaviour.** 5 s lifetime, topmost, no activation, no taskbar entry,
   primary monitor, right-aligned 16 px above the work-area bottom, sized to its
   text, never interactive.
3. **The complete message set:**

| Situation | Text |
|---|---|
| Turn-on with no capture device | `No microphones available to transcribe.` |
| Device busy | `Could not open the microphone - it may be in use by another application.` |
| Audio service stopped | `The Windows audio service is not running.` |
| Endpoint creation failed | `The microphone could not be opened.` |
| Format refused | `The microphone does not support 16 kHz mono audio.` |
| Other open failure | `The microphone could not be opened.` |
| No target window | `No window to type into. Click into the document you want to dictate to, then turn dictation on.` |
| Focus left the target | `Dictation stopped: "<window title>" lost focus.` |
| Capture device lost | `The microphone used for transcription was lost. Dictation stopped.` |
| Engine failed to load | `Transcription engine failed to load. See the log file.` |
| Polish enabled, model absent | `Punctuation model is missing from the Tiro folder. Restore models\punctuation beside Tiro.exe, then restart Tiro.` |
| Startup folder unavailable | `Could not find your Startup folder.` |
| Startup shortcut failed | `Could not create the Startup shortcut.` |
| Restart hand-off failed | `Could not restart.` |
| Diagnostic test | `This is a test notification. It disappears after five seconds.` |

4. **No notification** for: a successful turn-on (the eyeball is the feedback), a
   user stop (hotkey, tray click or an eyeball click), hotkey change or clear,
   successful microphone or model change, successful Startup shortcut change,
   engine-ready, About or Exit. All are logged.

### 5.7 FR-7 Configuration

All settings are values under `HKCU\Software\Tiro`. The application writes only
seven of them.

| Value | Type | Default | Written by | Meaning |
|---|---|---|---|---|
| `DeviceId` | REG_SZ | `""` | microphone change, fallback | Endpoint id; empty = system default |
| `ModelFolder` | REG_SZ | `""` | model change | Model subfolder; empty = first usable model |
| `HotkeyMods` | REG_DWORD | `3` (Ctrl+Alt) | hotkey dialog | Modifier mask |
| `HotkeyVk` | REG_DWORD | `32` (Space) | hotkey dialog | Virtual key; 0 = no global hotkey |
| `ShowEye` | REG_DWORD | `1` | tray toggle | 0 disables the eyeball entirely |
| `Polish` | REG_DWORD | `0` | tray Punctuation menu | 1 enables punctuation polish from the next dictation |
| `PolishStyle` | REG_DWORD | `0` | tray Punctuation menu | 0 = Auto-Correct After Dictating (default when `Polish=1`); 1 = Auto-Correct While Dictating |

Read-only tuning values (no UI exposes them): `LogText` 0, `RecordWav` 0,
`PinCores` 1, `Threads` 0 (→1), `PolishThreads` 1, `SilenceRmsPct` 1 (→0.01
RMS), `PauseMs` 2400 (min 200), `MaxUtteranceMs` 20000, `Rule1Ms`/`Rule2Ms`
2500, `Rule3Ms` 15000, `SliceMs` 100, `ChunkMs` 100 (self-test only), `EyeGain`
1600, `EyeAttack` 562, `EyeRelease` 210.

1. **Default hotkey** is `Ctrl+Alt+Space`, registered with `MOD_NOREPEAT`. A
   registration failure at startup is logged at `WARN`; the app continues
   without a hotkey and the tray left-click still works.
2. **No hotkey.** `HotkeyVk = 0` registers nothing.
3. **Re-registration.** At startup, after the dialog closes, and after an
   Explorer restart.
4. **Notification theme** follows
   `HKCU\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize\AppsUseLightTheme`,
   defaulting to light when absent.

### 5.8 FR-8 Lifecycle

1. **Single instance.** Named mutex `Local\Tiro.SingleInstance`. A second
   launch posts a message to the first window and exits 0 without a window,
   balloon or notification; the first logs
   `second instance was refused: already running`.
2. **Debug bypass.** `--debug` skips the check and logs
   `debug mode: running alongside the live instance`, so diagnostics can run
   beside a live tray copy. Two icons and two hotkey registrations are possible
   in that mode and that is intended.
3. **Startup registration.** **Enable at Startup** creates or deletes
   `%APPDATA%\Microsoft\Windows\Start Menu\Programs\Startup\Tiro.lnk`, a shell
   link to the executable with its working directory set to the executable's
   folder, so `models\` resolves. No Run key is used; the menu check reflects the
   file's existence.
4. **Restart.** Launches `<exe> --wait-pid <pid>` detached and exits; nothing is
   inherited across the hand-off, so the child opens the old process by id to
   wait for it (up to 15 s) before taking the mutex.
5. **Shutdown.** Injector stopped (5 s grace), engine unloaded, capture closed,
   hotkey unregistered, tray icon deleted, `shutdown` logged.

### 5.9 FR-9 Robustness and timing

1. **No microphone.** Turn-on refused with a notification; state stays Off;
   capture never opens.
2. **Engine missing or corrupt at startup.** State stays Loading with a
   notification and an error; restart the application after fixing the model.
3. **User stop drains.** A user stop closes the microphone first, then lets the
   decoder finish what was already spoken:
   - the engine decodes the queued audio for up to **2 s**; past the deadline the
     remainder is dropped with `drain: deadline passed, the rest of the backlog
     is dropped`;
   - the app then waits up to **3 s** (20 ms poll) for the injector to finish;
   - polish, when enabled, waits up to a further **3 s** for delivery to settle;
   - the log then records `drain: tail released after user stop`.

   The intent is that the last words spoken are typed, not deleted. Forced stops
   skip all of this and discard the tail.
4. **Forced stop.** Focus loss, device loss, engine failure, dialog or model
   change: queue cleared, pending audio dropped, capture closed, Off.
5. **Backpressure.** The engine queue holds 20 s. When inference falls behind,
   the **oldest** one second is discarded per push and the shed total is warned
   about on the first and every tenth event; the state stays On, so dictation
   degrades rather than dropping out.
6. **Injector backpressure.** 16 segments, oldest dropped (§5.4.10).
7. **Recovery summary.** Lost device, changed model and runtime engine failure
   leave the engine stopped; the next turn-on restarts it. Startup failure is
   never retried automatically.

### 5.10 FR-10 Logging and privacy

1. **File.** `%LOCALAPPDATA%\Tiro\logs\app.log`, UTF-8, one line per event,
   opened-appended-closed per write so it can be read while the app runs.
2. **Format.** `YYYY-MM-DD HH:MM:SS [LEVEL] message` — local time, no
   milliseconds, no thread id.
3. **Levels.** `DEBUG`, `INFO`, `WARN`, `ERROR`, all always written; there is no
   filtering and no verbosity setting. `DEBUG` covers loaded icon handles and a
   periodic `audio: peak=<n>% frames=<n>` meter line.
4. **Rotation.** At startup only: an `app.log` of 2 MB or more is moved to
   `app.log.old`, one generation kept. A running session never rotates.
5. **Speech is not logged by default.** With `LogText=0` the log records
   `utterance (…)` lengths and `inject: <n> chars`, never the words. `LogText=1`
   records the words — a support switch, read once per process, never enabled by
   the UI.
6. **Audio is not recorded by default.** With `RecordWav=1` each engine session
   writes `capture-YYYYMMDD-HHMMSS.wav` (16 kHz mono 16-bit PCM, exactly what the
   recogniser received) into the logs folder.
7. **Self-test is the exception.** It logs its transcript regardless of
   `LogText` (§5.11.1).
8. **Never logged:** clipboard contents, target window contents, or audio beyond
   the meter line.
9. **No Event Log.** A portable executable cannot register an Event Log source
   without writing to HKLM, so the file is the log of record. No hooks of any
   kind are installed, and the process makes no network calls.
10. **Bounded lines.** A message longer than the log line buffer is truncated
   with `... [truncated]`. Logging never ends the process: a long dictation under
   `LogText=1` must not be able to abort the app whose words it is recording.

### 5.11 FR-11 Diagnostics

Diagnostic switches are inert without `--debug`: each logs
`diagnostic switch ignored (needs --debug): <switch>` and does nothing. `--debug`
changes exactly two things — it bypasses single instance, and it enables these
switches. It grants no privilege, starts no dictation, and touches neither
`LogText` nor `RecordWav`.

| Switch | Behaviour |
|---|---|
| `--debug` | Enables the rest; bypasses single instance; logs that it did |
| `--about` | Ends dictation, opens About, quits |
| `--hotkey` | Ends dictation, opens the hotkey dialog, quits |
| `--notify` | Shows the test notification, quits after 6 s |
| `--startup-toggle` | Creates or removes the Startup shortcut, quits |
| `--restart` | Same hand-off as the menu item |
| `--selftest <wav>` | Replays a WAV through the real recogniser (§5.11.1) |
| `--live <wav> [--target <title>]` | Feeds a WAV into the live pipeline in the On state, optionally pinning a window by title, then keeps running |
| `--rewrite-demo` | One-shot rewrite test against an owned RICHEDIT50W window; logs PASS/FAIL and quits |
| `--eyeball-demo` | Checks the eye's contract against an owned window - it stays up past five seconds of silence, its transparent corner falls through, a click on the badge stops dictation, and the document keeps the foreground throughout; logs PASS/FAIL and exits 0/1 |
| `--uia-rewrite` | Types into the window titled `TIRO-UIA-TARGET` (a Chromium page the harness starts), runs the UIA rewrite, logs PASS/FAIL with the stage that refused, closes that window, exits 0/1 |
| `--polish-file <in> <out>` | Runs the polish model over a UTF-8 file; exit 2 if the model will not load, 3 on I/O failure |
| `--polish-tokens <in> <out>` | Dumps token ids for verifying the tokenizer |

1. **Self-test.** `--selftest` loads the selected model, feeds the WAV in 100 ms
   chunks through the same stream and segmenter as live dictation, and logs
   `selftest: <n> s of audio`, one `selftest segment [pause|long]: <delta>` per
   segment, `selftest final: <full transcript>` and `selftest: done`. It never
   opens the microphone, writes nothing to stdout or stderr, and **always exits
   0** — the transcript is the result, not the exit code. A wrong-format WAV logs
   an error and still exits 0, and so does a WAV whose declared chunk lengths
   disagree with the file: nothing is read past the bytes the file actually
   contains.
2. **Log-only output.** A GUI process has no console; every diagnostic reports
   through `app.log`.

---

## 6. Technical architecture

### 6.1 Process shape

One process, one message window, one tray icon, and up to six threads: UI,
capture, engine, injector, polish, polish-init. No service, no watchdog, no
second process except the deliberate restart hand-off.

### 6.2 Capture pipeline

`IAudioClient` (shared, event-driven, auto-converted) → capture thread → sample
queue → engine thread. The capture thread waits on a Windows event with a 50 ms
timeout, drains every packet, skips silent ones, and pushes 16-bit mono samples.

### 6.3 Queue and backpressure

The engine queue is a deque of float samples capped at 20 s (320,000 samples).
A push that would exceed the cap discards the oldest second; the shed counter is
reported on the first and every tenth event
(`audio: inference behind, shed <n> s of oldest audio in total`). Dropping the
oldest keeps latency bounded and keeps the speech the user is waiting for.

### 6.4 Inference

The engine thread wakes on a 50 ms condition-variable wait, takes the whole
queue, clears it, and decodes in 100 ms slices while the stream reports ready.
After each slice the new text goes straight to the injector. On a segment
boundary (2.4 s silence or 20 s speech) the current delta is delivered and the
boundary bookkeeping resets — never the stream.

The model window is 560 ms. Endpoint rules are configured in the recogniser
(2500/2500/15000 ms) but the application never consults them, because the stream
is never reset.

### 6.5 Injection

One injector thread and one work queue. Delivery is `SendInput` with
`KEYEVENTF_UNICODE` per code unit under a "delivering" flag that the polish pass
waits on. Focus is checked before typing; a segment whose target is not
foreground is dropped, except during a user-stop drain where focus is returned
once.

### 6.6 Notifications

One layered pop-up class for messages and one for the eyeball, both
`WS_EX_NOACTIVATE | WS_EX_TOPMOST` tool windows, so neither can take the
keyboard focus or the caret from the window being dictated into. Messages are
also `WS_EX_TRANSPARENT`: they are output-only and every click belongs to
whatever is underneath. The eye is the opposite - it is a mouse target, so it
carries no `WS_EX_TRANSPARENT` and instead answers `WM_NCHITTEST` with
`HTCLIENT` only inside the drawn badge and `HTTRANSPARENT` for the corners of
its square; a left press that starts on the badge and is released on it is a
click, and that click is the user stop (§5.9.3) - the session's words are
still drained and polished. Messages size themselves to their text and dismiss
on a 5 s timer; when one expires while dictation is On, the eye comes back.
The eyeball animates on a 33 ms timer from high-passed
voice-band RMS (stripping DC bias and sub-150 Hz mains/fan hum without altering
the PCM fed to the recogniser), max-held across capture packets, with a
speech-gated ambient hum envelope floor and a pop-guarded slew-limited speech
ceiling. It has no silence fade: it is shown when dictation turns on and hidden
when dictation ends, whatever the microphone is doing.

### 6.7 Punctuation rewrite

Off by default (`Polish=0`); choosing a mode under **Punctuation ▸** latches at
the start of the next dictation session so an utterance in flight is never
interrupted. The second ONNX model ships inside the zip at `models\punctuation\`
(`tokenizer.json`, `config.json` containing `id2label`, and
`model_quantized.onnx`; 289 MB for the five files, pinned by
`dist\punctuation.sha256`). It is loaded on a background thread at startup (or
lazily when first selected in the tray menu), and only when `Polish=1`.
Two behaviours are selectable:

- **Auto-Correct While Dictating (`PolishStyle=1`):** During live speech,
  ASR tokens accumulate in memory with a 4-word lookbehind window (relaxing to
  1 held word on a ~1 s speech pause so mid-thought pauses do not commit a
  premature period, and flushing completely with a guaranteed closing mark at a
  **user** stop). Each committed prefix is punctuated and capitalised in memory
  by `punct::Polish` over the session context before keystrokes ever enter the
  target window, so every keystroke moves strictly forward with zero selection,
  deletion, or UIA read-back, working in every Windows application (including
  Scintilla and terminals).

- **Auto-Correct After Dictating (`PolishStyle=0`, default when `Polish=1`):**
  Words stream immediately as the speech model hears them. At a **user** stop
  only, the session text is rewritten in process — punctuation
  restored at word ends (with a guaranteed closing mark when the final word ends
  bare), sentence starts capitalised, standalone "i" → "I",
  whitespace collapsed, 400-token windows with 50-token overlap — and the target is
  updated in one act: for classic `EDIT`/`RichEdit` controls, `EM_EXSETSEL` plus
  `EM_REPLACESEL` are queued back-to-back with redraw suspended, so the control
  replaces the dictated span inside its own thread without ever painting a
  selection — after that span has been **read back and confirmed to be exactly the
  text Tiro typed**, so a caret that has moved in the meantime leaves the document
  untouched (`EM_GETTEXTRANGE` on a RichEdit, a whole-document read on a classic
  EDIT, which answers no range message). Chromium/Electron/WinUI inputs that
  expose a writable UIA `ValuePattern` are rewritten in one `SetValue` call,
  applied only after the raw
  span is verified to sit exactly where the caret left it; Tiro then waits for the
  accessibility tree to report the new value and places the caret at the end of
  the polished span, so dictation can continue from there. Because the
  accessibility tree can lag the last keystroke — Chromium exposes no
  `ValuePattern` at all for roughly the first 100 ms after a control takes focus —
  the handshake is retried for up to 400 ms before it counts as a refusal; a
  definitive answer (a read-only target, a `ComboBox`/`Document`, an `EditContext`
  or rich-text `contenteditable` surface, or an element that previously swallowed
  `SetValue`) is never retried and skips whole-value writes immediately so rich
  formatting such as `@mentions` and links is never flattened.
  Targets matching
  neither get one more route before they are given up on: after confirming the
  exact characters behind the caret match what this session dictated (collapsing
  the caret range onto its end first, clamping to the focused element's
  `DocumentRange`, and treating HTML non-breaking space `U+00A0` as equivalent to
  `U+0020` while ignoring zero-width DOM fillers `U+200B`–`U+200D`, `U+FEFF`), Tiro
  diffs the verified span against the polished sentence into minimal edit hunks.
  When only punctuation or casing tweaks differ within a single-line BMP span at
  the caret, Tiro patches just those hunks right-to-left via batched
  collapsed-caret keystrokes (`Left`, `Backspace`, Unicode, `Right` — `via surgical`
  in the log, never painting a selection highlight or wiping the paragraph). When
  a shifted caret, zero-width DOM filler, or broad rewrite requires range
  selection, Tiro skips the unchanged common prefix so only the altered tail is
  selected (via `TextPattern` `Select()` guarded by reading the held selection
  back, or via `Shift+Left` on `EditContext` / WebView2 surfaces after confirming
  all modifier keys are released) and emits the replacement in a batched
  `SendInput` burst (`via retype`). Terminal PTY helper sinks
  (`xterm`) are excluded from rewrite.
  Because a surface may put a mark of its own after the dictated span — a period
  its own model streamed last — the text-pattern span is sought not only at the caret but
  shifted one and two characters in either direction. Every window tried is the
  dictated span's own length, so what moves is its position and never its size: a
  window shortened instead of slid cannot fit the dictated text once a mark has
  arrived behind it, and a surface in that shape is refused forever rather than
  rewritten. The comparison at each window is still character for
  character, so widening the search never widens what may be selected. A surface
  whose caret range arrives late is asked again, within a bounded wait, rather
  than being refused on the first answer. Every UIA query runs on a persistent
  MTA worker thread so COM apartments are never mixed across sessions and the UI
  thread never blocks. If a dictation finishes while `models\punctuation\` is
  still loading after startup, the polish worker waits up to 8 s for initialization
  before falling back to a closing period. Tiro never borrows the clipboard, in
  this route or any other.

Exactly one punctuation authority acts per session, decided when dictation
turns on: if the target supports a rewrite — the one-shot replace or the
guarded retype — the punctuation model owns the FINAL form, applied once at
stop; if it supports neither — or the capability cannot be established within
700 ms, since accessibility queries into a broken provider can hang — the speech
model's own punctuation stands as typed and no polish pass runs. That first
answer describes only what held focus in the instant the key went down, and
focus is often still travelling: a stop therefore asks the same question once
more after the microphone has closed, where waiting costs nobody anything, and
only a second refusal leaves a session without polish. Excluding an
application from polish is a decision Tiro has to be able to justify in the log
with the specific test that failed, not with a guess about the toolkit. In both modes the live text carries
exactly what the speech model dictated: nothing is stripped on the way in, so
a rewrite that later fails can never leave punctuation lost. The capability
check runs beside dictation, never before it — a stop waits for its verdict —
because a microphone kept waiting on accessibility loses the first words
spoken. A whole-value write counts as applied only when the text model reports
the new value back; a provider that accepts the write and never shows it
(measured in the wild, in an Electron chat input) is treated as a refusal. The
mode chosen is logged for every session.

In speech-model mode the session is a sentence: users stop dictation at logical
sentence ends, so Tiro owns that boundary. On a **user** stop only, and only
when the page itself reports the character in front of the caret to be a word
character, a closing period is written before the drain closes; forced stops
type nothing further. The page is asked rather than remembered: what Tiro last
queued describes its own queue, not the document, and a draft already closed
with a period was handed a second one when the decision came from memory
(measured live, in a Teams chat). The session's first letter is
capitalised whatever the speech model sent — in every mode, since one rewrite
confirms it rather than fights it — and when the decoder stream — which
runs on across sessions — finally closes the previous utterance with a "."
that arrives as the next session's first token, it is dropped: it duplicates a
mark Tiro has already written, and a new sentence never legitimately begins
with one. One space survives at each seam. On a supported target the closing
period is the rewrite's own work; if that rewrite is nonetheless refused, the
period is typed at the caret instead — after the same question to the page, so a
sentence the surface had already closed is not closed twice. Every user stop
ends as one sentence, whichever writer the application honours.

A user stop finishes the sentence all the way down to the decoder: the
microphone closes immediately, everything already captured keeps flowing,
the stream is then fed half a second of silence so the endpointer fires and
held-back final words are completed into the document, and only then does the
closing period go in. The decoder stream is retired at that point — every
dictation session begins on a clean recogniser, so no mark, space, or drift
from a previous sentence can leak into the next. Seam spacing asks the focused surface first (clamped to the focused element's
own range and ignoring placeholder labels, `U+00A0`, line breaks, and zero-width
fillers), so dictating into a freshly cleared chat box after sending a message
or onto a new line never inserts a leading space; remembered session tail is
used only when the surface exposes no readable text at all (Scintilla, terminal
sinks). Before any
keystroke goes out, Tiro waits for the hotkey's modifier keys to be released:
a tail typed while Ctrl or Alt is still logically held would be reinterpreted
as a shortcut and silently lost.

Failure is always safe: if the model is not ready, the output is empty, the
target is no longer foreground, the target does not support the one-shot
replace, or the rewrite is interrupted, the raw text
stands and the reason is logged. Forced stops never polish.

### 6.8 Packaging

`Tiro.exe` is a single static binary: `/MT` C runtime, ONNX Runtime
(`onnxruntime.lib` only) and the audio stack all linked in. No DLLs, no
redistributable runtime, no installer. A release build is checked with
`dumpbin /dependents` and must import only Windows system libraries.

The application is unsigned by design; SmartScreen warns on a downloaded copy
and `README.txt` explains the "More info → Run anyway" path.

Models live in `models\` beside the executable and are read in place — nothing is
extracted, copied or cached. A model folder is added by copying it, removed by
deleting it. `dist\models.sha256` pins the SHA-256 of every shipped model file;
the release script refuses to package a model that no longer matches it, and the
manifest travels inside the zip as `SHA256SUMS.txt`.

**Release artifact** (`make_release.bat <version>`, run only from a clean,
committed tree):

```
Tiro\
  Tiro.exe
  README.txt
  LICENSE.txt
  NOTICE.txt
  SECURITY.md
  models\nemotron-speech-streaming-en-0.6b\   (manifest, eight model files, SHA256SUMS.txt, LICENSE.txt, NOTICE.txt)
```

The script refuses a dirty tree, creates the `v<version>` tag if absent, checks
the model files against `dist\models.sha256`, stages that folder, writes
`build\Tiro-<version>-win64.zip`, re-opens the archive to verify the entry list
and that the packaged exe hashes equal to the built one, and writes a SHA-256
beside the zip. Upload is manual. Development builds produce no zip.

**Licence obligations.** Nemotron is distributed under the NVIDIA Open Model
License: recipients must receive the agreement and a notice containing the
sentence "Licensed by NVIDIA Corporation under the NVIDIA Open Model License",
and NVIDIA marks may be used only to describe the model's origin. The int4
ONNX export carries Microsoft's MIT licence; ONNX Runtime is MIT; the
punctuation model is Apache-2.0.
The zip carries `LICENSE.txt`, `NOTICE.txt` and per-model licence files for
exactly this reason.

---

## 7. BDD scenarios

Each feature names the requirements it covers. The fixture
`test/fixtures/punct_selftest.wav` is the reference audio for the self-test
scenarios.

### Feature: Startup and load
*FR-2.3, §3.1, FR-9.2*

```gherkin
Scenario: Engine ready after startup
  Given a valid model in models\nemotron-speech-streaming-en-0.6b
  When the application starts
  Then the tray icon shows the pale loading arc with tooltip "Tiro - starting"
  And the log records "engine ready in <n> ms (threads=1)"
  And the tray icon becomes the red glow with tooltip "Tiro - off"

Scenario: No usable model at startup
  Given models\ contains no folder with a complete manifest
  When the application starts
  Then the notification reads "Transcription engine failed to load. See the log file."
  And the tray icon stays on the pale loading arc
  And the microphone and model submenus are greyed out
  And Exit still works
```

### Feature: Toggle dictation
*FR-5*

```gherkin
Scenario: Turn on with a focused document
  Given a text editor has focus
  When the user presses the hotkey
  Then capture opens at 16 kHz mono and the log records "dictation on: capture open at 16 kHz mono"
  And the tray icon turns green with tooltip "Tiro - listening"
  And the eyeball pop-up appears

Scenario: Turn on from the tray with focus elsewhere
  Given the taskbar has focus
  When the user left-clicks the tray icon
  Then the last real application window becomes the target
  And focus is returned to it, or the failure to do so is logged
  And dictation is On

Scenario: Toggle during loading is ignored
  Given the icon still shows the pale loading arc
  When the user presses the hotkey
  Then the log records "toggle ignored while loading"
  And the state does not change

Scenario: The click that ended dictation does not restart it
  Given dictation stopped because the target lost focus
  When that same click reaches the tray icon within 500 ms
  Then the log records "toggle ignored: it is the click that just ended dictation"

Scenario: The startup preload never discards audio a session already queued
  Given the engine is running and a session has audio waiting to be decoded
  When the preload timer asks for the engine to start 1.2 s after launch
  Then the request changes nothing
  And the queued audio is decoded, so the sentence's first words are transcribed
```

### Feature: Stop and drain
*FR-9.3, FR-9.4*

```gherkin
Scenario: A user stop types the last words
  Given dictation is On and the user has just finished a sentence
  When the user presses the hotkey to stop
  Then capture closes immediately
  And the decoder finishes the already-captured audio, for at most 2 s
  And the log records "drain: tail released after user stop"

Scenario: The drain hits its deadline
  Given decoding is too slow to finish within 2 s
  When the user stops
  Then the log records "drain: deadline passed, the rest of the backlog is dropped"
  And the state is Off

Scenario: A forced stop discards the tail
  Given dictation is On
  When the target window loses focus
  Then the injector queue is cleared and pending audio dropped
  And capture closes and the state is Off
  And the notification names the window that took focus
```

### Feature: Focus guard
*FR-4.1, FR-4.4, FR-4.5, FR-4.8*

```gherkin
Scenario: Typing follows the user away
  Given dictation is On with a text editor as the target
  When the user clicks a browser window
  Then dictation stops and the browser receives no text
  And the notification reads "Dictation stopped: "<title>" lost focus."

Scenario: Clicking the tray to start does not stop dictation
  Given dictation is Off and the user clicks the tray icon
  When focus settles on the target
  Then dictation stays On and the next words reach the target

Scenario: The desktop ends dictation
  Given dictation is On
  When the user clicks the desktop
  Then dictation stops with the focus-lost notification

Scenario: No target at all
  Given no application window has held focus since login
  When the user turns dictation on
  Then capture closes again immediately
  And the notification reads "No window to type into. ..."
```

### Feature: Text injection
*FR-4.6, FR-4.7*

```gherkin
Scenario: Words appear while speaking
  Given dictation is On and the caret is in a text field
  When the user says "the quick brown fox"
  Then the words appear progressively, not all at the pause
  And they match the model output verbatim

Scenario: Non-ASCII text
  Given the model emits a non-Latin word
  When it is injected
  Then it arrives intact as Unicode, with no keyboard-layout dependency

Scenario: Segment spacing
  Given a segment ending in a letter has been typed
  When the next segment starts with a letter
  Then exactly one space separates them
  And no trailing space is added at the end of the session

Scenario: A new session is never glued to the text already in the document
  Given the document ends with a full stop and Tiro has no memory of typing it
    (a restarted Tiro, or text the user typed by hand)
  When the user dictates the next sentence into the same document
  Then one space separates the full stop from the new sentence's first word
  And a document that is empty receives no leading space
  And the same session that follows one in the same window keeps its single space
```

### Feature: Microphone selection
*FR-1.3, FR-1.4, FR-1.6*

```gherkin
Scenario: Choosing a microphone while off
  Given dictation is Off
  When the user picks a device
  Then the id is stored and the log records "microphone selected: <name>"
  And the next turn-on opens that device

Scenario: Switching while listening
  Given dictation is On
  When the user picks another device
  Then capture reopens on it without stopping dictation
  And if it will not open, the previous device is restored and the reason notified

Scenario: The stored device disappeared
  Given the stored endpoint no longer exists
  When the user turns dictation on
  Then the log records "saved microphone not found: falling back to the system default"
  And capture opens on the default device
```

### Feature: Device loss
*FR-1.7, FR-2.8*

```gherkin
Scenario: Microphone unplugged while listening
  Given dictation is On
  When the capture endpoint is invalidated
  Then the engine stops and capture closes
  And the notification reads "The microphone used for transcription was lost. Dictation stopped."
  And the icon returns to the red glow

Scenario: Dictation works again afterwards
  Given the engine stopped after a device loss
  When the user turns dictation on again
  Then the engine restarts and dictation transcribes normally
```

### Feature: Model selection
*FR-2.1, FR-2.8, FR-2.9*

```gherkin
Scenario: Switching models
  Given two valid model folders
  When the user selects the other one
  Then dictation stops if it was on and the recogniser is unloaded
  And the log records "model selected: <name> (loads at the next dictation start)"

Scenario: The new model loads at the next turn-on
  Given a model was just selected
  When the user turns dictation on
  Then the engine starts with that model
  And a fresh "engine ready in <n> ms" appears in the log

Scenario: Manifest missing required file names
  Given a model.json without "tokens"
  When the engine loads it
  Then the log records "model manifest is missing required file names"
  And the failure surfaces as "Transcription engine failed to load."
```

### Feature: Hotkey dialog
*§3.5*

```gherkin
Scenario: Accepting a valid combination
  Given the dialog is open
  When the user presses Ctrl+Shift+F9 and clicks OK
  Then the combination is registered and stored
  And the log records "hotkey changed to Ctrl+Shift+F9"

Scenario: Refusing a bare key
  When the user presses F9 alone and clicks OK
  Then the dialog stays open with "A shortcut needs at least one modifier."

Scenario: Refusing a combination another program owns
  Given another application owns Ctrl+Alt+T
  When the user captures Ctrl+Alt+T and clicks OK
  Then the dialog stays open with "That shortcut is already in use."
  And the previous hotkey stays active

Scenario: Clearing and cancelling
  When the user clicks Clear
  Then no hotkey is registered and the tray left-click still toggles
  When the user instead presses Esc
  Then nothing is written and the previous hotkey stays registered
```

### Feature: Tray icon states
*§3.1*

```gherkin
Scenario: Three visually distinct states
  Then Loading shows pale arcs around the collar
  And Off shows a red band on the lower rim with a dark lens
  And On shows a green band on the lower rim with a lit lens
  And each remains legible at 16x16

Scenario: Explorer restarts
  Given the shell restarted
  When the TaskbarCreated message arrives
  Then the icon is re-added in its current state
  And the hotkey is registered again
```

### Feature: Notifications
*FR-6*

```gherkin
Scenario: A message replaces the eyeball
  Given the eyeball is visible while dictation is On
  When an error notification is shown
  Then the eyeball disappears and the opaque panel takes its place

Scenario: Messages expire on their own
  When a notification is shown
  Then it disappears after five seconds without interaction
  And its text is in the log at INFO

Scenario: No notification for ordinary success
  When dictation turns on and stays healthy
  Then no text panel appears
  And only the eyeball confirms that the microphone is heard

Scenario: Quiet, DC-biased, or pop-prone microphones still drive the eyeball
  Given dictation is On with a low-gain microphone, a constant DC offset, or an initial turn-on pop
  When the user speaks at an intelligible level
  Then the eyeball lens animates across its travel and stays visible past five seconds while speech continues
  And it stays visible through any length of silence, because only the end of dictation hides it
```

### Feature: The eyeball is the session indicator and the stop button
*§3.2, FR-5.3, FR-5.7, §6.6*

```gherkin
Scenario: The eye is up for the whole session
  Given dictation is On
  And the microphone is quiet for a minute
  When the user looks at the screen
  Then the eyeball is still visible
  And it disappears only when dictation ends

Scenario: The eye ends dictation without taking the caret
  Given dictation is On and the caret is in a document
  When the user clicks the eyeball
  Then dictation stops with the same drain and polish as the hotkey
  And the log records "eyeball clicked: dictation off"
  And the eyeball disappears
  And the document still holds the focus and the caret

Scenario: The transparent corners are not part of the eye
  Given dictation is On and the eyeball is visible
  When the user clicks a corner of the eyeball's square, outside the badge
  Then the click goes to the window underneath
  And dictation stays On

Scenario: A message hands the eye back
  Given dictation is On and the eyeball is visible
  When an error notification is shown and then expires
  Then the eyeball is visible again

Scenario: Clicking where the eye would be starts nothing
  Given dictation is Off
  When the user clicks the region the eyeball covers while On
  Then dictation stays Off
```

### Feature: Self-test and diagnostics
*FR-11*

```gherkin
Scenario: Replaying the fixture without a microphone
  Given no capture device is available
  When the application runs with --debug --selftest and the fixture
  Then nothing is printed to the console and the process exits 0
  And the log records "selftest: <n> s of audio"
  And the log records "selftest final: Hello there. Who are you? I like tea but not coffee"

Scenario: A diagnostic switch without --debug
  When the application starts with --about and without --debug
  Then the log records "diagnostic switch ignored (needs --debug): --about"
  And the application starts normally

Scenario: The eyeball contract is checked without a human
  When the application runs with --debug --eyeball-demo
  Then it logs "eyeball-demo: PASS" and exits 0
  And a failed check is named in the log instead: "eyeball-demo: FAIL <letters>"
```

### Feature: Single instance and restart
*FR-8.1, FR-8.2, FR-8.4*

```gherkin
Scenario: Second launch is refused quietly
  Given Tiro is already running
  When the user launches it again
  Then the second process exits 0 with no window or notification
  And the running instance logs "second instance was refused: already running"

Scenario: Debug mode runs alongside
  When the user launches with --debug while a tray copy runs
  Then both run and the log records "debug mode: running alongside the live instance"

Scenario: Restart hand-off
  When the user chooses Restart
  Then a new process waits for the old one to exit and then starts
  And the tray icon reappears with the same settings
```

### Feature: Startup registration
*FR-8.3*

```gherkin
Scenario: Enabling at startup
  When the user ticks "Enable at Startup"
  Then %APPDATA%\...\Startup\Tiro.lnk is created pointing at the executable
  And its working directory is the executable's folder
  And the menu item shows a check while that file exists

Scenario: Disabling at startup
  When the user unticks it
  Then the shortcut is deleted and the log records "startup: shortcut removed - <path>"
```

### Feature: Punctuation
*FR-6, FR-7, §6.7*

```gherkin
Scenario: Off by default
  Given a fresh install
  When the user dictates a sentence
  Then the model's own punctuation is typed and nothing is rewritten

Scenario: Switching punctuation mode applies on the next dictation
  Given "Built-in (Punctuation Model Off)" is checked under Punctuation
  When the user chooses "Auto-Correct After Dictating" or "Auto-Correct While Dictating"
  Then the choice is stored in HKCU\Software\Tiro and models\punctuation begins loading if not yet loaded
  And any dictation currently in progress finishes under its original mode
  And the next dictation session uses the newly selected punctuation mode without restarting Tiro

Scenario: The submenu offers exactly three mutually exclusive choices
  When the user opens Punctuation in the tray menu
  Then the items read "Built-in (Punctuation Model Off)", "Auto-Correct After Dictating"
    and "Auto-Correct While Dictating"
  And exactly one of them carries the check mark
  And the checked item reflects HKCU\Software\Tiro\Polish and PolishStyle

Scenario: Auto-Correct While Dictating streams strictly forward in any application
  Given "Auto-Correct While Dictating" is selected and ready
  When the user dictates a multi-clause sentence and stops with the hotkey
  Then words stream forward roughly four words behind the voice with commas and capitals already in place
  And no selection highlight, Backspace, or backward cursor movement ever occurs
  And the final words flush at stop with a closing sentence mark even in applications with no UIA text model

Scenario: Model absent
  Given Polish is enabled but models\punctuation is missing
  When the application starts or the user selects an Auto-Correct mode
  Then the notification names the missing folder and says to restore it beside Tiro.exe
  And dictation still works with raw model text

Scenario: The rewrite lands in one step
  Given punctuation is enabled and ready
  And the target exposes a classic edit or RichEdit control
  When the user stops dictating with the hotkey
  Then the dictated span is replaced in one act
  And no selection highlight is ever painted
  And the log records "polish: <a> chars -> <b> chars via replace-sel in <n> ms"

Scenario: Chromium rewrite leaves the caret ready for more dictation
  Given punctuation is enabled and ready
  And the target exposes a writable UIA value pattern
  When the user stops dictating with the hotkey
  Then the dictated span is replaced in one act
  And the caret sits immediately after the last polished character
  And the user can continue dictating from that point
  And the log records "polish: <a> chars -> <b> chars via uia-value in <n> ms"

Scenario: An unsupported target keeps its text and gains its period
  Given punctuation is enabled and ready
  And the target exposes neither a classic edit control nor a writable UIA value pattern
  When the user stops dictating with the hotkey
  Then the dictated text remains exactly as injected apart from the closing period
  And the log records "polish mode: speech-model punctuation (target supports no rewrite route)"

Scenario: An application that refuses every programmatic replace is still polished
  Given Polish is enabled
  And the target refuses EM_REPLACESEL and ignores a UIA value write
  When the session ends and the punctuation model returns a corrected sentence
  Then Tiro selects or surgically patches in place the span this session typed
  And the read-back confirms the corrected sentence is the text now on screen
  And no clipboard was touched and no other text in the field changed
  And the log names the route: "via surgical" or "via retype"

Scenario: EditContext and rich contenteditable surfaces polish across repeated sessions
  Given Polish is enabled without a screen reader running
  And the target is a Chromium EditContext surface (VS Code editor or chat input) or a WebView2 contenteditable composer (Microsoft Teams)
  When the user dictates multiple turns in the same running Tiro process
  Then whole-value SetValue is skipped without stalling or flattening rich content
  And HTML non-breaking spaces and zero-width fillers match the dictated span cleanly
  And each turn is polished via guarded patch or retype with no duplicate spaces or periods
  And sending a chat message leaves the next turn's empty input free of any leading space

Scenario: The surface added a mark behind the dictated span
  Given Polish is enabled and the target accepts no programmatic replace
  And the target's own punctuation added a character after the text this session typed
  When the rewrite looks for the span behind the caret
  Then the span is sought at the caret and shifted one and two characters in either direction
  And every window tried is the dictated span's own length
  And a window whose text matches character for character is selected and retyped
  And the read-back confirms the corrected sentence is the text now on screen
  And the log names the route: "via surgical" or "via retype"

Scenario: A moved caret stops the retype before it can delete anything
  Given Polish is enabled and the target accepts no programmatic replace
  And the caret has moved, or the text behind it is not what this session typed
  When the rewrite is attempted
  Then nothing is selected and nothing is deleted
  And the text stays exactly as dictated
  And the log names the test that failed (retype:span-mismatch, retype:select-refused,
    retype:selection-not-held or retype:no-selection)

Scenario: A supported target silences nothing and rewrites once
  Given punctuation is enabled and ready
  And the target supports the one-shot rewrite
  When the user dictates and the speech model supplies punctuation inline
  Then the injected text carries those marks exactly as supplied
  And the log records "polish mode: punctuation model (target supports a rewrite)"
  When the user stops dictating with the hotkey
  Then the text is rewritten once by the punctuation model

Scenario: A provider that swallows the write falls back honestly
  Given punctuation is enabled and ready
  And the target exposes a writable UIA value pattern that never applies writes
  When the user stops dictating with the hotkey
  Then the log records "polish: uia-value write was accepted but never appeared; treating as refusal"
  And the dictated text keeps the punctuation as injected
  And a closing period is typed at the caret
  And the log records "polish fallback: closing period typed instead"

Scenario: An unsupported target keeps speech-model punctuation
  Given punctuation is enabled and ready
  And the target does not support the one-shot rewrite or the check times out
  When the user dictates and the speech model supplies punctuation inline
  Then the injected text carries those marks exactly as supplied
  And the log records "polish mode: speech-model punctuation (target supports no rewrite route)"
  When the user stops dictating with the hotkey
  Then no polish pass runs

Scenario: A speech-mode session ends as a sentence
  Given punctuation is enabled and ready
  And the target does not support the one-shot rewrite
  When the user dictates a sentence and stops with the hotkey
  Then the session's first letter appears capitalised
  And the sentence ends with a period

Scenario: A sentence the application already closed is not closed twice
  Given punctuation is enabled and the target supports no rewrite route
  And the text in front of the caret already ends with a period
  When the user stops dictation
  Then no closing period is typed
  And no second full stop appears in the document

Scenario: A refusal of polish is asked a second time once the microphone is closed
  Given punctuation is enabled
  And the target answers "no rewrite route" while focus is still moving
  And the same target answers that a rewrite exists once dictation has stopped
  When the user stops dictation
  Then the polish pass runs
  And the log records "polish mode: punctuation model (capability re-checked once the mic closed)"

Scenario: The read-back follows the caret, not the window's chrome
  Given the suite reads the target back after a session
  And the application's ribbon carries a writable field of its own
  Then the read comes from the focused document and not from that field
  And text that is a URL is never accepted as the dictated text
  And the log records "session end: closing period added"
  When the user dictates another sentence in the same document and stops
  Then the seam carries one space and no duplicated period
  And a forced stop adds neither period nor space

Scenario: A successful rewrite is the closing writer
  Given punctuation is enabled and the target accepts the one-shot rewrite
  When the user stops dictating with the hotkey
  Then the rewrite supplies the final punctuation
  And no closing period is typed on top of it
  And the log records "polish: <a> chars -> <b> chars via uia-value" with no fallback line
```

### Feature: Capability boundaries
*§2.2, FR-1.5, §6.8*

```gherkin
Scenario: No network
  Given the application is running
  When it transcribes and types
  Then the process makes no outbound connection

Scenario: The default device changes while listening
  Given dictation is On using the system default microphone
  When a headset is plugged in and Windows changes the default
  Then the running capture is unaffected for this session
  And the change applies from the next turn-on

Scenario: Only system libraries are imported
  Given a release build
  When dumpbin /dependents is run
  Then every imported module is a Windows system library
```

### Feature: Logging and privacy
*FR-10*

```gherkin
Scenario: Words stay out of the log by default
  Given LogText is 0
  When the user dictates "quarterly numbers are confidential"
  Then the log records "inject: <n> chars"
  And those words appear nowhere in app.log

Scenario: Rotation at startup
  Given app.log is 2 MB or larger
  When the application starts
  Then app.log becomes app.log.old and a new app.log begins
  And a running session never rotates its own log
```

### Feature: Slow hardware
*FR-9.5*

```gherkin
Scenario: Inference falls behind
  Given the CPU cannot decode in real time
  When the queue reaches 20 s
  Then the oldest second is discarded on each further push
  And the log records "audio: inference behind, shed <n> s of oldest audio in total"
  And dictation stays On instead of dropping out
```

### Feature: Cross-application regression suite
*FR-4, FR-9, FR-11, §6.7*

The five applications the owner uses daily, run as one automated pass. Nothing here needs a
human to type: a synthetic voice supplies the audio, the harness brings each window forward,
and the suite reads the result back. `tests\run-app-suite.ps1` is the runner;
`tests\make-voice.ps1` generates the fixture.

```gherkin
Scenario: Baseline dictation in every daily application
  Given MS Word, Teams, Outlook on the web in Edge, Notepad++ and VS Code are open
  And the caret is inside a text area in each one
  When the suite runs the basic pass with polish off
  Then each application receives the spoken sentence as typed, with no polish
  And each application is recorded PASS or FAIL on its own
  And the suite exits non-zero if any basic run did not pass

Scenario: A glued sentence fails the run
  Given the suite reads the target back after a session
  When the sentence the session typed sits in the document with no separator in front of it
  Then the run is reported FAIL_SEAM rather than PASS
  And the read-back text stays in the report, so the seam is visible

Scenario: The polish pass is an inventory, never a gate
  Given the same applications are open
  When the suite runs the polish pass
  Then a target that accepts the one-shot rewrite is recorded PASS
  And a target that refuses it is recorded FAIL, with the text left exactly as typed
  And the suite still exits 0

Scenario: A window that will not come forward is never typed into
  Given the target window does not hold the foreground
  When the suite cannot bring it forward
  Then nothing is typed
  And the run is recorded FAIL_NOFOCUS
  And the log records "suite: FAIL could not bring the target forward; nothing was typed"

Scenario: The judged text is what the application shows
  Given the run has stopped dictation and the rewrite has had its time
  When the suite reads the target back
  Then it compares words, not bytes, against the spoken sentence
  And an application whose text accessibility cannot see is recorded PASS_DELIVERED
  And the log line carries the transcript it judged

Scenario: A run without a named target is refused
  Given the suite starts without --target
  When the harness would otherwise type into whatever holds focus
  Then it types nothing
  And the run is recorded FAIL_NO_TARGET

Scenario: A synthetic voice drives the run
  Given tests\make-voice.ps1 wrote the 16 kHz mono fixture
  When the suite runs
  Then the audio is fed through the same queue the microphone fills
  And endpointing, injection and the stop path are exercised exactly as live
```

---

## 8. Verification map

| Requirement | Evidence |
|---|---|
| FR-1 capture | 16 kHz mono logged at turn-on; self-test uses the same stream |
| FR-2 engine | `engine ready in <n> ms`; self-test transcript |
| FR-3 topology | `core map:` and `core pinning:` lines |
| FR-4 injection | live dictation; `--rewrite-demo` for the one-shot rewrite |
| FR-5 state machine | tray icon states and state-change log lines; `--eyeball-demo` for the eye's lifetime and its stop click |
| FR-6 notifications | `--debug --notify`; `--eyeball-demo` for the message/eye hand-over; the message table above |
| FR-7 configuration | registry inspection; hotkey dialog behaviour |
| FR-8 lifecycle | second launch; `--debug` alongside; Restart |
| FR-9 robustness | self-test; drain log lines; shed warnings |
| FR-10 logging | `app.log` with `LogText` 0 and 1 |
| FR-11 diagnostics | the switch table; `--selftest` transcript |
| Cross-application baseline | `tests\run-app-suite.ps1` basic pass, per application |
| Polish inventory | `tests\run-app-suite.ps1` polish pass, recorded per application |

**Release gate:** clean build; the About/stamp hash equals
`git rev-parse --short HEAD`; `--debug --selftest` on the fixture produces the
reference transcript from that same hash; the packaged zip contains the
executable, four documents and the model folder with its licence files.

---

## 9. Glossary

- **Session** — one On period, from turn-on to stop.
- **Segment** — speech closed by 2.4 s of silence or 20 s of continuous audio;
  log bookkeeping only, never a decoder reset.
- **Drain** — the ≤2 s after a user stop during which the decoder finishes audio
  that was already captured.
- **Polish** — the punctuation rewrite in §6.7.
- **Target** — the window that receives injected text.
- **Shell surface** — taskbar, tray overflow, start menu, Tiro's own windows; not
  a target, and ignored when judging whether focus left.
