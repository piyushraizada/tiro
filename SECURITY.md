# Tiro — security statement for IT review

Tiro is a local, offline speech-to-text (dictation) utility for Windows. All
transcription runs in-process with ONNX Runtime; **the application opens no
network connections at all**. This document lists every sensitive API surface
so an EDR/AV exception can be granted on facts, and states which third-party
components are embedded and in which version.

Publisher: Piyush Raizada · License: see NOTICE.txt

## Runtime behaviour (what the binary does with sensitive APIs)

| Behaviour | API | When | Notes |
|---|---|---|---|
| Microphone capture | WASAPI `IAudioCaptureClient`, 16 kHz mono | **Only while dictation is on** (user hotkey). Capture is released when off. | No other audio device access. No recording unless explicitly enabled by registry (see Debug recorder). |
| Typing into the focused window | `SendInput` (batched Unicode keystrokes, plus collapsed-caret `Left`/`Backspace`/`Right` surgical patch keys or `Shift+Left` suffix selection in Auto-Correct After Dictating mode) | Only while the user dictates, when the drained tail is typed at stop, or during the guarded Auto-Correct After Dictating pass; input goes only to the window the user clicked into. | The target is pinned when dictation turns on and Tiro checks it is still the foreground window before typing **each segment** and before any polish edit; in Auto-Correct While Dictating mode words are punctuated in memory before typing so only forward Unicode keystrokes are sent. Windows' own UIPI blocks injection into elevated windows — Tiro cannot type into an admin window. |
| Reading Ctrl/Alt/Shift/Win state | `GetAsyncKeyState` | Momentarily, before typing text that follows a hotkey press or before a guarded `Shift+Left` span selection | Modifier state only — never characters, no key history, nothing while idle. It exists so text or selection keys sent just after Ctrl+Alt+Space are not reinterpreted as shortcuts. |
| Reading and updating the document | `EM_GETSEL` / `EM_GETTEXTRANGE` / `EM_EXSETSEL` / `EM_REPLACESEL` (classic EDIT, RichEdit) and UI Automation `TextPattern` / `ValuePattern` | Only during the punctuation rewrite, on the window the user has just dictated into | The rewrite **reads the span back** before replacing it and aborts unless it matches the text Tiro typed. Nothing is sent anywhere. |
| Deciding the separator at the start of a session | UI Automation `TextPattern` / `ValuePattern` on the focused element, falling back to classic `EM_GETSEL` / `EM_GETTEXTRANGE` | Once per session start (and at session stop for the closing-period check), on the window being dictated into | Bounded read of the focused field to check whether a non-space character immediately precedes the caret. Used only to decide whether a space or closing period is needed; never logged, and never stored beyond the session tail character. |
| Clipboard | none, except the About dialog | About dialog → **Copy details** button, on explicit user click | That button writes diagnostic text and replaces whatever the clipboard held, exactly like any app's Copy button. Tiro never *reads* the clipboard, and the dictation and rewrite paths never touch it. |
| Global hotkey | `RegisterHotKey` (default Ctrl+Alt+Space) | Always (single toggle key). | Standard shortcut API; no keyboard hooks. |
| Status overlay window (the eye) | Layered, topmost, non-activating, per-pixel alpha (`WS_EX_LAYERED \| WS_EX_NOACTIVATE`), with `WM_NCHITTEST` restricting hit-testing to the drawn badge | Only while dictation is on; can be permanently disabled via tray menu ("Disable Eyeball Animation"). | Draws an animation reflecting microphone loudness and doubles as a stop button: a click on the badge ends dictation without taking focus or the caret from the document, and only the drawn circle answers a click — the transparent corners of its square fall through to whatever is underneath. No screen content is read or captured — the window is output-only. |
| Message popups | Non-activating, click-through popup (`WS_EX_NOACTIVATE \| WS_EX_TRANSPARENT`) | Transient, on errors/instructions | Auto-dismiss after 5 s. No hooks, no swallowed clicks. |
| Settings | Registry `HKCU\Software\Tiro` | On change / on use | Per-user only. No HKLM writes at all — the sole other registry touch is a read of the user's own theme key. Every numeric setting is range-checked before use. |
| Model files | `CreateFileW` on `models\` beside the executable, read-only | At engine load | Nothing is written, copied or cached. Expected SHA-256 values ship inside each model folder as `SHA256SUMS.txt` and are enforced by the release script. |
| Autostart (opt-in) | `%APPDATA%\Microsoft\Windows\Start Menu\Programs\Startup\Tiro.lnk` | Only when the user checks "Enable at Startup" in the tray menu (unchecked removes it) | A plain shell shortcut to Tiro.exe created via IShellLink COM. No registry Run key, no scripts, no scheduled task, no service. Same user scope; removable by the user or by unchecking the menu item. |
| Files written | Log `AppData\Local\Tiro\logs\app.log` | Continuous (log) | No document, clipboard or file-system scanning. Both models are read from `models\` beside `Tiro.exe`, read-only. A message longer than the log line buffer is truncated, never a crash. |

## What Tiro does NOT do

- No network I/O of any kind (no sockets, no HTTP, no telemetry, no update
  check). The release binary imports **no networking library at all** — verified
  with `dumpbin /dependents`. Updates are manual: download a new release.
- No keyboard/mouse hooks (`SetWindowsHookEx` is not used anywhere in the
  binary). *Removed in the 2026-11-26 security pass; earlier builds had a
  short-lived low-level keyboard hook used solely to let Escape close an
  error popup.*
- No keystroke or clipboard **capture**. Tiro is an output device: it types, it
  never records what the user types.
- No code injection, no remote threads, no DLL loading from user-writable
  paths. The executable is self-contained (statically linked, zero side-loaded
  DLLs) and loads only Windows system DLLs; the one runtime `LoadLibrary` call
  is pinned to System32.
- No persistence beyond its `HKCU` key (opt-in autostart aside).
- No screenshot or screen reading.

## Debug recorder and diagnostic switches (off by default)

`HKCU\Software\Tiro\RecordWav` (DWORD) must be explicitly set to `1` to write
microphone WAVs for development diagnostics. **Release builds default to off**
and the key is absent on end-user machines. `LogText` (default `0`) additionally
writes the dictated words to the log.

The diagnostic switches (`--about`, `--hotkey`, `--notify`, `--startup-toggle`,
`--restart`, `--selftest <wav>`, `--live <wav>`, `--polish-file`,
`--polish-tokens`, `--rewrite-demo`, `--uia-rewrite`, `--eyeball-demo`,
`--probe-focus`,
`--target <title>`, `--stop`, `--focus`, `--expect <text>`, `--result <file>`,
`--mode <name>`) are
**inert unless `--debug` is also on the command line**, and they grant no
privilege: they read and write only the file paths they are given. Two of them
type: `--rewrite-demo` types into a window it creates itself, and
`--uia-rewrite` types only into a window whose title contains
`TIRO-UIA-TARGET`, after verifying that the process owns the foreground — a
normal launch of `Tiro.exe` never sets `--debug` and has neither switch.

`--live` with any of `--stop`, `--focus`, `--expect` or `--result` is the
cross-application suite, and it types into a real application window: it
**refuses to run without `--target`**, brings that window forward only after
asking Windows, types nothing if the window does not take the foreground, and
writes a single-line verdict to the `--result` path. It still needs `--debug`.

## Build hardening

The release binary is built with Control Flow Guard (`/guard:cf` — every indirect
call is validated against a bitmap), ASLR with high entropy (`/DYNAMICBASE`,
`/HIGHENTROPYVA`), NX (`/NXCOMPAT`) and stack cookies (`/GS`). Its embedded
manifest requests `asInvoker`: launching it never prompts for elevation and it
holds no administrator rights.

## Integrity

- The executable is **unsigned by design**. There is therefore **no
  publisher-based exception to offer** — the correct rule is a file-path or
  SHA-256 exception for `Tiro.exe`.
- Every release publishes a SHA-256 for the zip beside the download, and the
  release script re-hashes the packaged exe against the build output before the
  zip is written.
- The speech model is pinned: `SHA256SUMS.txt` in `models\nemotron-0.6b-en\`
  lists the SHA-256 of every model file, the release script refuses to package a
  model that has changed without a deliberate manifest update, and anyone can
  re-check it with `certutil -hashfile encoder.int8.onnx SHA256`.
- The punctuation model is pinned the same way: `SHA256SUMS.txt` in
  `models\punctuation\` covers all five files, and the same gate stops the
  release if any of them changed.

## Embedded third-party components (statically linked; no DLLs shipped)

| Component | Version | Licence |
|---|---|---|
| sherpa-onnx (speech recognition engine) | 2.0.3 | Apache-2.0 |
| ONNX Runtime (inference) | 1.28.2 runtime, C API level 20 (as shipped inside the sherpa-onnx static package) | MIT |
| NVIDIA Nemotron streaming ASR model (`nemotron-speech-streaming-en-0.6b`) | 560 ms int8 ONNX export | NVIDIA Open Model License |
| Horizon-Labs `punctuation-restoration-small` model | current (int8 ONNX) | Apache-2.0 (fine-tune of mmBERT-base, MIT) |
| Microsoft Visual C++ runtime (/MT) | VS 2022+ toolset | VS redistributable licence terms |

Full licence texts ship in `LICENSE.txt` and `NOTICE.txt`. Because everything
is statically linked there are no third-party DLL files on disk; the version
numbers above are the authoritative inventory (our SBOM). When an upstream
security fix lands, we rebase and publish a new release — the release notes
of each version record the component versions it carries.

## If your scanner flags Tiro

Dictation software legitimately combines microphone capture and keystroke
injection, which overlaps with generic spyware heuristics. The behavioural
facts above are intended to support an allow-list decision. Two calls may draw
attention and both are benign: `SendInput` (Tiro types into the window the user
chose — it cannot read the keyboard) and `GetAsyncKeyState` on the four modifier
keys only (used so typed text is not interpreted as a shortcut). Recommended
exception scope: a **file-path or SHA-256 rule** for `Tiro.exe`; no network
exception is needed because it never uses the network.

Releases are published with SHA-256 checksums next to the download; verify
the checksum of the binary your scanner flagged against the release page
before investigating further.
