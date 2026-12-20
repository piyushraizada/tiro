# Changelog

## 1.5.1

* **Auto-Correct After Dictating now works in Notepad++ and other Scintilla
  editors.** The rewrite check that runs when you stop dictating silently
  gave up on these editors and left the speech model's punctuation as
  typed, so the punctuation model never got a chance to fix it. It now
  recognises them, waits for the final characters to land, and reads the
  text back correctly. The three punctuation modes (Off, After Dictating
  and While Dictating) are covered by an automated test that runs the
  speech fixture into a fresh, unsaved Notepad++ document for each.

## 1.5.0

* **The speech engine is now the same model GitHub Copilot uses.** Tiro runs the
  Nemotron streaming model directly through ONNX Runtime (int4), with no
  sherpa-onnx layer in between. The recognition itself is unchanged in
  character - streaming, English, on-device - but the download grows from
  about 675 MB to about 960 MB because this export is larger. Nothing is
  installed and no administrator rights are needed, exactly as before.
* **Punctuation comes from the speech model itself.** The new engine decides
  its own commas, question marks and capitals, so Built-in mode now gives
  punctuated text. The Auto-Correct modes no longer throw those marks away
  and re-guess them: they keep the model's punctuation where it exists and
  only fill the gaps.

## 1.4.1

* **The listening eye reacts more calmly.** Its glow used to jump to every
  syllable and settle back almost as fast, which read as dancing rather than
  listening. Both the rise and the fall are now 25% slower, so it moves with
  your voice instead of chasing it - quieter passages look quiet, and a normal
  speaking voice no longer makes it flicker. Nothing else about it changed: it
  still appears when you start dictating, still stays for the whole session, and
  clicking it still stops dictation.

## 1.4.0

* **Punctuation is built in now.** The two Auto-Correct modes no longer ask you
  to fetch anything: the punctuation model travels inside the download, so you
  pick a mode under **Punctuation** and it works from your next dictation. The
  smaller of the two published models was chosen for it - about 289 MB instead
  of 645 MB - which keeps the download near 675 MB instead of nearly doubling it.
* **It still costs nothing until you ask for it.** **Built-in (Punctuation Model
  Off)** stays the default, and the punctuation model is only loaded when you
  choose an Auto-Correct mode, so plain dictation runs exactly as before.
* **A missing folder now says what to restore.** If `models\punctuation` is ever
  deleted or an unzip stops early, the message names the folder and tells you to
  put it back beside `Tiro.exe` - it no longer points at a download.

## 1.3.0

* **The listening eye now stays up for the whole dictation.** It is the sign that
  Tiro is listening, not a passing pop-up: a pause, a think, or simply a quiet
  room no longer makes it fade away and come back. It appears when you start
  dictating and disappears the moment you stop.
* **Click the eye to stop dictating.** You no longer have to reach for the tray
  or the keyboard: click the eyeball and dictation ends. The last words you spoke
  are still typed, and your cursor never leaves the document you were writing in.
  The empty corner of the eye's frame still belongs to whatever is underneath it,
  so nothing else on screen loses a click.
* **A message still takes the eye's place, and then gives it back.** If an error
  or a hint appears while you are dictating, it holds the screen for five seconds
  as before, and the eye returns afterwards because dictation is still on.

## 1.2.0

* **Three ways to punctuate, chosen from the tray menu.** Right-clicking the
  tray icon now opens a **Punctuation** submenu with **Built-in (Punctuation
  Model Off)** (no punctuation model is loaded), **Auto-Correct After
  Dictating** (the default once the model is enabled), and **Auto-Correct
  While Dictating**, switching cleanly on your next dictation without needing a
  restart.
* **Auto-Correct After Dictating fixes the sentence the moment you stop.** You
  speak and the words appear at once; stopping dictation then corrects what was
  just written — the punctuation marks and capital letters that changed, and
  nothing else.
* **Auto-Correct While Dictating means the words arrive already punctuated.**
  When **Auto-Correct While Dictating** is selected, Tiro holds a short
  four-word window in memory and punctuates words *before* they reach the window,
  so text arrives once, punctuated, the cursor never steps backward, and
  punctuation works even in editors and terminals that expose no accessibility
  text model.
* **No more full-sentence flash when the correction lands.** Auto-Correct After
  Dictating compares what was typed against the finished sentence and touches
  only the punctuation marks and capital letters that actually changed, without
  highlighting or wiping out your paragraph on screen, and makes sure a finished
  dictation closes with a sentence mark.
* **Updated About credits.** Added attribution for Gemini 4 Carbon alongside
  Hermes Agent, Qwen and DeepSeek.

## 1.1.3

