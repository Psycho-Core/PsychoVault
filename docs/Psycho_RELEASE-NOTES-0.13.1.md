# PsychoVault 0.13.1 - Windows x64 development preview

I build my own browser engine. This is a development preview for testing, not a finished browser. Extract the whole ZIP and run `PsychoVault.exe`.

## Why this build exists

0.13.0 was reported as laggy, with buttons that did nothing. I could not reproduce that on the hosted Windows runner, so this is what I found by reading the code, and it is **not yet confirmed on the machine that had the problem**:

- **A likely cause, fixed.** Every mouse movement was queued as its own command for the page's renderer thread, and each one can cost a repaint. A fast mouse produces hundreds a second, so the queue filled with moves, a click waited behind all of them, and once 1,024 commands were waiting new commands, clicks included, were dropped. Runs of pointer moves now collapse to the latest position, and a full queue gives up an old move instead of refusing a click. This is covered by a new unit test.
- **Measurements, so the next report has numbers.** The app now writes lines starting `perf:` to `%LOCALAPPDATA%\PsychoVault\Owned\owned-errors.log`: your screen size, scaling, refresh rate and core count at start, and any window message that takes 100 ms or longer, and any repaint that takes 120 ms or longer (split into drawing, blit and compositor wait). At most 40 of each per run.

## What I have not checked

- I have not seen this build on your machine. If it is still slow, send me the `perf:` lines from that log; they say which part is slow.
- Everything listed as unchecked in the 0.13.0 notes still applies: HTTP/2 is not wired in, and the own network stack is off by default.
