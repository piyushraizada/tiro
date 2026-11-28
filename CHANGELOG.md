# Changelog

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

**Known limitation — the chat box in Visual Studio Code.** Dictation there is
word for word correct, and nothing is ever written twice, but the punctuation
and capitalisation come from the recogniser rather than from the polish pass, so
a sentence may need a full stop touched up by hand. Every other application we
test receives the corrected sentence. The reason is specific to that one box and
is the first thing we intend to fix; your text is never left in a worse state in
the meantime.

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