* **The listening eye opens on quiet microphones.** A low-gain microphone, or
  one whose signal sits off centre, could leave the eye shut while you were
  speaking. It now travels its full range on the same voice.
* **The eye stays up for as long as you keep talking.** A loud word or a click
  could send it back to rest in the middle of a sentence; speech now holds it
  open until you actually stop.
* **A fan or a hum no longer keeps it awake.** Five seconds after you stop
  talking the eye fades, and your next phrase brings it back - the sound of the
  room does not.
* **The click when the microphone opens no longer pins it.** The eye used to
  start at full travel and stay there for a while after switching on; it now
  settles at once.

## 1.1.2

* **The corrected sentence now arrives in Visual Studio Code.** The editor, the
  source-control message box and the chat box all receive the polished
  sentence on every turn, so a full stop no longer has to be touched up by hand
  in the one place it used to be.
* **Microsoft Teams' compose box is corrected every turn.** Whether it is the
  first message of a conversation or the one after it, the sentence you send is
  the punctuated one.
* **No pause before the correction appears.** The wait of up to a second that
  came before a polished sentence in these applications is gone.
* **A freshly cleared chat box no longer starts with a space.** Clear a compose
  box and start talking: the sentence begins where you would expect it to.
* **Rich-text spacing no longer blocks the correction.** Text built from
  non-breaking spaces is matched correctly, so the sentence is still rewritten
  instead of being left as the recogniser heard it.

## 1.1.1

* **The polished sentence now arrives in browsers.** In Chromium-based
  applications the correction could be refused in the instant it was ready;
  Tiro now waits for the application to catch up before making the change, so
  the sentence you see is the punctuated one.
* **Fast starts and stops stay in step.** Toggling dictation quickly could leave
  the recogniser and the text on screen disagreeing; that hand-off is now
  ordered, so the seam between two turns always reads the same way.
* **A bad file or a stuck device can no longer take the app down.** Audio files
  with impossible lengths are refused cleanly, and if a recording device stops
  answering, that session is abandoned instead of touching memory it may still
  be using.
* **The first words after a quick start are no longer at risk.** A start-up
  housekeeping step could discard speech that was already waiting to be
  transcribed; it now leaves a running session alone, so a sentence begun the
  instant Tiro starts arrives whole.
* **Polish now reaches the applications that used to refuse it.** Chat boxes and
  other modern inputs sometimes accept a correction and then quietly ignore it.
  When that happens Tiro now fixes the sentence the way you would: it selects
  the words it just typed for you and types the corrected sentence over them.
  It only ever touches text Tiro itself wrote — if anything else is in the way,
  your text is left exactly as it is.
* **Polish no longer depends on luck.** Whether a chat box received the
  corrected sentence could depend on where Windows happened to have put focus
  in the instant you pressed the key. Tiro now re-checks the moment you stop
  talking, where waiting costs you nothing, so an application that accepted the
  correction yesterday does not quietly drop out of it today. Dictating after Tiro has been
  restarted, or into a document that already had text in it, could leave the new
  sentence glued to the previous full stop; Tiro now looks at what is already
  there and separates the two, so the page reads "bank. The quick…" instead of
  "bank.The quick…".
* **No more double full stop.** A sentence that was already punctuated could be
  given a second full stop, either because the polished sentence wrote its mark
  twice or because the application had closed the sentence before Tiro got
  there. Tiro now asks the document what stands in front of the caret before
  writing a mark of its own, so a stop is written exactly once.
* **Hardened against tampered files.** The text engine is loaded only from the
  Windows system folder, model files are checked against pinned hashes when a
  release is built, and the binary is compiled with control-flow and address
  randomisation protection enabled.

## 1.1.0

* **Every sentence you dictate ends complete.** Stop dictating and the
  sentence closes itself: the period arrives, the next sentence starts with
  its capital, and the seam between them reads like typing.
* **Your first words are never lost again.** Slow-to-respond applications
  used to swallow whatever you said the instant the hotkey went down; Tiro
  now hears you the moment you press it.
* **Punctuation is never lost.** Your words keep the punctuation as you
  speak it, and where an application accepts the seamless polish, the
  finished form replaces it in one clean instant — nothing selected,
  nothing removed, nothing retyped. Where an application refuses, what you
  spoke stands exactly as written, period included.
* **Works in more places.** Full support now spans Word, Chrome and other
  Chromium apps, Notepad++, VS Code and Antigravity — including their chat
  panels — and classic text edit controls.

## 1.0.0

* First release. Tiro is a 100% local, portable dictation tool: one hotkey,
  system-wide typing, the NVIDIA Nemotron speech model, and the speech
  model's own native punctuation — no cloud, no installation.
